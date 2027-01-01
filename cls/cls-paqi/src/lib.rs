//! FreeArc-c CLS v0.11 plugin wrapping `baiango/paqi` (MIT-0, pinned `cc92e36216d6`).
//!
//! Strictly limited to **bit-exact** image formats:
//!   - Baseline JPEG (8-bit, 1 or 3 components, 4:2:0/4:2:2/4:4:4) via DCT transcode
//!   - Uncompressed 24-bit BGR / 32-bit BGRA BMP (`BI_RGB`, zero row padding)
//!   - Binary Netpbm PPM (`P6`, maxval 255)
//!   - Uncompressed 24-bit BGR / 32-bit BGRA TGA (exact-size EOF match)
//!
//! All other data (PNG, TIFF, WebP, progressive/CMYK JPEG, RLE/indexed BMP,
//! arbitrary binary, or non-shrinking outputs) falls back verbatim to `REC_RAW`.
//!
//! Hardened `PAQI` v1 framing with dual CRC-32 verified on decode, bounded reads,
//! exact `-9` propagation, `CLS_THREAD_SAFE = 1`, and `CLS_STREAM_MODE = 13`.

pub mod freearc_cls;
mod formats;

use freearc_cls::{
    ClsError, ClsHost, ClsPlugin, CLS_MODE_BLOCK_SAFE, CLS_MODE_DETERMINISTIC, CLS_MODE_STREAMING,
};
use paqi::{decode as paqi_decode, encode as paqi_encode, jpeg, EncodeOptions};

const PAQI_MAGIC: [u8; 4] = *b"PAQI";
const PAQI_VERSION: u8 = 1;
const STREAM_HEADER_LEN: usize = 8;

const REC_END: u8 = 0;
const REC_RAW: u8 = 1;
const REC_JPEG: u8 = 2;
const REC_PIX: u8 = 3;

const RAW_HDR_LEN: usize = 9; // kind(1) + raw_len(4) + raw_crc(4)
const JPEG_HDR_LEN: usize = 17; // kind(1) + raw_len(4) + comp_len(4) + raw_crc(4) + comp_crc(4)
const PIX_HDR_LEN: usize = 29; // kind(1) + raw_len(4) + prefix(4) + suffix(4) + comp(4) + raw_crc(4) + comp_crc(4) + fmt(1) + pad(1) + flags(2)

