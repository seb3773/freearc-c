//! Strictly bit-exact image format parsers & rebuilders for `cls-paqi`.
//!
//! Supported formats (all preserve headers, gaps, trailers, and exact raw bytes):
//!   - Baseline JPEG (`FF D8 FF ... FF D9`) via `paqi::jpeg::transcode` / `restore`
//!   - Uncompressed 24-bit BGR / 32-bit BGRA BMP (`BM`, `BI_RGB`, zero row padding)
//!   - Binary Netpbm PPM (`P6`, maxval 255)
//!   - Uncompressed 24-bit BGR / 32-bit BGRA TGA (exact-size EOF match to avoid false hits)
//!
//! Anything else (PNG, TIFF, WebP, progressive/CMYK JPEG, RLE/indexed BMP,
//! non-zero BMP padding, 16-bit images) is rejected cleanly so `cls-paqi` falls
//! back verbatim to `REC_RAW` storage.

use paqi::ImageData;

pub const FMT_PPM_RGB: u8 = 1;
pub const FMT_BMP_BGR24: u8 = 2;
pub const FMT_BMP_BGRA32: u8 = 3;
pub const FMT_TGA_BGR24: u8 = 4;
pub const FMT_TGA_BGRA32: u8 = 5;

pub const MAX_PIXELS: u64 = 64 * 1024 * 1024; // 64 Mpx cap (~256 MiB RGBA raw)

#[derive(Clone, Debug)]
pub struct PixSpec {
    pub fmt: u8,
    pub pad_len: u8,
    pub flags: u16,
    pub file_len: usize,
    pub prefix_len: usize,
    pub suffix_off: usize,
    pub width: u32,
    pub height: u32,
    pub channels: u8,
}

#[inline]
fn u16_le(b: &[u8], off: usize) -> u16 {
    u16::from_le_bytes([b[off], b[off + 1]])
}

#[inline]
fn u32_le(b: &[u8], off: usize) -> u32 {
    u32::from_le_bytes([b[off], b[off + 1], b[off + 2], b[off + 3]])
}

#[inline]
fn i32_le(b: &[u8], off: usize) -> i32 {
    i32::from_le_bytes([b[off], b[off + 1], b[off + 2], b[off + 3]])
}

#[inline]
fn u16_be(b: &[u8], off: usize) -> u16 {
    u16::from_be_bytes([b[off], b[off + 1]])
}

/// Fast conservative probe helper (kept for unit tests; `cls-paqi` is opt-in via `-mpaqi`).
#[cfg(test)]
pub fn probe_score(data: &[u8]) -> i32 {
    if data.len() >= 4 && data[0] == 0xFF && data[1] == 0xD8 && data[2] == 0xFF {
        let m = data[3];
        if matches!(m, 0xDB | 0xC0 | 0xC4 | 0xDD | 0xE0..=0xEF | 0xFE) {
            // Confirm not obviously progressive (SOF2) in the first few segments
            if looks_baseline_jpeg_prefix(data) {
                return 100;
            }
        }
        return 0;
    }
    if data.len() >= 54 && data[0] == b'B' && data[1] == b'M' {
        let dib = u32_le(data, 14);
        let planes = u16_le(data, 26);
        let bpp = u16_le(data, 28);
        let comp = u32_le(data, 30);
        let w = i32_le(data, 18);
        let h = i32_le(data, 22).unsigned_abs();
        if dib >= 40 && planes == 1 && comp == 0 && (bpp == 24 || bpp == 32) && w >= 2 && h >= 2 {
            return 90;
        }
        return 0;
    }
    if data.len() >= 11 && data[0] == b'P' && data[1] == b'6' && is_pnm_ws(data[2]) {
        if let Some((_hdr_end, w, h, maxv)) = parse_ppm_header(data) {
            if maxv == 255 && w >= 2 && h >= 2 && (w as u64) * (h as u64) <= MAX_PIXELS {
                return 90;
            }
        }
    }
    0
}

#[cfg(test)]
fn looks_baseline_jpeg_prefix(data: &[u8]) -> bool {
    let mut pos = 2;
    while pos + 4 <= data.len() {
        if data[pos] != 0xFF {
            return false;
        }
        while pos < data.len() && data[pos] == 0xFF {
            pos += 1;
        }
        if pos >= data.len() {
            return true;
        }
        let marker = data[pos];
        pos += 1;
        if marker == 0xD9 || marker == 0x00 {
            return false;
        }
        if marker == 0xD8 || marker == 0x01 || (0xD0..=0xD7).contains(&marker) {
            continue;
        }
        if pos + 2 > data.len() {
            return true;
        }
        let seg_len = u16_be(data, pos) as usize;
        if seg_len < 2 {
            return false;
        }
        if marker == 0xC0 {
            // Baseline DCT: check 8-bit precision and 1 or 3 components
            if pos + 8 <= data.len() {
                let prec = data[pos + 2];
                let comps = data[pos + 7];
                return prec == 8 && (comps == 1 || comps == 3);
            }
            return true;
        }
        if matches!(marker, 0xC1..=0xC3 | 0xC5..=0xC7 | 0xC9..=0xCB | 0xCD..=0xCF) {
            return false;
        }
        if marker == 0xDA {
            return true;
        }
        pos = pos.saturating_add(seg_len);
    }
    true
}

