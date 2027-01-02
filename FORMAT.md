# FreeArc (.arc) Archive Format Specification

This document provides a concise technical specification of the FreeArc (`.arc`) archive container format, as implemented in `freearc-c`.

---

## 1. Overview

FreeArc is a high-performance archive container designed for streaming creation, solid block grouping, advanced multi-codec pipelines, and SFX concatenation.

Key architectural characteristics:
* **Trailing Metadata**: The archive directory and footer are located at the end of the file. This allows appending data sequentially without prior knowledge of total size.
* **SFX Concatenation**: Autonomous self-extracting packages are created simply by concatenating an executable stub (`arc.sfx`) with a `.arc` archive (`cat arc.sfx archive.arc > archive.run`).
* **Variable-Length Encoding**: Control structures use a prefix-coded integer scheme to minimize overhead.
* **Chained Filter Codecs**: Data blocks can pass through arbitrary chains of preprocessors (REP, DICT, DELTA, BCJ, MM) before entropy/dictionary compressors (LZMA, PPMD, GRZip, Tornado, TTA) and encryption ciphers (AES, Blowfish, Twofish, Serpent).

---

## 2. Global Archive Layout

A standard FreeArc archive contains:

```
+-------------------------------------------------------------+
| [Optional SFX Executable Stub]                              |
+-------------------------------------------------------------+
| [ACLS trailer + embedded CLS payload — --embed-cls SFX only]|
+-------------------------------------------------------------+
| HEADER_BLOCK (type 1; uncompressed archive preamble)        |
+-------------------------------------------------------------+
| DATA BLOCK #1 (Solid compressed file stream)                |
+-------------------------------------------------------------+
| DATA BLOCK #2 (Solid compressed file stream)                |
+-------------------------------------------------------------+
| ...                                                         |
+-------------------------------------------------------------+
| DIRECTORY BLOCK (DIR_BLOCK)                                 |
| - Directory tree & file metadata                            |
| - Per-file sizes, timestamps, CRC32, POSIX modes, symlinks   |
| - List of DATA_BLOCK descriptors                            |
+-------------------------------------------------------------+
| [Optional RECOVERY_BLOCK (type 5; Reed-Solomon "FArr" v1)]  |
+-------------------------------------------------------------+
| FOOTER BLOCK (FOOTER_BLOCK)                                 |
| - References to control blocks                              |
| - Archive comments & lock flag                              |
+-------------------------------------------------------------+
| FOOTER LOCAL DESCRIPTOR (last <= 4096 bytes)                |
| - Magic signature: "ArC\1"                                  |
| - Footer block compressor, sizes, and CRC32                 |
| - Trailing CRC32                                            |
+-------------------------------------------------------------+
```

---

## 3. Magic Signature & Footer Discovery

The FreeArc signature is a 4-byte identifier:
```c
#define aSIGNATURE  0x01437241   /* Little-endian for bytes: 'A', 'r', 'C', 0x01 */
```

### Footer Discovery Algorithm
1. The unpacker reads the last $\min(\text{file\_size}, 4096)$ bytes of the archive.
2. It scans backward for the 4-byte sequence `0x41 0x72 0x43 0x01` (`"ArC\1"`).
3. The found offset marks the start of the **Footer Local Descriptor**.
4. The footer descriptor specifies the location and compression method of the `FOOTER_BLOCK`.

---

## 4. Integer Encoding (`readInteger`)

Integers in control blocks (offsets, sizes, counts) are stored using a compact variable-length prefix code (1 to 9 bytes):

| First Byte Pattern | Additional Bytes | Total Bytes | Effective Bits |
|--------------------|------------------|-------------|----------------|
| `xxxxxxx0`         | 0                | 1           | 7 bits         |
| `xxxxxx01`         | 1                | 2           | 14 bits        |
| `xxxxx011`         | 2                | 3           | 21 bits        |
| `xxxx0111`         | 3                | 4           | 28 bits        |
| `xxx01111`         | 4                | 5           | 35 bits        |
| `xx011111`         | 5                | 6           | 42 bits        |
| `x0111111`         | 6                | 7           | 49 bits        |
| `01111111`         | 7                | 8           | 56 bits        |
| `11111111`         | 8                | 9           | 64 bits        |