const IO_QUANTUM: usize = 256 * 1024;
const RAW_CHUNK_CAP: usize = 1024 * 1024;
const DEFAULT_MAX_BYTES: u64 = 64 << 20; // 64 MiB
const MIN_MAX_BYTES: u64 = 1 << 20; // 1 MiB
const MAX_MAX_BYTES: u64 = 256 << 20; // 256 MiB

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
enum Mode {
    Auto,
    Jpeg,
    Pix,
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
struct Options {
    mode: Mode,
    verify: bool,
    max_bytes: u64,
}

impl Default for Options {
    fn default() -> Self {
        Self {
            mode: Mode::Auto,
            verify: true,
            max_bytes: DEFAULT_MAX_BYTES,
        }
    }
}

#[inline]
fn crc32(data: &[u8]) -> u32 {
    crc32fast::hash(data)
}

#[inline]
fn clamped_i32(v: u64) -> i32 {
    v.min(i32::MAX as u64) as i32
}

fn parse_digits_u64(s: &str) -> Option<u64> {
    if s.is_empty() || !s.bytes().all(|b| b.is_ascii_digit()) {
        return None;
    }
    s.parse::<u64>().ok()
}

fn parse_size(s: &str) -> Option<u64> {
    let lower = s.to_ascii_lowercase();
    let (digits, mult) = if let Some(r) = lower.strip_suffix("mb") {
        (r, 1u64 << 20)
    } else if let Some(r) = lower.strip_suffix("kb") {
        (r, 1u64 << 10)
    } else if let Some(r) = lower.strip_suffix('m') {
        (r, 1u64 << 20)
    } else if let Some(r) = lower.strip_suffix('k') {
        (r, 1u64 << 10)
    } else {
        (lower.as_str(), 1u64)
    };
    parse_digits_u64(digits)?.checked_mul(mult)
}

fn parse_bool(s: &str) -> Option<bool> {
    if s == "0" || s.eq_ignore_ascii_case("false") {
        Some(false)
    } else if s == "1" || s.eq_ignore_ascii_case("true") {
        Some(true)
    } else {
        None
    }
}

fn parse_options(params: &str) -> Result<Options, ClsError> {
    let mut opts = Options::default();
    let trimmed = params.trim();
    if trimmed.is_empty() {
        return Ok(opts);
    }
    for part in trimmed.split(':') {
        if part.is_empty() {
            return Err(ClsError::InvalidCompressor);
        }
        let (key, val) = part.split_once('=').ok_or(ClsError::InvalidCompressor)?;
        if key.is_empty() || val.is_empty() {
            return Err(ClsError::InvalidCompressor);
        }
        match key.to_ascii_lowercase().as_str() {
            "mode" => {
                opts.mode = match val.to_ascii_lowercase().as_str() {
                    "auto" => Mode::Auto,
                    "jpeg" | "jpg" => Mode::Jpeg,
                    "pix" | "pixel" | "pixels" => Mode::Pix,
                    _ => return Err(ClsError::InvalidCompressor),
                };
            }
            "verify" => {
                opts.verify = parse_bool(val).ok_or(ClsError::InvalidCompressor)?;
            }
            "max" => {
                let v = parse_size(val).ok_or(ClsError::InvalidCompressor)?;
                if !(MIN_MAX_BYTES..=MAX_MAX_BYTES).contains(&v) {
                    return Err(ClsError::InvalidCompressor);
                }
                opts.max_bytes = v;
            }
            _ => return Err(ClsError::InvalidCompressor),
        }
    }
    Ok(opts)
}

fn format_size(v: u64) -> String {
    if v != 0 && v % (1u64 << 20) == 0 {
        format!("{}m", v >> 20)
    } else if v != 0 && v % (1u64 << 10) == 0 {
        format!("{}k", v >> 10)
    } else {
        v.to_string()
    }
}

fn read_exact_vec(host: &ClsHost, len: usize) -> Result<Vec<u8>, ClsError> {
    let mut out = Vec::new();
    out.try_reserve_exact(len).map_err(|_| ClsError::NotEnoughMemory)?;
    let mut got = 0usize;
    let mut tmp = [0u8; 64 * 1024];
    while got < len {
        let want = (len - got).min(tmp.len());
        let n = host.partial_read(&mut tmp[..want])?;
        if n == 0 {
            return Err(ClsError::BadCompressedData);
        }
        out.extend_from_slice(&tmp[..n]);
        got += n;
    }
    Ok(out)
}

fn read_exact_buf(host: &ClsHost, dst: &mut [u8]) -> Result<bool, ClsError> {
    let mut got = 0usize;
    while got < dst.len() {
        let n = host.partial_read(&mut dst[got..])?;
        if n == 0 {
            return if got == 0 {
                Ok(false)
            } else {
                Err(ClsError::BadCompressedData)
            };
        }
        got += n;
    }
    Ok(true)
}

fn fill_buf(host: &ClsHost, buf: &mut Vec<u8>, target_len: usize) -> Result<bool, ClsError> {
    let mut eof = false;
    let mut tmp = vec![0u8; IO_QUANTUM];
    while buf.len() < target_len {
        let want = (target_len - buf.len()).min(tmp.len());
        let n = host.partial_read(&mut tmp[..want])?;
        if n == 0 {
            eof = true;
            break;
        }
        buf.extend_from_slice(&tmp[..n]);
    }
    Ok(eof)
}

fn write_stream_header(host: &ClsHost) -> Result<(), ClsError> {
    let mut hdr = [0u8; STREAM_HEADER_LEN];
    hdr[0..4].copy_from_slice(&PAQI_MAGIC);
    hdr[4] = PAQI_VERSION;
    host.full_write(&hdr).map(|_| ())
}

fn write_raw(host: &ClsHost, data: &[u8]) -> Result<(), ClsError> {
    let mut off = 0usize;
    while off < data.len() {
        let take = (data.len() - off).min(RAW_CHUNK_CAP);
        let chunk = &data[off..off + take];
        let mut hdr = [0u8; RAW_HDR_LEN];
        hdr[0] = REC_RAW;
        hdr[1..5].copy_from_slice(&(take as u32).to_le_bytes());
        hdr[5..9].copy_from_slice(&crc32(chunk).to_le_bytes());
        host.full_write(&hdr)?;
        host.full_write(chunk)?;
        off += take;
    }
    Ok(())
}

fn write_jpeg(host: &ClsHost, raw: &[u8], comp: &[u8]) -> Result<(), ClsError> {
    let mut hdr = [0u8; JPEG_HDR_LEN];
    hdr[0] = REC_JPEG;
    hdr[1..5].copy_from_slice(&(raw.len() as u32).to_le_bytes());
    hdr[5..9].copy_from_slice(&(comp.len() as u32).to_le_bytes());
    hdr[9..13].copy_from_slice(&crc32(raw).to_le_bytes());
    hdr[13..17].copy_from_slice(&crc32(comp).to_le_bytes());
    host.full_write(&hdr)?;
    host.full_write(comp)?;
    Ok(())
}

fn write_pix(
    host: &ClsHost,
    raw: &[u8],
    spec: &formats::PixSpec,
    comp: &[u8],
) -> Result<(), ClsError> {
    let prefix = &raw[..spec.prefix_len];
    let suffix = &raw[spec.suffix_off..];
    let mut hdr = [0u8; PIX_HDR_LEN];
    hdr[0] = REC_PIX;
    hdr[1..5].copy_from_slice(&(raw.len() as u32).to_le_bytes());
    hdr[5..9].copy_from_slice(&(prefix.len() as u32).to_le_bytes());
    hdr[9..13].copy_from_slice(&(suffix.len() as u32).to_le_bytes());
    hdr[13..17].copy_from_slice(&(comp.len() as u32).to_le_bytes());
    hdr[17..21].copy_from_slice(&crc32(raw).to_le_bytes());
    hdr[21..25].copy_from_slice(&crc32(comp).to_le_bytes());
    hdr[25] = spec.fmt;
    hdr[26] = spec.pad_len;
    hdr[27..29].copy_from_slice(&spec.flags.to_le_bytes());
    host.full_write(&hdr)?;
    if !prefix.is_empty() {
        host.full_write(prefix)?;
    }
    if !suffix.is_empty() {
        host.full_write(suffix)?;
    }
    host.full_write(comp)?;
    Ok(())
}

fn find_next_candidate(buf: &[u8], mode: Mode) -> usize {
    let lim = buf.len().min(RAW_CHUNK_CAP);
    if lim <= 1 {
        return lim;
    }
    for i in 1..lim {
        let b = buf[i];
        if mode != Mode::Pix && b == 0xFF && i + 2 < buf.len() && buf[i + 1] == 0xD8 && buf[i + 2] == 0xFF {
            return i;
        }
        if mode != Mode::Jpeg && b == b'B' && i + 1 < buf.len() && buf[i + 1] == b'M' {
            return i;
        }
        if mode != Mode::Jpeg && b == b'P' && i + 1 < buf.len() && buf[i + 1] == b'6' {
            return i;
        }
    }
    lim
}

fn try_compress_head(
    host: &ClsHost,
    buf: &[u8],
    eof: bool,
    opts: &Options,
) -> Result<Option<usize>, ClsError> {
    let max_b = opts.max_bytes as usize;
    if opts.mode != Mode::Pix {
        if let Some(jlen) = formats::find_jpeg_len(buf, max_b) {
            let raw = &buf[..jlen];
            if let Ok(outcome) = jpeg::transcode(raw) {
                if outcome.mode == jpeg::JpegMode::Coefficients
                    && outcome.bytes.len() + JPEG_HDR_LEN < jlen + RAW_HDR_LEN
                {
                    write_jpeg(host, raw, &outcome.bytes)?;
                    return Ok(Some(jlen));
                }
            }
            write_raw(host, raw)?;
            return Ok(Some(jlen));
        }
    }

    if opts.mode != Mode::Jpeg {
        let spec = formats::parse_bmp(buf, max_b)
            .or_else(|| formats::parse_ppm(buf, max_b))
            .or_else(|| formats::parse_tga_eof(buf, eof, max_b));
        if let Some(spec) = spec {
            let raw = &buf[..spec.file_len];
            let img = formats::extract_image_data(raw, &spec);
            let ext = match spec.fmt {
                formats::FMT_PPM_RGB => "ppm",
                formats::FMT_BMP_BGR24 | formats::FMT_BMP_BGRA32 => "bmp",
                _ => "tga",
            };
            if let Ok(comp) = paqi_encode(&img, EncodeOptions::default(), ext) {
                let overhead = PIX_HDR_LEN + spec.prefix_len + (spec.file_len - spec.suffix_off);
                if comp.len() + overhead < spec.file_len + RAW_HDR_LEN {
                    let ok = if opts.verify {
                        match paqi_decode(&comp) {
                            Ok((dec_img, _hdr)) => {
                                let prefix = &raw[..spec.prefix_len];
                                let suffix = &raw[spec.suffix_off..];
                                matches!(
                                    formats::rebuild_file_bytes(
                                        spec.fmt,
                                        spec.pad_len,
                                        prefix,
                                        suffix,
                                        &dec_img,
                                        spec.file_len,
                                    ),
                                    Some(back) if back == raw
                                )
                            }
                            Err(_) => false,
                        }
                    } else {
                        true
                    };
                    if ok {
                        write_pix(host, raw, &spec, &comp)?;
                        return Ok(Some(spec.file_len));
                    }
                }
            }
            write_raw(host, raw)?;
            return Ok(Some(spec.file_len));
        }
    }

    Ok(None)
}

pub struct PaqiPlugin;

impl ClsPlugin for PaqiPlugin {
    const ID: &'static str = "paqi";
    const VERSION: &'static str = "0.1.0-cls1";
    const THREAD_SAFE: bool = true;
    const STREAM_MODE: std::ffi::c_int =
        CLS_MODE_STREAMING | CLS_MODE_BLOCK_SAFE | CLS_MODE_DETERMINISTIC;
    const DESC: &'static str =
        "PAQI 2D context-mixing image codec (bit-exact JPEG/BMP/PPM/TGA only, Rust)";
    const HELP: &'static str =
        "Usage: -mpaqi[:mode=auto|jpeg|pix][:verify=0|1][:max=1m..256m] (PNG/TIFF/WebP/other -> RAW)";