/// Finds exact byte length of a single baseline JPEG starting at `data[0]`.
/// Returns `None` if incomplete, malformed, non-baseline, or multi-scan.
pub fn find_jpeg_len(data: &[u8], max_bytes: usize) -> Option<usize> {
    if data.len() < 4 || data[0] != 0xFF || data[1] != 0xD8 || data[2] != 0xFF {
        return None;
    }
    let limit = data.len().min(max_bytes);
    let mut pos = 2;
    let mut saw_sof0 = false;
    loop {
        if pos + 2 > limit || data[pos] != 0xFF {
            return None;
        }
        while pos < limit && data[pos] == 0xFF {
            pos += 1;
        }
        if pos >= limit {
            return None;
        }
        let marker = data[pos];
        pos += 1;
        if marker == 0x00 || marker == 0xD9 {
            return None;
        }
        if marker == 0x01 || (0xD0..=0xD7).contains(&marker) {
            continue;
        }
        if pos + 2 > limit {
            return None;
        }
        let seg_len = u16_be(data, pos) as usize;
        if seg_len < 2 || pos + seg_len > limit {
            return None;
        }
        if marker == 0xC0 {
            if seg_len < 8 || data[pos + 2] != 8 {
                return None;
            }
            let comps = data[pos + 7];
            if comps != 1 && comps != 3 {
                return None;
            }
            saw_sof0 = true;
        } else if matches!(marker, 0xC1..=0xC3 | 0xC5..=0xC7 | 0xC9..=0xCB | 0xCD..=0xCF) {
            return None;
        } else if marker == 0xDA {
            if !saw_sof0 {
                return None;
            }
            pos += seg_len;
            break;
        }
        pos += seg_len;
    }
    // Scan entropy-coded data up to EOI (FF D9), skipping stuffed FF 00 and RST0..7.
    while pos < limit {
        let Some(rel) = data[pos..limit].iter().position(|&b| b == 0xFF) else {
            return None;
        };
        pos += rel;
        let mut mpos = pos + 1;
        while mpos < limit && data[mpos] == 0xFF {
            mpos += 1;
        }
        if mpos >= limit {
            return None;
        }
        let m = data[mpos];
        if m == 0x00 || (0xD0..=0xD7).contains(&m) {
            pos = mpos + 1;
            continue;
        }
        if m == 0xD9 {
            return Some(mpos + 1);
        }
        // Unexpected marker inside scan (e.g. progressive/multi-scan/DNL)
        return None;
    }
    None
}

#[inline]
fn is_pnm_ws(b: u8) -> bool {
    matches!(b, b' ' | b'\t' | b'\r' | b'\n' | 0x0B | 0x0C)
}

fn parse_ppm_header(data: &[u8]) -> Option<(usize, u32, u32, u32)> {
    if data.len() < 11 || data[0] != b'P' || data[1] != b'6' || !is_pnm_ws(data[2]) {
        return None;
    }
    let mut pos = 2;
    let mut vals = [0u32; 3];
    for slot in &mut vals {
        while pos < data.len() {
            if is_pnm_ws(data[pos]) {
                pos += 1;
            } else if data[pos] == b'#' {
                while pos < data.len() && data[pos] != b'\n' {
                    pos += 1;
                }
            } else {
                break;
            }
        }
        let start = pos;
        let mut acc: u64 = 0;
        while pos < data.len() && data[pos].is_ascii_digit() {
            acc = acc.checked_mul(10)?.checked_add((data[pos] - b'0') as u64)?;
            if acc > u32::MAX as u64 {
                return None;
            }
            pos += 1;
        }
        if pos == start {
            return None;
        }
        *slot = acc as u32;
    }
    if pos >= data.len() || !is_pnm_ws(data[pos]) {
        return None;
    }
    // Exactly one whitespace byte terminates a standard binary P6 header.
    Some((pos + 1, vals[0], vals[1], vals[2]))
}

