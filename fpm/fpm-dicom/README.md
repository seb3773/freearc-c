# fpm-dicom

Zero-dependency FreeArc Plugin Module (FPM) that catalogs **DICOM Part 10** medical/scientific imaging headers (`DICM` at offset 128) into `<archive>.dicomcat.jsonl` without loading pixel buffers or requiring DCMTK/GDCM.

- **Capabilities**: `FPM_CAP_HOOK | FPM_CAP_PRE_ADD`
- **Stages**: `PRE_ADD` (supports `dry_run=1` before writing an archive), `ADD` (deduped after `PRE_ADD`; on `m`/`M`, host emits FPM before `unlink`), and `LIST` (emits `path`, `size`, `status="no_source"` for `.dcm`/`.dicom`).
- **Detection**: checks `DICM` at offset `128` via a 4-byte `fseeko` probe (works on both `.dcm`/`.dicom` and extensionless files without reading full non-DICOM files).
- **Transfer Syntaxes**:
  - Group `0002` (File Meta Information) is always decoded as **Explicit VR Little Endian**, then switches dynamically for dataset elements based on `TransferSyntaxUID` (`0002,0010`):
    - **Explicit VR Little Endian** (`1.2.840.10008.1.2.1`) and encapsulated JPEG / JPEG-LS / JPEG 2000 / HTJ2K / RLE syntaxes (non-pixel tags only).
    - **Implicit VR Little Endian** (`1.2.840.10008.1.2`).
    - **Explicit VR Big Endian** (`1.2.840.10008.1.2.2`).
    - **Deflated Explicit VR LE** (`1.2.840.10008.1.2.1.99`): preserves group `0002` metadata and reports `status="deflated_unsupported"` in v1.
  - Handles all 32-bit length Explicit VRs (`OB`, `OD`, `OF`, `OL`, `OV`, `OW`, `SQ`, `SV`, `UC`, `UN`, `UR`, `UT`, `UV`) and bounded recursive skipping of undefined-length sequences (`0xFFFFFFFF` ... `FFFE,E0DD`/`FFFE,E00D`, max depth `8`).
  - Stops immediately before `PixelData` (`7FE0,0010`), `FloatPixelData` (`7FE0,0008`), or `DoubleFloatPixelData` (`7FE0,0009`).
- **Privacy by default**:
  - Compiled tag whitelist: non-whitelisted tags (including overlays `60xx,3000`, curves `50xx,3000`, private tags, and free-text fields such as `StudyDescription`, `InstitutionName`, `ReferringPhysicianName`) are strictly skipped.
  - **`pii=0` (default)**: skips the entire Patient group (`0010,*`) and `AccessionNumber` (`0008,0050`).
  - **`pii=1` (explicit)**: emits a warning and writes `patient_id`, `patient_name`, `patient_birth_date`, and `accession_number` (sanitizing Latin-1/invalid bytes to valid UTF-8).
  - **`hashuid=1` (default)**: hashes `StudyInstanceUID` and `SeriesInstanceUID` with SHA-256 ([`../common/sha256.h`](../common/sha256.h)), optionally salted with `salt=<str>`.
  - **Privacy note**: unsalted SHA-256 is a deterministic pseudonym for grouping/counting — **not** certified anonymization — and `StudyDate`/`SeriesDate` may act as quasi-identifiers under GDPR/HIPAA.

## Extracted Tags (v1)

- **Default**: `MediaStorageSOPClassUID`/`SOPClassUID`, `TransferSyntaxUID` (plus readable `transfer_syntax` & `pixel_compressed`), `Modality`, `StudyDate`, `SeriesDate`, `SeriesNumber`, `Rows`, `Columns`, `BitsAllocated`, `NumberOfFrames`, `PhotometricInterpretation`, `StudyInstanceUID` & `SeriesInstanceUID` (hashed when `hashuid=1`).
- **`pii=1` only**: `PatientID`, `PatientName`, `PatientBirthDate`, `AccessionNumber`.
- **Summary line**: `modalities`, `study_dates`, `studies_count`, `series_count`, and per-series `{study, modality, files, frames}` (capped at `1000` entries with `series_truncated:true`).

## Usage

```bash
# Default privacy-safe catalog (pii=0, hashuid=1)
arc a --fpm=dicom archive.arc ./dicom_study

# Pre-flight dry-run with salted UID pseudonymization
arc a --fpm=dicom:dry_run=1,salt=siteA,out=study.dicomcat.jsonl plan.arc ./dicom_study

# Explicit PII mode (logs a warning)
arc a --fpm=dicom:pii=1,hashuid=0 archive.arc ./dicom_study

# LIST mode (no source disk required -> status="no_source")
arc l --fpm=dicom archive.arc
```

## Options

| Option | Default | Description |
|---|---|---|
| `pii=0\|1` | `0` | Emit `PatientID`, `PatientName`, `PatientBirthDate`, `AccessionNumber` (logs warning when `1`). |
| `hashuid=1\|0` | `1` | SHA-256 hash `StudyInstanceUID` and `SeriesInstanceUID`. |
| `salt=<str>` | *(empty)* | Optional salt mixed into UID hashes (`"<salt>:<uid>"`). |
| `out=<path>\|none\|-` | `<archive>.dicomcat.jsonl` | Explicit JSONL path (honors `--checksum-stem`), or `none`/`-` for summary only. |
| `stem=1\|0` | *(`--checksum-stem`)* | Strip `.arc`/`.sfx`/`.run`/`.exe`/`.bin` from default output basename. |
| `maxread=<size>` | `1m` | Max cumulative metadata bytes read per file (`4k..16m`; skipped payloads don't count). |
| `dry_run=0\|1` | `0` | Stop cleanly (`rc=0`) in `PRE_ADD` without writing any archive. |
| `soft=1\|0` | `1` | Warn instead of failing on sidecar I/O error. |

## Build

```bash
make -C fpm dicom win64
```

Outputs: `fpm/build/linux/fpm-dicom.so` and `fpm/build/win64/fpm-dicom.dll`.