    fn prepare(host: &ClsHost, params: &str) -> Result<(), ClsError> {
        let opts = parse_options(params)?;
        let mode_s = match opts.mode {
            Mode::Auto => "auto",
            Mode::Jpeg => "jpeg",
            Mode::Pix => "pix",
        };
        let canon = format!(
            "mode={mode_s}:verify={}:max={}",
            u8::from(opts.verify),
            format_size(opts.max_bytes)
        );
        match host.set_param_str(&canon) {
            Ok(()) | Err(ClsError::NotImplemented) => {}
            Err(e) => return Err(e),
        }
        let mem = (opts.max_bytes.saturating_mul(2)).max(160 << 20);
        host.set_block_size(clamped_i32(opts.max_bytes))?;
        host.set_memory(clamped_i32(mem))?;
        host.set_decompression_memory(clamped_i32(mem))?;
        host.set_expand_data(true)?;
        Ok(())
    }

    fn compress(host: &ClsHost, params: &str) -> Result<(), ClsError> {
        let opts = parse_options(params)?;
        let max_b = opts.max_bytes as usize;
        write_stream_header(host)?;

        let mut buf: Vec<u8> = Vec::new();
        let mut eof = false;

        loop {
            if !eof && buf.len() < max_b {
                eof = fill_buf(host, &mut buf, max_b)?;
            }
            if buf.is_empty() {
                break;
            }
            if let Some(consumed) = try_compress_head(host, &buf, eof, &opts)? {
                buf.drain(..consumed);
                continue;
            }
            let take = find_next_candidate(&buf, opts.mode);
            if take == 0 {
                break;
            }
            write_raw(host, &buf[..take])?;
            buf.drain(..take);
        }

        host.full_write(&[REC_END]).map(|_| ())
    }