pub fn parse_ppm(data: &[u8], max_bytes: usize) -> Option<PixSpec> {
    let (hdr_end, w, h, maxv) = parse_ppm_header(data)?;
    if maxv != 255 || w < 2 || h < 2 {
        return None;
    }
    let pixels = (w as u64).checked_mul(h as u64)?;
    if pixels > MAX_PIXELS {
        return None;
    }
    let img_bytes = usize::try_from(pixels.checked_mul(3)?).ok()?;
    let file_len = hdr_end.checked_add(img_bytes)?;
    if file_len > data.len() || file_len > max_bytes {
        return None;
    }
    Some(PixSpec {
        fmt: FMT_PPM_RGB,
        pad_len: 0,
        flags: 0,
        file_len,
        prefix_len: hdr_end,
        suffix_off: file_len,
        width: w,
        height: h,
        channels: 3,
    })
}

pub fn parse_bmp(data: &[u8], max_bytes: usize) -> Option<PixSpec> {
    if data.len() < 54 || data[0] != b'B' || data[1] != b'M' {
        return None;
    }
    let bf_size = u32_le(data, 2) as usize;
    let bf_off_bits = u32_le(data, 10) as usize;
    let dib_size = u32_le(data, 14) as usize;
    if dib_size < 40 || bf_off_bits < 14usize.saturating_add(dib_size) || bf_size > max_bytes || bf_size > data.len() {
        return None;
    }
    let width_i = i32_le(data, 18);
    let height_i = i32_le(data, 22);
    let planes = u16_le(data, 26);
    let bpp = u16_le(data, 28);
    let compression = u32_le(data, 30);
    if planes != 1 || compression != 0 || (bpp != 24 && bpp != 32) || width_i < 2 || height_i == 0 || height_i == i32::MIN {
        return None;
    }
    let w = width_i as u32;
    let h = height_i.unsigned_abs();
    if h < 2 {
        return None;
    }
    let pixels = (w as u64).checked_mul(h as u64)?;
    if pixels > MAX_PIXELS {
        return None;
    }
    let ch = (bpp / 8) as usize;
    let row_bytes = (w as usize).checked_mul(ch)?;
    let stride = (row_bytes.checked_add(3)?) & !3usize;
    let pad = stride - row_bytes;
    let img_bytes = stride.checked_mul(h as usize)?;
    let suffix_off = bf_off_bits.checked_add(img_bytes)?;
    if suffix_off > bf_size {
        return None;
    }
    // Require all row stride padding bytes to be zero for exact restoration.
    if pad > 0 {
        let px_slice = &data[bf_off_bits..suffix_off];
        for y in 0..h as usize {
            let off = y * stride + row_bytes;
            if px_slice[off..off + pad].iter().any(|&b| b != 0) {
                return None;
            }
        }
    }
    let fmt = if ch == 3 { FMT_BMP_BGR24 } else { FMT_BMP_BGRA32 };
    let top_down = u16::from(height_i < 0);
    Some(PixSpec {
        fmt,
        pad_len: pad as u8,
        flags: top_down,
        file_len: bf_size,
        prefix_len: bf_off_bits,
        suffix_off,
        width: w,
        height: h,
        channels: ch as u8,
    })
}

const TGA_V2_FOOTER_SIG: &[u8; 18] = b"TRUEVISION-XFILE.\0";

/// Uncompressed true-color 24/32-bit TGA parser.
/// Only accepts exact-size EOF matches to prevent false positives in solid binary blocks.
pub fn parse_tga_eof(data: &[u8], is_eof: bool, max_bytes: usize) -> Option<PixSpec> {
    if !is_eof || data.len() < 18 || data.len() > max_bytes {
        return None;
    }
    let id_len = data[0] as usize;
    let color_map_type = data[1];
    let image_type = data[2];
    let x_origin = u16_le(data, 8);
    let y_origin = u16_le(data, 10);
    let w = u16_le(data, 12) as u32;
    let h = u16_le(data, 14) as u32;
    let bpp = data[16];
    let desc = data[17];
    if color_map_type != 0
        || image_type != 2
        || x_origin != 0
        || y_origin != 0
        || w < 2
        || h < 2
        || (bpp != 24 && bpp != 32)
        || (desc & 0xC0) != 0
    {
        return None;
    }
    let pixels = (w as u64).checked_mul(h as u64)?;
    if pixels > MAX_PIXELS {
        return None;
    }
    let ch = (bpp / 8) as usize;
    let prefix_len = 18usize.checked_add(id_len)?;
    let img_bytes = usize::try_from(pixels.checked_mul(ch as u64)?).ok()?;
    let suffix_off = prefix_len.checked_add(img_bytes)?;
    let exact_no_footer = data.len() == suffix_off;
    let exact_v2_footer =
        data.len() == suffix_off.saturating_add(26) && &data[data.len() - 18..] == TGA_V2_FOOTER_SIG;
    if !exact_no_footer && !exact_v2_footer {
        return None;
    }
    let fmt = if ch == 3 { FMT_TGA_BGR24 } else { FMT_TGA_BGRA32 };
    Some(PixSpec {
        fmt,
        pad_len: 0,
        flags: 0,
        file_len: data.len(),
        prefix_len,
        suffix_off,
        width: w,
        height: h,
        channels: ch as u8,
    })
}