---

## 5. Block Descriptors

Control and data blocks are described by a `BLOCK_DESCRIPTOR`:

| Field | Type | Description |
|---|---|---|
| `type` | Variable Int | Block type identifier (see below) |
| `compressor` | Null-terminated String | Compression method string (e.g. `lzma:max`, `storing`) |
| `pos` | Variable Int | Backward offset from the descriptor that references the block (`footer_pos - block_pos` for control blocks; `dir_pos - block_pos` for data blocks) |
| `origsize` | Variable Int | Uncompressed size in bytes |
| `compsize` | Variable Int | Compressed size on disk |
| `crc` | 32-bit uint | CRC32 of the uncompressed block data |

### Block Types
* `DESCR_BLOCK (0)`: Local descriptor block
* `HEADER_BLOCK (1)`: Archive header / preamble
* `DATA_BLOCK (2)`: Compressed file stream (payload data)
* `DIR_BLOCK (3)`: Directory and file inventory
* `FOOTER_BLOCK (4)`: Master index pointing to all control blocks
* `RECOVERY_BLOCK (5)`: Reed-Solomon recovery data

---

## 6. Directory Block (`DIR_BLOCK`)

The `DIR_BLOCK` contains the complete catalog of files stored in the archive:

1. **Data Blocks Definition**:
   - `num_of_blocks`: Total count of `DATA_BLOCK`s.
   - `num_of_files[]`: Array indicating how many files belong to each block (enabling solid compression grouping).
   - Parallel arrays of length `num_of_blocks`: `compressor[]` (null-terminated method strings), relative backward offsets (`dir_pos - block_pos`), and `compsize[]`.
2. **Directory Tree**:
   - `dirs_in_block`: Number of unique directories.
   - `dirs[]`: Array of directory path strings.
3. **File Attributes** (wire order; `total_files` is implicit from the name array length):
   - `name[]`: Relative filenames within their directory.
   - `dir_numbers[]`: Map assigning each file to its parent directory.
   - `size[]`: Uncompressed file sizes.
   - `time[]`: 32-bit Unix timestamps (`uint32`, Y2038 limit).
   - `isdir[]`: Directory flags (boolean).
   - `crc[]`: CRC32 checksums of uncompressed files.
4. **Extended POSIX Attributes (TLV Tag Stream)**:
   Following the base arrays, optional tagged entries are encoded as `[tag: variable-int]` until `tag == 0` or end of buffer:
   - `TAG_POSIX_MODE = 1`: `count` (variable-int, `<= total_files`), followed by `count` × `uint32` Unix file modes (`mode[]`, e.g. `0755`, `0644`).
   - `TAG_SYMLINK = 2`: `count` (variable-int, `<= total_files`), followed by `count` × null-terminated symlink target strings (`symlink_target[]`; non-empty targets mark `issymlink[] = TRUE` and set `S_IFLNK`).
   - Unknown tags terminate tag parsing cleanly for forward compatibility.

The `DIR_BLOCK` and `FOOTER_BLOCK` control payloads are compressed with LZMA (`lzma:mfbt4:d1m` — 1 MB dictionary, `bt4` match finder), minimizing metadata overhead across large file sets while maintaining fast directory retrieval.

> **Additional FreeArc-c extensions:** Built-in `srep` deduplication streams (`v1`–`v4`), native 64-bit `CLS` v0.10/v0.11 filters (`cls-*.so`/`cls-*.dll`), split multi-volume archives (`.001`, `.002`, … via `-v`), and SFX embedded plugin containers (`ACLS`: compressed plugin payload followed by a fixed 32-byte trailer placed immediately before `HEADER_BLOCK` at `SFXSize - 32`; see [`SFX_REFERENCE.md`](SFX_REFERENCE.md)) are carried inside standard `DATA_BLOCK`s or SFX trailers while keeping the core `.arc` container layout backwards compatible.

---

## 7. Compression Pipelines & Filters

FreeArc combines preprocessors and compressors using string specifications. Filters are executed left-to-right during compression, and in reverse order during decompression.