    fn decompress(host: &ClsHost, params: &str) -> Result<(), ClsError> {
        let opts = parse_options(params)?;
        let max_b = opts.max_bytes;

        let mut sh = [0u8; STREAM_HEADER_LEN];
        if !read_exact_buf(host, &mut sh)? {
            return Err(ClsError::BadCompressedData);
        }
        if sh[0..4] != PAQI_MAGIC || sh[4] != PAQI_VERSION || sh[5] != 0 || sh[6] != 0 || sh[7] != 0 {
            return Err(ClsError::BadCompressedData);
        }

        let mut kind = [0u8; 1];
        loop {
            if !read_exact_buf(host, &mut kind)? {
                return Err(ClsError::BadCompressedData);
            }
            match kind[0] {
                REC_END => {
                    let mut extra = [0u8; 1];
                    if host.partial_read(&mut extra)? != 0 {
                        return Err(ClsError::BadCompressedData);
                    }
                    return Ok(());
                }
                REC_RAW => {
                    let mut rh = [0u8; RAW_HDR_LEN - 1];
                    if !read_exact_buf(host, &mut rh)? {
                        return Err(ClsError::BadCompressedData);
                    }
                    let rlen = u32::from_le_bytes([rh[0], rh[1], rh[2], rh[3]]) as u64;
                    let rcrc = u32::from_le_bytes([rh[4], rh[5], rh[6], rh[7]]);
                    if rlen > max_b || rlen > RAW_CHUNK_CAP as u64 {
                        return Err(ClsError::BadCompressedData);
                    }
                    let raw = read_exact_vec(host, rlen as usize)?;
                    if crc32(&raw) != rcrc {
                        return Err(ClsError::BadCompressedData);
                    }
                    if !raw.is_empty() {
                        host.full_write(&raw)?;
                    }
                }
                REC_JPEG => {
                    let mut jh = [0u8; JPEG_HDR_LEN - 1];
                    if !read_exact_buf(host, &mut jh)? {
                        return Err(ClsError::BadCompressedData);
                    }
                    let rlen = u32::from_le_bytes([jh[0], jh[1], jh[2], jh[3]]) as u64;
                    let clen = u32::from_le_bytes([jh[4], jh[5], jh[6], jh[7]]) as u64;
                    let rcrc = u32::from_le_bytes([jh[8], jh[9], jh[10], jh[11]]);
                    let ccrc = u32::from_le_bytes([jh[12], jh[13], jh[14], jh[15]]);
                    if rlen == 0 || clen == 0 || rlen > max_b || clen > max_b {
                        return Err(ClsError::BadCompressedData);
                    }
                    let comp = read_exact_vec(host, clen as usize)?;
                    if crc32(&comp) != ccrc {
                        return Err(ClsError::BadCompressedData);
                    }
                    let raw = jpeg::restore(&comp).map_err(|_| ClsError::BadCompressedData)?;
                    if raw.len() as u64 != rlen || crc32(&raw) != rcrc {
                        return Err(ClsError::BadCompressedData);
                    }
                    host.full_write(&raw)?;
                }
                REC_PIX => {
                    let mut ph = [0u8; PIX_HDR_LEN - 1];
                    if !read_exact_buf(host, &mut ph)? {
                        return Err(ClsError::BadCompressedData);
                    }
                    let rlen = u32::from_le_bytes([ph[0], ph[1], ph[2], ph[3]]) as u64;
                    let plen = u32::from_le_bytes([ph[4], ph[5], ph[6], ph[7]]) as u64;
                    let slen = u32::from_le_bytes([ph[8], ph[9], ph[10], ph[11]]) as u64;
                    let clen = u32::from_le_bytes([ph[12], ph[13], ph[14], ph[15]]) as u64;
                    let rcrc = u32::from_le_bytes([ph[16], ph[17], ph[18], ph[19]]);
                    let ccrc = u32::from_le_bytes([ph[20], ph[21], ph[22], ph[23]]);
                    let fmt = ph[24];
                    let pad_len = ph[25];
                    if rlen == 0 || clen == 0 || rlen > max_b || clen > max_b || plen > rlen || slen > rlen {
                        return Err(ClsError::BadCompressedData);
                    }
                    let prefix = if plen > 0 { read_exact_vec(host, plen as usize)? } else { Vec::new() };
                    let suffix = if slen > 0 { read_exact_vec(host, slen as usize)? } else { Vec::new() };
                    let comp = read_exact_vec(host, clen as usize)?;
                    if crc32(&comp) != ccrc {
                        return Err(ClsError::BadCompressedData);
                    }
                    let (img, _hdr) = paqi_decode(&comp).map_err(|_| ClsError::BadCompressedData)?;
                    let raw = formats::rebuild_file_bytes(fmt, pad_len, &prefix, &suffix, &img, rlen as usize)
                        .ok_or(ClsError::BadCompressedData)?;
                    if crc32(&raw) != rcrc {
                        return Err(ClsError::BadCompressedData);
                    }
                    host.full_write(&raw)?;
                }
                _ => return Err(ClsError::BadCompressedData),
            }
        }
    }
}

#[unsafe(no_mangle)]
pub extern "C" fn ClsMain(
    operation: std::ffi::c_int,
    callback: Option<freearc_cls::ClsCallback>,
    instance: *mut std::ffi::c_void,
) -> std::ffi::c_int {
    freearc_cls::dispatch::<PaqiPlugin>(operation, callback, instance)
}

#[cfg(test)]
mod tests {
    use super::*;
    use std::cell::RefCell;
    use std::ffi::c_void;
    use std::thread;