/// Extract pixel bytes into `paqi::ImageData` (RGB/RGBA 8-bit samples stored in `u16`).
pub fn extract_image_data(data: &[u8], spec: &PixSpec) -> ImageData {
    let px = &data[spec.prefix_len..spec.suffix_off];
    let w = spec.width as usize;
    let h = spec.height as usize;
    let ch = spec.channels as usize;
    let total = w * h * ch;
    let mut samples = Vec::with_capacity(total);
    match spec.fmt {
        FMT_PPM_RGB => {
            for &b in &px[..total] {
                samples.push(b as u16);
            }
        }
        FMT_BMP_BGR24 | FMT_BMP_BGRA32 | FMT_TGA_BGR24 | FMT_TGA_BGRA32 => {
            let stride = w * ch + spec.pad_len as usize;
            if ch == 3 {
                for y in 0..h {
                    let row = &px[y * stride..y * stride + w * 3];
                    for p in row.chunks_exact(3) {
                        samples.push(p[2] as u16);
                        samples.push(p[1] as u16);
                        samples.push(p[0] as u16);
                    }
                }
            } else {
                for y in 0..h {
                    let row = &px[y * stride..y * stride + w * 4];
                    for p in row.chunks_exact(4) {
                        samples.push(p[2] as u16);
                        samples.push(p[1] as u16);
                        samples.push(p[0] as u16);
                        samples.push(p[3] as u16);
                    }
                }
            }
        }
        _ => unreachable!(),
    }
    ImageData {
        width: spec.width,
        height: spec.height,
        channels: spec.channels,
        bits: 8,
        samples,
    }
}

/// Rebuild exact original file bytes from `prefix`, `suffix`, and decoded `ImageData`.
pub fn rebuild_file_bytes(
    fmt: u8,
    pad_len: u8,
    prefix: &[u8],
    suffix: &[u8],
    img: &ImageData,
    expected_raw_len: usize,
) -> Option<Vec<u8>> {
    if img.bits != 8 || img.width < 2 || img.height < 2 {
        return None;
    }
    let ch = match fmt {
        FMT_PPM_RGB | FMT_BMP_BGR24 | FMT_TGA_BGR24 => 3usize,
        FMT_BMP_BGRA32 | FMT_TGA_BGRA32 => 4usize,
        _ => return None,
    };
    if img.channels as usize != ch {
        return None;
    }
    let w = img.width as usize;
    let h = img.height as usize;
    if img.samples.len() != w.checked_mul(h)?.checked_mul(ch)? {
        return None;
    }
    let stride = w.checked_mul(ch)?.checked_add(pad_len as usize)?;
    if matches!(fmt, FMT_PPM_RGB | FMT_TGA_BGR24 | FMT_TGA_BGRA32) && pad_len != 0 {
        return None;
    }
    let img_bytes = stride.checked_mul(h)?;
    let total = prefix.len().checked_add(img_bytes)?.checked_add(suffix.len())?;
    if total != expected_raw_len {
        return None;
    }
    let mut out = Vec::with_capacity(total);
    out.extend_from_slice(prefix);
    match fmt {
        FMT_PPM_RGB => {
            for &s in &img.samples {
                out.push(s as u8);
            }
        }
        FMT_BMP_BGR24 | FMT_BMP_BGRA32 | FMT_TGA_BGR24 | FMT_TGA_BGRA32 => {
            let pad = pad_len as usize;
            let row_s = w * ch;
            for y in 0..h {
                let row = &img.samples[y * row_s..(y + 1) * row_s];
                if ch == 3 {
                    for p in row.chunks_exact(3) {
                        out.push(p[2] as u8);
                        out.push(p[1] as u8);
                        out.push(p[0] as u8);
                    }
                } else {
                    for p in row.chunks_exact(4) {
                        out.push(p[2] as u8);
                        out.push(p[1] as u8);
                        out.push(p[0] as u8);
                        out.push(p[3] as u8);
                    }
                }
                if pad > 0 {
                    out.resize(out.len() + pad, 0);
                }
            }
        }
        _ => return None,
    }
    out.extend_from_slice(suffix);
    debug_assert_eq!(out.len(), total);
    Some(out)
}