### Supported Algorithms

| Type | Name | Specifier | Description |
|---|---|---|---|
| **Codecs** | LZMA | `lzma` | Lempel-Ziv-Markov chain with range coder |
| | PPMD | `ppmd` | Prediction by Partial Matching (Dmitry Shkarin) |
| | GRZip | `grzip` | Burrows-Wheeler transform + block-sorting |
| | Tornado | `tor` | High-speed LZ77 compressor |
| | TTA | `tta` | True Audio lossless multichannel codec |
| | 4x4 | `4x4` | Intra-stream multithreading chunked wrapper. Grammar: `4x4[:b<SIZE>][:t<N>][:i<N>][:r<PCT>][:<SIZE_or_threads>]:<method>[:params]` (options precede the method), e.g. `4x4:b7mb:ppmd:8:96m`, `4x4:t4:b64m:lzma:64m:normal:32:mc32`, `4x4:i0:lzma:8mb:max`. |
| **Filters** | BCJ | `bcj` (`exe`) | Branch/Call/Jump converter for x86 binaries |
| | REP | `rep` | Long-distance repetition preprocessor |
| | SREP | `srep` | Built-in huge-dictionary deduplication preprocessor (`v1`–`v4`, `0x01`-framed) |
| | DICT | `dict` | Dictionary-based word preprocessor |
| | DELTA | `delta` | Byte difference preprocessor for structured tables |
| | MM | `mm` | Multimedia channel-interleaving preprocessor |
| | LZP | `lzp` | Lempel-Ziv + Prediction preprocessor |
| **Ciphers** | AES | `aes` | AES-128 / AES-192 / AES-256 in CTR (default) or CFB mode (PBKDF2-HMAC-SHA512) |
| | AES-GCM | `aes-*-gcm` | Authenticated 64 KiB STREAM AEAD (`aes-128-gcm`, `aes-192-gcm`, `aes-256-gcm`, 16-byte tags, Argon2id v1.3 default) |
| | Blowfish | `blowfish` | Bruce Schneier cipher in CTR or CFB mode |
| | Twofish | `twofish` | Twofish cipher in CTR or CFB mode |
| | Serpent | `serpent` | Serpent cipher in CTR or CFB mode |

### Example Pipeline String
```
rep:512m+bcj+lzma:64m:max
```
* Pass 1: Deduplicates distant repeated sequences (`rep:512m`).
* Pass 2: Converts relative 32-bit `call`/`jmp` addresses to absolute addresses (`bcj`, stored canonically as `exe`).
* Pass 3: Compresses using LZMA with 64 MB dictionary (`max` expands to `normal:bt4:128`).

---

## 8. Encryption Scheme

* **Data Encryption (`-p`)**: Encrypts individual `DATA_BLOCK`s. The block compressor string is wrapped with a cipher descriptor, e.g. `lzma+aes-256/ctr:n1000:r0:i<iv>:s<salt>:c<code>` (legacy CTR/CFB, PBKDF2; `a0:` is emitted only for `/gcm` with PBKDF2, and `a1:m<mem>:t<time>:p<lanes>` when Argon2id is used, including `:argon2` on a CTR/CFB cipher) or `lzma+aes-256/gcm:a1:m65536:t3:p1:i<nonce>:s<salt>:c<code>` (AEAD, Argon2id).
* **Header Encryption (`-hp`)**: Encrypts **both** `DATA_BLOCK`s and metadata (`DIR_BLOCK` and `FOOTER_BLOCK`). The entire file inventory, filenames, directory structure, sizes, timestamps, and payloads are unreadable without the password (or `-kf` keyfile).
* Key derivation utilizes **PKCS#5 PBKDF2** with HMAC-SHA-512 (`numIterations = 1000` by default) and random salts, or **Argon2id v1.3** (`m=64 MiB, t=3, p=1` default) for modern AEAD ciphers (`aes-128-gcm`, `aes-192-gcm`, `aes-256-gcm`).

---

## 9. Reed–Solomon Recovery Record (`RECOVERY_BLOCK`, `FArr` v1)