    struct MockHost {
        input: Vec<u8>,
        pos: usize,
        output: Vec<u8>,
        params: String,
        max_read: usize,
        stop_after: Option<usize>,
    }

    extern "C" fn mock_cb(inst: *mut c_void, op: i32, ptr: *mut c_void, n: i32) -> i32 {
        let st = unsafe { &*(inst as *const RefCell<MockHost>) };
        let mut h = st.borrow_mut();
        match op {
            freearc_cls::CLS_GET_PARAMSTR => {
                let s = h.params.as_bytes();
                if n <= 0 || s.len() >= n as usize {
                    return freearc_cls::CLS_ERROR_NOT_ENOUGH_MEMORY;
                }
                unsafe {
                    std::ptr::copy_nonoverlapping(s.as_ptr(), ptr as *mut u8, s.len());
                    *(ptr as *mut u8).add(s.len()) = 0;
                }
                freearc_cls::CLS_OK
            }
            freearc_cls::CLS_SET_PARAMSTR => freearc_cls::CLS_OK,
            freearc_cls::CLS_PARTIAL_READ | freearc_cls::CLS_FULL_READ => {
                let want = if op == freearc_cls::CLS_PARTIAL_READ {
                    (n.max(0) as usize).min(h.max_read)
                } else {
                    n.max(0) as usize
                };
                let take = want.min(h.input.len().saturating_sub(h.pos));
                if take > 0 {
                    let s = h.pos;
                    unsafe {
                        std::ptr::copy_nonoverlapping(h.input.as_ptr().add(s), ptr as *mut u8, take);
                    }
                    h.pos += take;
                }
                take as i32
            }
            freearc_cls::CLS_FULL_WRITE | freearc_cls::CLS_PARTIAL_WRITE => {
                let len = n.max(0) as usize;
                if let Some(lim) = h.stop_after {
                    if h.output.len() + len > lim {
                        return freearc_cls::CLS_ERROR_NO_MORE_DATA_REQUIRED;
                    }
                }
                let slice = unsafe { std::slice::from_raw_parts(ptr as *const u8, len) };
                h.output.extend_from_slice(slice);
                len as i32
            }
            _ => freearc_cls::CLS_OK,
        }
    }

    fn run_op(op: i32, input: Vec<u8>, params: &str, max_read: usize, stop_after: Option<usize>) -> (i32, Vec<u8>) {
        let mut cell = RefCell::new(MockHost {
            input,
            pos: 0,
            output: Vec::new(),
            params: params.to_string(),
            max_read,
            stop_after,
        });
        let rc = ClsMain(op, Some(mock_cb), &mut cell as *mut _ as *mut c_void);
        (rc, cell.into_inner().output)
    }

    fn make_ppm(w: usize, h: usize) -> Vec<u8> {
        let mut out = format!("P6\n{w} {h}\n255\n").into_bytes();
        for y in 0..h {
            for x in 0..w {
                out.push(((x * 3) & 0xff) as u8);
                out.push(((y * 5) & 0xff) as u8);
                out.push((((x ^ y) * 2) & 0xff) as u8);
            }
        }
        out
    }

    fn make_bmp(w: i32, h_signed: i32, bpp: u16, nonzero_pad: bool) -> Vec<u8> {
        let h = h_signed.unsigned_abs() as usize;
        let ch = (bpp / 8) as usize;
        let row = w as usize * ch;
        let stride = (row + 3) & !3usize;
        let img = stride * h;
        let bf_size = 54 + img;
        let mut out = vec![0u8; bf_size];
        out[0..2].copy_from_slice(b"BM");
        out[2..6].copy_from_slice(&(bf_size as u32).to_le_bytes());
        out[10..14].copy_from_slice(&54u32.to_le_bytes());
        out[14..18].copy_from_slice(&40u32.to_le_bytes());
        out[18..22].copy_from_slice(&w.to_le_bytes());
        out[22..26].copy_from_slice(&h_signed.to_le_bytes());
        out[26..28].copy_from_slice(&1u16.to_le_bytes());
        out[28..30].copy_from_slice(&bpp.to_le_bytes());
        for y in 0..h {
            for x in 0..w as usize {
                let off = 54 + y * stride + x * ch;
                out[off] = ((x * 2) & 0xff) as u8;
                out[off + 1] = ((y * 4) & 0xff) as u8;
                out[off + 2] = (((x + y) * 3) & 0xff) as u8;
                if ch == 4 {
                    out[off + 3] = 255;
                }
            }
            if nonzero_pad && stride > row {
                out[54 + y * stride + row] = 0xAB;
            }
        }
        out
    }