When created with `-rr[spec]` (or added via `arc rr[spec]`), FreeArc-c writes a standard `RECOVERY_BLOCK` (`type = 5`, method `"storing"`) immediately **before** `FOOTER_BLOCK`, listed in `FOOTER_BLOCK`'s `control_blocks_descriptors` (and recording `rr_settings`). Legacy `unarc 0.6x` ignores `RECOVERY_BLOCK` entries cleanly, preserving 100% `.arc` format compatibility.

* **Coding**: Systematic Cauchy Reed–Solomon erasure code over GF(2^8) (polynomial `0x11D`, `k + m <= 256`), interleaved across `S` stripes (`sector i -> stripe i mod S`) so both scattered damage (up to `m` sectors per stripe) and contiguous bursts (up to `S * m` sectors) are repaired bit-for-bit.
* **Protected range**: Virtual concatenation of `[0 .. rec_pos)` (SFX stub, `HEADER_BLOCK`, all `DATA_BLOCK`s, `DIR_BLOCK`) and `[tail_pos .. EOF)` (`FOOTER_BLOCK` + `FOOTER_BLOCK_LOCAL_DESCRIPTOR`), so even a wiped or truncated `FOOTER_BLOCK` (including `-hp` encrypted headers) is repaired without needing the password.
* **Payload layout (`FArr` v1, little-endian)**:
  `RecDesc A (64 B: "FArr", u32 version=1, prot_head_len, prot_tail_len, rec_len, stripes, sector_size, rec_descr_len, parity, check_width, flags=0 (start), reserved=0, CRC32 over bytes 0..59) | StripeTable A (S x u32 CRC32 + u32 table CRC32) | DataChecks (N x W) | Parity (S*m x sector_size) | ParityChecks (S*m x W) | StripeTable B (copy) | RecDesc B (same layout, flags=1 (end))`
  followed by its standard `LOCAL_BLOCK_DESCRIPTOR` (reconstructed on repair).

---

## 10. Non-Standard CRC-32 Variants (`--crc-poly`)

Standard FreeArc archives compute every block, descriptor, and file checksum with reflected IEEE CRC-32 (polynomial `0xEDB88320`, `init = 0xffffffff`, `xorout = 0xffffffff`).

Some downstream archives compiled with custom FreeArc builds such as **FA_Protect** (by ProFrager — note that `ISDone.dll` itself is only the Inno Setup bridge, not the CRC modifier) keep the exact same `.arc` container layout (version `0x00000607`) and CRC-32 routine, changing only the reflected polynomial. For example, FitGirl `.bin` archives analyzed in [issue #14](https://github.com/seb3773/freearc-c/issues/14) (reported by `@fobsthedev`, `FA_Protect` origin clarified by `@Masquerade64`) use **`0x0895171b`**; other `FA_Protect` configurations may differ. Because the top nibble of `0x0895171b` is `0x0`, `((c >> 1) ^ 0x0895171b)` always leaves bits 28..31 zero before the final `^ 0xffffffff`, so every stored block, descriptor, and non-directory file CRC starts with `0xf`.

`unarc` / `libunarc` / `unarc.dll` (and `arc` read commands delegated to `unarc`) accept opt-in `--crc-poly=<HEX>` (e.g. `--crc-poly=0x0895171b`) so integrity verification remains active instead of being bypassed. Default mode strictly enforces `0xEDB88320` and keeps hardware-accelerated PCLMUL/ARMv8 CRC-32 unchanged; `--crc-poly` is accepted only by the read/listing/testing/extracting paths (`l`/`v`/`lt`/`lb`/`t`/`e`/`x`/`p`, `unarc`, `libunarc`, `unarc.dll`); `arc` rejects it on all management/write commands (`a`, `u`, `f`, `d`, `m`, `c`, `cw`, `ch`, `k`, `j`, `r`, `rr`, `s`). Note that payload decompression still requires any external codecs referenced by `DIR_BLOCK` (such as `dispack070`, `rzs`, or `rzw`); on Windows, wrapping the installer's bundled `unarc.dll` (e.g. via `unarcapp`) is an alternative when additional `FA_Protect` modifications or external codecs apply.