    fn make_tga(w: u16, h: u16, bpp: u8, footer: bool) -> Vec<u8> {
        let ch = (bpp / 8) as usize;
        let mut out = vec![0u8; 18 + w as usize * h as usize * ch];
        out[2] = 2;
        out[12..14].copy_from_slice(&w.to_le_bytes());
        out[14..16].copy_from_slice(&h.to_le_bytes());
        out[16] = bpp;
        for y in 0..h as usize {
            for x in 0..w as usize {
                let off = 18 + (y * w as usize + x) * ch;
                out[off] = ((x * 3) & 0xff) as u8;
                out[off + 1] = ((y * 7) & 0xff) as u8;
                out[off + 2] = ((x ^ y) & 0xff) as u8;
                if ch == 4 {
                    out[off + 3] = 255;
                }
            }
        }
        if footer {
            out.extend_from_slice(&[0u8; 8]);
            out.extend_from_slice(b"TRUEVISION-XFILE.\0");
        }
        out
    }

    #[test]
    fn roundtrip_bitexact_formats_and_safety() {
        let ppm = make_ppm(96, 64);
        let (rc, comp_ppm) = run_op(freearc_cls::CLS_COMPRESS, ppm.clone(), "", 1024, None);
        assert_eq!(rc, freearc_cls::CLS_OK);
        assert!(comp_ppm.len() < ppm.len(), "ppm should compress: {} vs {}", comp_ppm.len(), ppm.len());
        let (rc, back_ppm) = run_op(freearc_cls::CLS_DECOMPRESS, comp_ppm.clone(), "", 333, None);
        assert_eq!(rc, freearc_cls::CLS_OK);
        assert_eq!(back_ppm, ppm);

        // BMP 24-bit padded (width 65 -> stride 196, 1 pad byte), top-down, 32-bit, non-zero pad fallback
        for bmp in [
            make_bmp(65, 48, 24, false),
            make_bmp(65, -48, 24, false),
            make_bmp(64, 48, 32, false),
            make_bmp(65, 48, 24, true),
        ] {
            let (rc, c) = run_op(freearc_cls::CLS_COMPRESS, bmp.clone(), "", 4096, None);
            assert_eq!(rc, freearc_cls::CLS_OK);
            let (rc, b) = run_op(freearc_cls::CLS_DECOMPRESS, c, "", 2048, None);
            assert_eq!(rc, freearc_cls::CLS_OK);
            assert_eq!(b, bmp);
        }

        // TGA 24/32 with & without v2 footer
        for tga in [make_tga(64, 48, 24, false), make_tga(64, 48, 32, true)] {
            let (rc, c) = run_op(freearc_cls::CLS_COMPRESS, tga.clone(), "", usize::MAX, None);
            assert_eq!(rc, freearc_cls::CLS_OK);
            let (rc, b) = run_op(freearc_cls::CLS_DECOMPRESS, c, "", usize::MAX, None);
            assert_eq!(rc, freearc_cls::CLS_OK);
            assert_eq!(b, tga);
        }

        // Solid concatenation: raw junk + PPM + BMP + random tail
        let mut solid = b"HELLO_SOLID_PREFIX".to_vec();
        solid.extend_from_slice(&ppm);
        solid.extend_from_slice(&make_bmp(40, 32, 24, false));
        solid.extend_from_slice(b"\x89PNG\r\n\x1a\nnot_reencoded");
        let (rc, cs) = run_op(freearc_cls::CLS_COMPRESS, solid.clone(), "", 2048, None);
        assert_eq!(rc, freearc_cls::CLS_OK);
        let (rc, bs) = run_op(freearc_cls::CLS_DECOMPRESS, cs, "", 513, None);
        assert_eq!(rc, freearc_cls::CLS_OK);
        assert_eq!(bs, solid);

        // Trailing garbage + bitflip + -9 propagation + empty + bad opts
        let mut bad_tail = comp_ppm.clone();
        bad_tail.push(0x42);
        assert_eq!(run_op(freearc_cls::CLS_DECOMPRESS, bad_tail, "", 1024, None).0, freearc_cls::CLS_ERROR_BAD_COMPRESSED_DATA);
        let mut flipped = comp_ppm.clone();
        let mid = flipped.len() / 2;
        flipped[mid] ^= 0xFF;
        assert_eq!(run_op(freearc_cls::CLS_DECOMPRESS, flipped, "", 1024, None).0, freearc_cls::CLS_ERROR_BAD_COMPRESSED_DATA);
        assert_eq!(run_op(freearc_cls::CLS_DECOMPRESS, comp_ppm, "", 1024, Some(10)).0, freearc_cls::CLS_ERROR_NO_MORE_DATA_REQUIRED);

        let (rc, empty_c) = run_op(freearc_cls::CLS_COMPRESS, Vec::new(), "", 1024, None);
        assert_eq!(rc, freearc_cls::CLS_OK);
        let (rc, empty_d) = run_op(freearc_cls::CLS_DECOMPRESS, empty_c, "", 1024, None);
        assert_eq!(rc, freearc_cls::CLS_OK);
        assert!(empty_d.is_empty());

        assert_eq!(formats::probe_score(b"\x89PNG\r\n\x1a\n00000000"), 0);
        assert_eq!(formats::probe_score(&ppm), 90);
        for bad in ["mode=png", "verify=2", "max=1k", "max=512m", "bogus=1", "bare"] {
            assert_eq!(parse_options(bad), Err(ClsError::InvalidCompressor));
        }

        // Concurrent 2-thread sanity
        let handles: Vec<_> = (0..2)
            .map(|_| {
                let d = ppm.clone();
                thread::spawn(move || {
                    let (rc, c) = run_op(freearc_cls::CLS_COMPRESS, d.clone(), "", usize::MAX, None);
                    assert_eq!(rc, freearc_cls::CLS_OK);
                    let (rc, b) = run_op(freearc_cls::CLS_DECOMPRESS, c, "", usize::MAX, None);
                    assert_eq!(rc, freearc_cls::CLS_OK);
                    assert_eq!(b, d);
                })
            })
            .collect();
        for h in handles {
            h.join().unwrap();
        }
    }
}

