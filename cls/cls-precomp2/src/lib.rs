//! FreeArc-c CLS v0.10 plugin for `darkskygit/precomp2` 0.3.4.
//!
//! Wraps each precompressed PCF2 block in a versioned, self-checking `PC21`
//! stream container with double CRC-32 verification.

pub mod freearc_cls;

use freearc_cls::{
    ClsError, ClsHost, ClsPlugin, CLS_MAX_PARAMSTR_SIZE, CLS_MODE_DETERMINISTIC,
    CLS_MODE_STREAMING, CLS_MODE_WHOLE_FILE,
};
use precomp2::{DecodeConfig, EncodeConfig, Pcf2File, SegmentKind};

const PC21_MAGIC: [u8; 4] = *b"PC21";
const PC21_VERSION: u8 = 1;
const PC21_HEADER_LEN: usize = 12;
const REC_HEADER_LEN: usize = 20;

const REC_RAW: u8 = 0x00;
const REC_PC2: u8 = 0x01;
const REC_END: u8 = 0xFF;

const MIN_BLOCK: u64 = 64 * 1024;
const MAX_BLOCK: u64 = 256 * 1024 * 1024;
const MAX_CHUNK_LIMIT: u64 = MAX_BLOCK;
const IO_QUANTUM: usize = 256 * 1024;
const MIN_MAXOUT: u64 = 1024 * 1024;
const MAX_MAXOUT: u64 = 1024 * 1024 * 1024;
const MAX_WEBP_PIXELS_LIMIT: u64 = 268_435_456;

#[derive(Clone, Debug, PartialEq)]
struct Options {
    block_size: u64,
    depth: u32,
    ratio: f64,
    maxout: u64,
    pngwebp: bool,
    maxwebp: u64,
    pdfpred: bool,
    pdfdct: bool,
    pdfascii: bool,
    pdfimg: bool,
    pdffilters: u32,
    verify: bool,
}

impl Default for Options {
    fn default() -> Self {
        Self {
            block_size: 16 * 1024 * 1024,
            depth: 4,
            ratio: 16.0,
            maxout: 256 * 1024 * 1024,
            pngwebp: true,
            maxwebp: 16_777_216,
            pdfpred: true,
            pdfdct: true,
            pdfascii: true,
            pdfimg: true,
            pdffilters: 16,
            verify: true,
        }
    }
}

fn parse_digits_u64(value: &str) -> Option<u64> {
    if value.is_empty() || !value.bytes().all(|b| b.is_ascii_digit()) {
        return None;
    }
    value.parse().ok()
}

fn parse_size(value: &str) -> Option<u64> {
    let lower = value.to_ascii_lowercase();
    let (digits, multiplier) = if let Some(rest) = lower.strip_suffix("gb") {
        (rest, 1u64 << 30)
    } else if let Some(rest) = lower.strip_suffix("mb") {
        (rest, 1u64 << 20)
    } else if let Some(rest) = lower.strip_suffix("kb") {
        (rest, 1u64 << 10)
    } else if let Some(rest) = lower.strip_suffix('g') {
        (rest, 1u64 << 30)
    } else if let Some(rest) = lower.strip_suffix('m') {
        (rest, 1u64 << 20)
    } else if let Some(rest) = lower.strip_suffix('k') {
        (rest, 1u64 << 10)
    } else {
        (lower.as_str(), 1u64)
    };
    parse_digits_u64(digits)?.checked_mul(multiplier)
}

fn parse_bool(value: &str) -> Option<bool> {
    if value == "0" || value.eq_ignore_ascii_case("false") {
        Some(false)
    } else if value == "1" || value.eq_ignore_ascii_case("true") {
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
        let (key, value) = part.split_once('=').ok_or(ClsError::InvalidCompressor)?;
        if key.is_empty() || value.is_empty() {
            return Err(ClsError::InvalidCompressor);
        }
        let key = key.to_ascii_lowercase();
        match key.as_str() {
            "b" => {
                let v = parse_size(value).ok_or(ClsError::InvalidCompressor)?;
                if !(MIN_BLOCK..=MAX_BLOCK).contains(&v) {
                    return Err(ClsError::InvalidCompressor);
                }
                opts.block_size = v;
            }
            "depth" => {
                let v = parse_digits_u64(value).ok_or(ClsError::InvalidCompressor)?;
                if !(1..=8).contains(&v) {
                    return Err(ClsError::InvalidCompressor);
                }
                opts.depth = v as u32;
            }
            "ratio" => {
                let v: f64 = value.parse().map_err(|_| ClsError::InvalidCompressor)?;
                if !v.is_finite() || !(1.0..=256.0).contains(&v) {
                    return Err(ClsError::InvalidCompressor);
                }
                opts.ratio = v;
            }
            "maxout" => {
                let v = parse_size(value).ok_or(ClsError::InvalidCompressor)?;
                if !(MIN_MAXOUT..=MAX_MAXOUT).contains(&v) {
                    return Err(ClsError::InvalidCompressor);
                }
                opts.maxout = v;
            }
            "pngwebp" => {
                opts.pngwebp = parse_bool(value).ok_or(ClsError::InvalidCompressor)?;
            }
            "maxwebp" => {
                let v = parse_digits_u64(value).ok_or(ClsError::InvalidCompressor)?;
                if v > MAX_WEBP_PIXELS_LIMIT {
                    return Err(ClsError::InvalidCompressor);
                }
                opts.maxwebp = v;
            }
            "pdfpred" => {
                opts.pdfpred = parse_bool(value).ok_or(ClsError::InvalidCompressor)?;
            }
            "pdfdct" => {
                opts.pdfdct = parse_bool(value).ok_or(ClsError::InvalidCompressor)?;
            }
            "pdfascii" => {
                opts.pdfascii = parse_bool(value).ok_or(ClsError::InvalidCompressor)?;
            }
            "pdfimg" => {
                opts.pdfimg = parse_bool(value).ok_or(ClsError::InvalidCompressor)?;
            }
            "pdffilters" => {
                let v = parse_digits_u64(value).ok_or(ClsError::InvalidCompressor)?;
                if !(1..=32).contains(&v) {
                    return Err(ClsError::InvalidCompressor);
                }
                opts.pdffilters = v as u32;
            }
            "verify" => {
                opts.verify = parse_bool(value).ok_or(ClsError::InvalidCompressor)?;
            }
            _ => return Err(ClsError::InvalidCompressor),
        }
    }
    Ok(opts)
}

fn format_size(bytes: u64) -> String {
    if bytes >= 1u64 << 30 && bytes % (1u64 << 30) == 0 {
        format!("{}g", bytes >> 30)
    } else if bytes >= 1u64 << 20 && bytes % (1u64 << 20) == 0 {
        format!("{}m", bytes >> 20)
    } else if bytes >= 1u64 << 10 && bytes % (1u64 << 10) == 0 {
        format!("{}k", bytes >> 10)
    } else {
        bytes.to_string()
    }
}

fn format_bool(value: bool) -> u8 {
    if value { 1 } else { 0 }
}

fn canonical_params(o: &Options) -> String {
    format!(
        "b={}:depth={}:ratio={}:maxout={}:pngwebp={}:maxwebp={}:pdfpred={}:pdfdct={}:pdfascii={}:pdfimg={}:pdffilters={}:verify={}",
        format_size(o.block_size),
        o.depth,
        o.ratio,
        format_size(o.maxout),
        format_bool(o.pngwebp),
        o.maxwebp,
        format_bool(o.pdfpred),
        format_bool(o.pdfdct),
        format_bool(o.pdfascii),
        format_bool(o.pdfimg),
        o.pdffilters,
        format_bool(o.verify),
    )
}

fn encode_config(o: &Options) -> EncodeConfig {
    EncodeConfig {
        max_depth: o.depth,
        max_expand_ratio: o.ratio,
        max_total_output: o.maxout,
        enable_png_webp: o.pngwebp,
        max_webp_pixels: o.maxwebp,
        enable_pdf_predictor: o.pdfpred,
        enable_pdf_dct: o.pdfdct,
        enable_pdf_ascii: o.pdfascii,
        enable_pdf_images: o.pdfimg,
        max_pdf_filters: o.pdffilters,
    }
}

fn decode_config(max_depth: u32, maxout: u64) -> DecodeConfig {
    DecodeConfig {
        max_depth,
        max_total_output: maxout,
        recover: false,
    }
}

fn crc32(data: &[u8]) -> u32 {
    let mut hasher = crc32fast::Hasher::new();
    hasher.update(data);
    hasher.finalize()
}

fn u64_to_i32(value: u64) -> i32 {
    value.min(i32::MAX as u64) as i32
}

fn record_header(kind: u8, raw_len: u32, pay_len: u32, raw_crc: u32, pay_crc: u32) -> [u8; REC_HEADER_LEN] {
    let mut out = [0u8; REC_HEADER_LEN];
    out[0] = kind;
    out[4..8].copy_from_slice(&raw_len.to_le_bytes());
    out[8..12].copy_from_slice(&pay_len.to_le_bytes());
    out[12..16].copy_from_slice(&raw_crc.to_le_bytes());
    out[16..20].copy_from_slice(&pay_crc.to_le_bytes());
    out
}

/// Minimal host I/O surface, abstract so unit tests can inject trickle reads
/// and custom write errors (including `CLS_ERROR_NO_MORE_DATA_REQUIRED`).
trait HostIo {
    fn read_chunk(&mut self, buf: &mut [u8]) -> Result<usize, ClsError>;
    fn write_all(&mut self, buf: &[u8]) -> Result<(), ClsError>;
}

struct ClsHostIo<'a> {
    host: &'a ClsHost,
}

impl HostIo for ClsHostIo<'_> {
    fn read_chunk(&mut self, buf: &mut [u8]) -> Result<usize, ClsError> {
        self.host.full_read(buf)
    }

    fn write_all(&mut self, buf: &[u8]) -> Result<(), ClsError> {
        self.host.full_write(buf).map(|_| ())
    }
}

/// Reads exactly `buf.len()` bytes, tolerating arbitrary short reads. A clean
/// EOF or a truncated read is reported as `BadCompressedData`.
fn read_exact_strict(io: &mut dyn HostIo, buf: &mut [u8]) -> Result<(), ClsError> {
    let mut total = 0usize;
    while total < buf.len() {
        let got = io.read_chunk(&mut buf[total..])?;
        if got == 0 {
            return Err(ClsError::BadCompressedData);
        }
        if got > buf.len() - total {
            return Err(ClsError::BadCompressedData);
        }
        total += got;
    }
    Ok(())
}

/// Reads exactly `total_len` bytes in bounded quanta so a forged or truncated
/// record header cannot force an upfront allocation of up to `maxout` bytes.
fn read_exact_vec(io: &mut dyn HostIo, total_len: usize) -> Result<Vec<u8>, ClsError> {
    let mut out = Vec::new();
    out.try_reserve_exact(total_len.min(IO_QUANTUM))
        .map_err(|_| ClsError::NotEnoughMemory)?;
    let mut remaining = total_len;
    while remaining > 0 {
        let take = remaining.min(IO_QUANTUM);
        let start = out.len();
        out.try_reserve(take).map_err(|_| ClsError::NotEnoughMemory)?;
        out.resize(start + take, 0);
        read_exact_strict(io, &mut out[start..])?;
        remaining -= take;
    }
    Ok(out)
}

/// Reads up to `buf.len()` bytes into `buf` across trickle reads. Returns 0
/// only at clean EOF.
fn read_block(io: &mut dyn HostIo, buf: &mut [u8]) -> Result<usize, ClsError> {
    let mut total = 0usize;
    while total < buf.len() {
        let got = io.read_chunk(&mut buf[total..])?;
        if got == 0 {
            break;
        }
        if got > buf.len() - total {
            return Err(ClsError::BadCompressedData);
        }
        total += got;
    }
    Ok(total)
}

fn is_pure_literal_pcf2(encoded: &[u8], chunk: &[u8]) -> bool {
    match Pcf2File::decode(encoded) {
        Ok(file) => {
            file.segments.len() == 1
                && file.segments[0].kind == SegmentKind::Lit as u8
                && file.segments[0].data == chunk
        }
        Err(_) => false,
    }
}

fn compress_stream(io: &mut dyn HostIo, opts: &Options) -> Result<(), ClsError> {
    if !(1..=8).contains(&opts.depth) {
        return Err(ClsError::InvalidCompressor);
    }
    if opts.maxout == 0 {
        return Err(ClsError::InvalidCompressor);
    }

    let mut header = [0u8; PC21_HEADER_LEN];
    header[0..4].copy_from_slice(&PC21_MAGIC);
    header[4] = PC21_VERSION;
    header[5] = 0;
    header[6..8].copy_from_slice(&(opts.depth as u16).to_le_bytes());
    let header_crc = crc32(&header[..8]);
    header[8..12].copy_from_slice(&header_crc.to_le_bytes());
    io.write_all(&header)?;

    let effective_block = opts
        .block_size
        .min(opts.maxout)
        .min(MAX_CHUNK_LIMIT)
        .max(1) as usize;
    let mut buf = vec![0u8; effective_block];
    let enc_cfg = encode_config(opts);
    let dec_cfg = decode_config(opts.depth, opts.maxout);

    loop {
        let n = read_block(io, &mut buf)?;
        if n == 0 {
            break;
        }
        let chunk = &buf[..n];
        let raw_len = n as u32;
        let raw_crc = crc32(chunk);

        let mut encoded_payload: Option<Vec<u8>> = None;
        if let Ok(encoded) = precomp2::encode_bytes(chunk, &enc_cfg) {
            if !encoded.is_empty()
                && encoded.len() as u64 <= opts.maxout
                && !is_pure_literal_pcf2(&encoded, chunk)
            {
                let mut verified = true;
                if opts.verify {
                    verified = match precomp2::decode_bytes(&encoded, &dec_cfg) {
                        Ok(decoded) => decoded.as_slice() == chunk,
                        Err(_) => false,
                    };
                }
                if verified {
                    encoded_payload = Some(encoded);
                }
            }
        }

        if let Some(payload) = encoded_payload {
            let pay_len = payload.len() as u32;
            let pay_crc = crc32(&payload);
            let rec = record_header(REC_PC2, raw_len, pay_len, raw_crc, pay_crc);
            io.write_all(&rec)?;
            io.write_all(&payload)?;
        } else {
            let rec = record_header(REC_RAW, raw_len, raw_len, raw_crc, raw_crc);
            io.write_all(&rec)?;
            io.write_all(chunk)?;
        }
    }

    let end = record_header(REC_END, 0, 0, 0, 0);
    io.write_all(&end)?;
    Ok(())
}

type Pcf2DecodeFn<'a> = dyn Fn(&[u8], &DecodeConfig) -> Result<Vec<u8>, precomp2::Error> + 'a;

fn decompress_stream(io: &mut dyn HostIo, opts: &Options) -> Result<(), ClsError> {
    decompress_stream_with(io, opts, &|payload, cfg| precomp2::decode_bytes(payload, cfg))
}

fn decompress_stream_with(
    io: &mut dyn HostIo,
    opts: &Options,
    decode: &Pcf2DecodeFn<'_>,
) -> Result<(), ClsError> {
    let mut header = [0u8; PC21_HEADER_LEN];
    read_exact_strict(io, &mut header)?;
    if header[0..4] != PC21_MAGIC {
        return Err(ClsError::BadCompressedData);
    }
    if header[4] != PC21_VERSION {
        return Err(ClsError::BadCompressedData);
    }
    if header[5] != 0 {
        return Err(ClsError::BadCompressedData);
    }
    let max_depth = u16::from_le_bytes([header[6], header[7]]);
    if !(1..=8).contains(&max_depth) {
        return Err(ClsError::BadCompressedData);
    }
    let header_crc = u32::from_le_bytes([header[8], header[9], header[10], header[11]]);
    if header_crc != crc32(&header[..8]) {
        return Err(ClsError::BadCompressedData);
    }

    let dec_cfg = decode_config(max_depth as u32, opts.maxout);
    let maxout = opts.maxout;

    loop {
        let mut rec = [0u8; REC_HEADER_LEN];
        read_exact_strict(io, &mut rec)?;
        let kind = rec[0];
        if rec[1] != 0 || rec[2] != 0 || rec[3] != 0 {
            return Err(ClsError::BadCompressedData);
        }
        let raw_len = u32::from_le_bytes([rec[4], rec[5], rec[6], rec[7]]);
        let pay_len = u32::from_le_bytes([rec[8], rec[9], rec[10], rec[11]]);
        let raw_crc = u32::from_le_bytes([rec[12], rec[13], rec[14], rec[15]]);
        let pay_crc = u32::from_le_bytes([rec[16], rec[17], rec[18], rec[19]]);

        match kind {
            REC_END => {
                if raw_len != 0 || pay_len != 0 || raw_crc != 0 || pay_crc != 0 {
                    return Err(ClsError::BadCompressedData);
                }
                let mut extra = [0u8; 1];
                let got = io.read_chunk(&mut extra)?;
                if got > 0 {
                    return Err(ClsError::BadCompressedData);
                }
                return Ok(());
            }
            REC_RAW => {
                if raw_len != pay_len || raw_len == 0 || raw_crc != pay_crc {
                    return Err(ClsError::BadCompressedData);
                }
                let len = raw_len as u64;
                if len > maxout || len > MAX_CHUNK_LIMIT {
                    return Err(ClsError::BadCompressedData);
                }
                let data = read_exact_vec(io, raw_len as usize)?;
                if crc32(&data) != raw_crc {
                    return Err(ClsError::BadCompressedData);
                }
                io.write_all(&data)?;
            }
            REC_PC2 => {
                if raw_len == 0 || pay_len == 0 {
                    return Err(ClsError::BadCompressedData);
                }
                let raw_len64 = raw_len as u64;
                let pay_len64 = pay_len as u64;
                if raw_len64 > maxout || raw_len64 > MAX_CHUNK_LIMIT {
                    return Err(ClsError::BadCompressedData);
                }
                if pay_len64 > maxout {
                    return Err(ClsError::BadCompressedData);
                }
                let payload = read_exact_vec(io, pay_len as usize)?;
                if crc32(&payload) != pay_crc {
                    return Err(ClsError::BadCompressedData);
                }
                let decoded = decode(&payload, &dec_cfg).map_err(|_| ClsError::BadCompressedData)?;
                if decoded.len() as u64 != raw_len64 {
                    return Err(ClsError::BadCompressedData);
                }
                if crc32(&decoded) != raw_crc {
                    return Err(ClsError::BadCompressedData);
                }
                io.write_all(&decoded)?;
            }
            _ => return Err(ClsError::BadCompressedData),
        }
    }
}

pub struct Precomp2Plugin;

impl ClsPlugin for Precomp2Plugin {
    const ID: &'static str = "precomp2";
    const VERSION: &'static str = "0.3.4-cls1";
    const THREAD_SAFE: bool = true;
    const STREAM_MODE: std::ffi::c_int =
        CLS_MODE_STREAMING | CLS_MODE_WHOLE_FILE | CLS_MODE_DETERMINISTIC;
    const DESC: &'static str = "Modern deflate/PNG/WebP/PDF precompressor (Rust)";
    const HELP: &'static str = "Usage: -mprecomp2[:b=size][:depth=n][:ratio=f][:maxout=size][:pngwebp=0|1][:verify=0|1]";

    fn probe(host: &ClsHost) -> Result<std::ffi::c_int, ClsError> {
        let mut buf = [0u8; 64];
        let got = host.full_read(&mut buf)?;
        let s = &buf[..got];
        let score = if s.starts_with(b"%PDF-") {
            95
        } else if s.starts_with(b"\x89PNG\r\n\x1a\n") {
            95
        } else if s.starts_with(b"UnityFS\0") {
            95
        } else if s.starts_with(b"PK\x03\x04") {
            90
        } else if s.len() >= 3 && s[0] == 0x1F && s[1] == 0x8B && s[2] == 0x08 {
            90
        } else if s.len() >= 3 && s[0] == 0xFF && s[1] == 0xD8 && s[2] == 0xFF {
            85
        } else if s.len() >= 4
            && s[0] == b'B'
            && s[1] == b'Z'
            && s[2] == b'h'
            && (b'1'..=b'9').contains(&s[3])
        {
            80
        } else {
            0
        };
        Ok(score)
    }

    fn prepare(host: &ClsHost, params: &str) -> Result<(), ClsError> {
        let opts = parse_options(params)?;
        host.set_expand_data(true)?;
        host.set_block_size(u64_to_i32(opts.block_size))?;
        let eff_block = opts.block_size.min(opts.maxout).min(MAX_CHUNK_LIMIT);
        let compress_mem = eff_block.saturating_mul(3).saturating_add(64 << 20);
        host.set_memory(u64_to_i32(compress_mem))?;
        let decompress_mem = eff_block.saturating_mul(2).saturating_add(64 << 20);
        host.set_decompression_memory(u64_to_i32(decompress_mem))?;
        let canonical = canonical_params(&opts);
        if canonical.len() < CLS_MAX_PARAMSTR_SIZE {
            host.set_param_str(&canonical)?;
        }
        Ok(())
    }

    fn compress(host: &ClsHost, params: &str) -> Result<(), ClsError> {
        let opts = parse_options(params)?;
        let mut io = ClsHostIo { host };
        compress_stream(&mut io, &opts)
    }

    fn decompress(host: &ClsHost, params: &str) -> Result<(), ClsError> {
        let opts = parse_options(params)?;
        let mut io = ClsHostIo { host };
        decompress_stream(&mut io, &opts)
    }
}

export_cls!(Precomp2Plugin);

#[cfg(test)]
mod tests {
    use super::*;
    use crate::freearc_cls::{
        dispatch, CLS_COMPRESS, CLS_DECOMPRESS, CLS_GET_PARAMSTR, CLS_INIT,
        CLS_PREPARE_METHOD, CLS_FULL_READ, CLS_FULL_WRITE, CLS_ERROR_GENERAL,
        CLS_ERROR_NO_MORE_DATA_REQUIRED,
    };
    use std::ffi::{c_int, c_void};
    use std::fs;
    use std::path::PathBuf;
    use std::sync::atomic::{AtomicUsize, Ordering};
    use std::sync::{Arc, Barrier, Mutex};

    const B64_BZIP2: &[u8] = b"QlpoOTFBWSZTWc1erpcAArh/////////////////////////////////////////////sAFZoYSY\n\
ACYAAmAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAABlTTAAAAAmAABMAATAAAAEYBMAABMAAAA\n\
AAAAAAAAAAAAAAAABMElVJ+oammjQ9TwoaAAADNTRpoDQAAAAAPUAYnpDT1AA0AAaaAAAAAAAAAA\n\
AaGgNNNAAABNniTMPL09spO+Sh9lMqfpXLJazlzRq2by+YTF/mUzmk1hJvcwEOABDCSCczqdzyez\n\
6f0Cg0KhwQCKLRqPAQLiHAEQTWDARSn1yAilgx2eHo+AAB9gD4gP0BBQkP9IiKjI6QkpSWmJqcnq\n\
CipKaoqqyusLK0tri6vfv+L7A2AIcgIcAIqgCHNMAQ8wIAhgBF1dAIdAIiQEQDoBDK9Xu+OwEQ8R\n\
fXYCIlqAhoAi/MAIZgIfmAEPgCHoBD28JIP83QIwDYBDMBDVsgQ2isC7ZAIwT+Aho3weEwuGw+Ix\n\
OKxeMi8bjoaHiImKi4yNjo+QkZKTlJWWl5iZmpucnZ6foKGio6SlpqeoqaqrrK2ur7CxsrO0tba3\n\
uLm6u7y9vr/AwcLDxMXGx8jJysvMzc7P0NHS09TV1tfY2drb3N3e3+Dh4uPk5ebn6Onq6+zt7u/w\n\
8fLz9PX29/j5+vv8/RdyRThQkM1erpc=\n";

    struct MockIo {
        input: Vec<u8>,
        pos: usize,
        output: Vec<u8>,
        max_read: usize,
        fail_write_after: Option<usize>,
    }

    impl MockIo {
        fn new(input: Vec<u8>) -> Self {
            Self {
                input,
                pos: 0,
                output: Vec::new(),
                max_read: usize::MAX,
                fail_write_after: None,
            }
        }

        fn trickle(input: Vec<u8>, max_read: usize) -> Self {
            let mut io = Self::new(input);
            io.max_read = max_read;
            io
        }
    }

    impl HostIo for MockIo {
        fn read_chunk(&mut self, buf: &mut [u8]) -> Result<usize, ClsError> {
            if self.pos >= self.input.len() || buf.is_empty() {
                return Ok(0);
            }
            let n = buf.len().min(self.max_read).min(self.input.len() - self.pos);
            buf[..n].copy_from_slice(&self.input[self.pos..self.pos + n]);
            self.pos += n;
            Ok(n)
        }

        fn write_all(&mut self, buf: &[u8]) -> Result<(), ClsError> {
            if let Some(limit) = self.fail_write_after {
                if self.output.len() >= limit {
                    return Err(ClsError::NoMoreDataRequired);
                }
            }
            self.output.extend_from_slice(buf);
            Ok(())
        }
    }

    fn compress_bytes(data: &[u8], opts: &Options) -> Result<Vec<u8>, ClsError> {
        let mut io = MockIo::new(data.to_vec());
        compress_stream(&mut io, opts)?;
        Ok(io.output)
    }

    fn compress_trickle(data: &[u8], opts: &Options, chunk: usize) -> Result<Vec<u8>, ClsError> {
        let mut io = MockIo::trickle(data.to_vec(), chunk);
        compress_stream(&mut io, opts)?;
        Ok(io.output)
    }

    fn decompress_bytes(stream: &[u8], opts: &Options) -> Result<Vec<u8>, ClsError> {
        let mut io = MockIo::new(stream.to_vec());
        decompress_stream(&mut io, opts)?;
        Ok(io.output)
    }

    fn decompress_trickle(stream: &[u8], opts: &Options, chunk: usize) -> Result<Vec<u8>, ClsError> {
        let mut io = MockIo::trickle(stream.to_vec(), chunk);
        decompress_stream(&mut io, opts)?;
        Ok(io.output)
    }

    fn try_fixture(name: &str) -> Option<Vec<u8>> {
        let base = if let Ok(dir) = std::env::var("PRECOMP2_FIXTURES_DIR") {
            PathBuf::from(dir)
        } else {
            let mut path = PathBuf::from(env!("CARGO_MANIFEST_DIR"));
            path.push("../tests/fixtures");
            path
        };
        let path = base.join(name);
        if !path.is_file() {
            return None;
        }
        Some(fs::read(&path).unwrap_or_else(|e| panic!("read {}: {e}", path.display())))
    }

    #[test]
    fn truncated_huge_record_rejected_without_full_alloc() {
        let opts = Options::default();
        let mut stream = Vec::new();
        stream.extend_from_slice(&valid_header(4));
        stream.extend_from_slice(&record_header(
            REC_PC2,
            256 * 1024 * 1024,
            256 * 1024 * 1024,
            0x1234_5678,
            0x8765_4321,
        ));
        stream.extend_from_slice(&[0u8; 64]);
        assert_eq!(
            decompress_bytes(&stream, &opts),
            Err(ClsError::BadCompressedData)
        );
    }

    #[test]
    fn probe_and_stream_mode_v011() {
        let mut h = Box::new(Harness {
            params: "",
            input: b"%PDF-1.7\n".to_vec(),
            pos: 0,
            output: vec![],
            trickle: 0,
            fail_write: false,
        });
        let rc = dispatch::<Precomp2Plugin>(
            freearc_cls::CLS_PROBE,
            Some(harness_cb),
            (&mut *h as *mut Harness).cast::<c_void>(),
        );
        assert_eq!(rc, 95);

        h.input = b"NOT_A_KNOWN_HEADER".to_vec();
        h.pos = 0;
        let rc = dispatch::<Precomp2Plugin>(
            freearc_cls::CLS_PROBE,
            Some(harness_cb),
            (&mut *h as *mut Harness).cast::<c_void>(),
        );
        assert_eq!(rc, 0);
    }

    fn valid_header(depth: u16) -> [u8; PC21_HEADER_LEN] {
        let mut header = [0u8; PC21_HEADER_LEN];
        header[0..4].copy_from_slice(&PC21_MAGIC);
        header[4] = PC21_VERSION;
        header[5] = 0;
        header[6..8].copy_from_slice(&depth.to_le_bytes());
        let crc = crc32(&header[..8]);
        header[8..12].copy_from_slice(&crc.to_le_bytes());
        header
    }

    fn stream_with_records(records: &[u8]) -> Vec<u8> {
        let mut out = valid_header(4).to_vec();
        out.extend_from_slice(records);
        out
    }

    fn build_png_rgba(width: u32, height: u32, pixels: &[u8]) -> Vec<u8> {
        use std::io::Write as _;
        let row_bytes = width as usize * 4;
        assert_eq!(pixels.len(), row_bytes * height as usize);
        let mut raw = Vec::with_capacity((row_bytes + 1) * height as usize);
        for row in 0..height as usize {
            raw.push(0);
            let start = row * row_bytes;
            raw.extend_from_slice(&pixels[start..start + row_bytes]);
        }
        let mut encoder =
            flate2::write::ZlibEncoder::new(Vec::new(), flate2::Compression::new(6));
        encoder.write_all(&raw).unwrap();
        let compressed = encoder.finish().unwrap();
        let mut out = Vec::new();
        out.extend_from_slice(b"\x89PNG\r\n\x1a\n");
        let mut ihdr = Vec::with_capacity(13);
        ihdr.extend_from_slice(&width.to_be_bytes());
        ihdr.extend_from_slice(&height.to_be_bytes());
        ihdr.extend_from_slice(&[8, 6, 0, 0, 0]);
        write_png_chunk(&mut out, b"IHDR", &ihdr);
        write_png_chunk(&mut out, b"IDAT", &compressed);
        write_png_chunk(&mut out, b"IEND", &[]);
        out
    }

    fn write_png_chunk(out: &mut Vec<u8>, kind: &[u8; 4], data: &[u8]) {
        out.extend_from_slice(&(data.len() as u32).to_be_bytes());
        out.extend_from_slice(kind);
        out.extend_from_slice(data);
        let mut hasher = crc32fast::Hasher::new();
        hasher.update(kind);
        hasher.update(data);
        out.extend_from_slice(&hasher.finalize().to_be_bytes());
    }

    fn synthetic_alpha_zero_png() -> Vec<u8> {
        let width = 64u32;
        let height = 64u32;
        let mut pixels = Vec::with_capacity((width * height * 4) as usize);
        for y in 0..height {
            for x in 0..width {
                let r = ((x * 3 + y) % 256) as u8;
                let g = ((y * 5 + x / 2) % 256) as u8;
                let b = (((x + y) * 2) % 256) as u8;
                let a = if (x + y) % 3 == 0 { 0 } else { 255 };
                pixels.extend_from_slice(&[r, g, b, a]);
            }
        }
        build_png_rgba(width, height, &pixels)
    }

    #[test]
    fn empty_stream_roundtrip_is_32_bytes() {
        let opts = Options::default();
        let compressed = compress_bytes(&[], &opts).expect("compress empty");
        assert_eq!(compressed.len(), 32);
        assert_eq!(&compressed[0..4], b"PC21");
        assert_eq!(compressed[4], 1);
        assert_eq!(compressed[5], 0);
        let end = &compressed[12..32];
        assert_eq!(end[0], REC_END);
        assert!(end[1..].iter().all(|&b| b == 0));
        let decoded = decompress_bytes(&compressed, &opts).expect("decompress empty");
        assert!(decoded.is_empty());
    }

    #[test]
    fn roundtrip_plain_and_fixtures() {
        let opts = Options::default();
        let data = b"hello precomp2 cls world \x00\xff repeated repeated repeated";
        let compressed = compress_bytes(data, &opts).unwrap();
        assert_eq!(decompress_bytes(&compressed, &opts).unwrap(), data);

        for name in [
            "minimal.jpg",
            "minimal.png",
            "pdf-v1-0.pdf",
            "pdf-v1-1.pdf",
            "pdf-v1-2.pdf",
            "qpdf/filter-abbreviation.pdf",
            "qpdf/jpeg-qstream.pdf",
            "qpdf/image-streams-small.pdf",
        ] {
            let Some(input) = try_fixture(name) else { continue };
            let compressed = compress_bytes(&input, &opts).unwrap();
            let decoded = decompress_bytes(&compressed, &opts).unwrap();
            assert_eq!(decoded, input, "roundtrip {name}");
        }
    }

    #[test]
    fn trickle_reads_17_and_5_bytes() {
        let opts = Options::default();
        let input = try_fixture("qpdf/filter-abbreviation.pdf")
            .unwrap_or_else(synthetic_alpha_zero_png);
        for chunk in [17usize, 5usize] {
            let compressed = compress_trickle(&input, &opts, chunk).expect("trickle compress");
            assert_eq!(
                decompress_trickle(&compressed, &opts, chunk).expect("trickle decompress"),
                input,
                "trickle {chunk}"
            );
        }
        let empty = compress_trickle(&[], &opts, 5).unwrap();
        assert_eq!(empty.len(), 32);
        assert_eq!(decompress_trickle(&empty, &opts, 5).unwrap(), b"");
    }

    #[test]
    fn header_validation_rejects_corruption() {
        let opts = Options::default();
        let base = compress_bytes(b"payload", &opts).unwrap();

        let mut bad = base.clone();
        bad[0] ^= 1;
        assert_eq!(decompress_bytes(&bad, &opts), Err(ClsError::BadCompressedData));

        let mut bad = base.clone();
        bad[4] = 2;
        assert_eq!(decompress_bytes(&bad, &opts), Err(ClsError::BadCompressedData));

        let mut bad = base.clone();
        bad[5] = 1;
        assert_eq!(decompress_bytes(&bad, &opts), Err(ClsError::BadCompressedData));

        let mut bad = base.clone();
        bad[8] ^= 0x80;
        assert_eq!(decompress_bytes(&bad, &opts), Err(ClsError::BadCompressedData));

        for depth in [0u16, 9, u16::MAX] {
            let hdr = valid_header(depth);
            let mut bad = hdr.to_vec();
            bad.extend_from_slice(&record_header(REC_END, 0, 0, 0, 0));
            assert_eq!(decompress_bytes(&bad, &opts), Err(ClsError::BadCompressedData));
        }
        // Depth 8 is valid in the header.
        let mut ok = valid_header(8).to_vec();
        ok.extend_from_slice(&record_header(REC_END, 0, 0, 0, 0));
        assert_eq!(decompress_bytes(&ok, &opts).unwrap(), b"");
    }

    #[test]
    fn record_validation_rejects_bad_fields() {
        let opts = Options::default();

        let mut rec = record_header(REC_END, 0, 0, 0, 0);
        rec[1] = 1;
        assert_eq!(
            decompress_bytes(&stream_with_records(&rec), &opts),
            Err(ClsError::BadCompressedData)
        );

        let mut rec = record_header(REC_END, 0, 0, 0, 0);
        rec[0] = 0x42;
        assert_eq!(
            decompress_bytes(&stream_with_records(&rec), &opts),
            Err(ClsError::BadCompressedData)
        );

        // kRecEnd with non-zero payload length or CRC.
        let rec = record_header(REC_END, 0, 1, 0, 0);
        assert_eq!(
            decompress_bytes(&stream_with_records(&rec), &opts),
            Err(ClsError::BadCompressedData)
        );
        let rec = record_header(REC_END, 0, 0, 1, 0);
        assert_eq!(
            decompress_bytes(&stream_with_records(&rec), &opts),
            Err(ClsError::BadCompressedData)
        );

        // kRecRaw with raw_len != pay_len.
        let rec = record_header(REC_RAW, 4, 5, 0, 0);
        assert_eq!(
            decompress_bytes(&stream_with_records(&rec), &opts),
            Err(ClsError::BadCompressedData)
        );
        // kRecRaw with zero lengths.
        let rec = record_header(REC_RAW, 0, 0, 0, 0);
        assert_eq!(
            decompress_bytes(&stream_with_records(&rec), &opts),
            Err(ClsError::BadCompressedData)
        );
        // kRecRaw with differing CRCs.
        let rec = record_header(REC_RAW, 1, 1, 10, 11);
        let mut s = stream_with_records(&rec);
        s.push(b'a');
        assert_eq!(decompress_bytes(&s, &opts), Err(ClsError::BadCompressedData));
        // kRecRaw with wrong payload CRC.
        let rec = record_header(REC_RAW, 1, 1, 10, 10);
        let mut s = stream_with_records(&rec);
        s.push(b'a');
        assert_eq!(decompress_bytes(&s, &opts), Err(ClsError::BadCompressedData));

        // Forged huge lengths must be rejected before any allocation.
        let rec = record_header(REC_RAW, u32::MAX, u32::MAX, 0, 0);
        assert_eq!(
            decompress_bytes(&stream_with_records(&rec), &opts),
            Err(ClsError::BadCompressedData)
        );
        let rec = record_header(REC_PC2, u32::MAX, u32::MAX, 0, 0);
        assert_eq!(
            decompress_bytes(&stream_with_records(&rec), &opts),
            Err(ClsError::BadCompressedData)
        );
        let rec = record_header(REC_PC2, 1, u32::MAX, 0, 0);
        assert_eq!(
            decompress_bytes(&stream_with_records(&rec), &opts),
            Err(ClsError::BadCompressedData)
        );

        // raw_len above the 256 MiB chunk cap, even with a 1 GiB maxout.
        let mut big = Options::default();
        big.maxout = MAX_MAXOUT;
        let rec = record_header(REC_RAW, (MAX_CHUNK_LIMIT + 1) as u32, (MAX_CHUNK_LIMIT + 1) as u32, 0, 0);
        assert_eq!(
            decompress_bytes(&stream_with_records(&rec), &big),
            Err(ClsError::BadCompressedData)
        );
        let rec = record_header(REC_PC2, (MAX_CHUNK_LIMIT + 1) as u32, 1, 0, 0);
        assert_eq!(
            decompress_bytes(&stream_with_records(&rec), &big),
            Err(ClsError::BadCompressedData)
        );
    }

    fn first_pc2_record(stream: &[u8]) -> (usize, usize, usize) {
        // Returns (record_header_offset, payload_offset, payload_len).
        assert_eq!(&stream[0..4], b"PC21");
        let off = PC21_HEADER_LEN;
        assert_eq!(stream[off], REC_PC2, "expected kRecPc2 record");
        let pay_len = u32::from_le_bytes([
            stream[off + 8],
            stream[off + 9],
            stream[off + 10],
            stream[off + 11],
        ]) as usize;
        (off, off + REC_HEADER_LEN, pay_len)
    }

    fn first_pc2_payload(stream: &[u8]) -> &[u8] {
        let (_, pay_off, pay_len) = first_pc2_record(stream);
        &stream[pay_off..pay_off + pay_len]
    }

    #[test]
    fn pc2_bitflip_rejected_by_pay_crc_before_decoder() {
        let opts = Options::default();
        let input = try_fixture("minimal.jpg").unwrap_or_else(synthetic_alpha_zero_png);
        let compressed = compress_bytes(&input, &opts).unwrap();
        let (_rec_off, pay_off, pay_len) = first_pc2_record(&compressed);
        assert!(pay_len > 0);

        let mut corrupted = compressed.clone();
        corrupted[pay_off + pay_len / 2] ^= 0x01;

        let calls = AtomicUsize::new(0);
        let decoder = |_: &[u8], _: &DecodeConfig| -> Result<Vec<u8>, precomp2::Error> {
            calls.fetch_add(1, Ordering::SeqCst);
            panic!("upstream decoder must not be called when pay_crc mismatches");
        };
        let mut io = MockIo::new(corrupted);
        let err = decompress_stream_with(&mut io, &opts, &decoder).unwrap_err();
        assert_eq!(err, ClsError::BadCompressedData);
        assert_eq!(calls.load(Ordering::SeqCst), 0);
    }

    #[test]
    fn pc2_inconsistent_raw_len_or_raw_crc_rejected() {
        let opts = Options::default();
        let input = try_fixture("minimal.jpg").unwrap_or_else(synthetic_alpha_zero_png);
        let compressed = compress_bytes(&input, &opts).unwrap();
        let (rec_off, _pay_off, _pay_len) = first_pc2_record(&compressed);

        // Valid payload, valid decode, but corrupted raw_crc in the record header.
        let mut bad_crc = compressed.clone();
        bad_crc[rec_off + 12] ^= 0x01;
        assert_eq!(
            decompress_bytes(&bad_crc, &opts),
            Err(ClsError::BadCompressedData)
        );

        // Valid payload, valid decode, but raw_len one byte too large.
        let mut bad_len = compressed.clone();
        let raw_len = u32::from_le_bytes([
            bad_len[rec_off + 4],
            bad_len[rec_off + 5],
            bad_len[rec_off + 6],
            bad_len[rec_off + 7],
        ]);
        bad_len[rec_off + 4..rec_off + 8].copy_from_slice(&(raw_len + 1).to_le_bytes());
        assert_eq!(
            decompress_bytes(&bad_len, &opts),
            Err(ClsError::BadCompressedData)
        );

        // Synthetic decoder returning the wrong bytes triggers raw_crc check.
        let pay = b"decoded-bytes".to_vec();
        let rec = record_header(REC_PC2, pay.len() as u32, 1, crc32(&pay) ^ 0x55, crc32(b"x"));
        let mut stream = stream_with_records(&rec);
        stream.push(b'x');
        stream.extend_from_slice(&record_header(REC_END, 0, 0, 0, 0));
        let decoder = |_: &[u8], _: &DecodeConfig| -> Result<Vec<u8>, precomp2::Error> { Ok(pay.clone()) };
        let mut io = MockIo::new(stream);
        assert_eq!(
            decompress_stream_with(&mut io, &opts, &decoder).unwrap_err(),
            ClsError::BadCompressedData
        );
    }

    #[test]
    fn truncations_and_trailing_bytes_rejected() {
        let opts = Options::default();
        let input = try_fixture("qpdf/filter-abbreviation.pdf")
            .unwrap_or_else(synthetic_alpha_zero_png);
        let compressed = compress_bytes(&input, &opts).unwrap();
        let (rec_off, pay_off, pay_len) = first_pc2_record(&compressed);

        for cut in [
            0usize,
            1,
            5,
            11,
            PC21_HEADER_LEN,
            PC21_HEADER_LEN + 1,
            rec_off + 10,
            rec_off + REC_HEADER_LEN,
            pay_off + 1,
            pay_off + pay_len / 2,
            pay_off + pay_len,
            compressed.len() - 1,
            compressed.len() - REC_HEADER_LEN,
        ] {
            assert!(
                decompress_bytes(&compressed[..cut], &opts).is_err(),
                "truncated at {cut} must fail"
            );
        }

        let mut trailing = compressed.clone();
        trailing.push(0);
        assert_eq!(
            decompress_bytes(&trailing, &opts),
            Err(ClsError::BadCompressedData)
        );
        let mut trailing = compressed.clone();
        trailing.extend_from_slice(b"junk");
        assert_eq!(
            decompress_bytes(&trailing, &opts),
            Err(ClsError::BadCompressedData)
        );
    }

    #[test]
    fn maxout_guard_encode_and_decode() {
        // Encoding clamps the block to maxout so no record exceeds the limit.
        let opts = Options {
            block_size: 1 << 20,
            maxout: 64,
            ..Options::default()
        };
        let input: Vec<u8> = (0..200u16).map(|i| (i * 7) as u8).collect();
        let compressed = compress_bytes(&input, &opts).unwrap();
        let mut offset = PC21_HEADER_LEN;
        let mut records = 0usize;
        loop {
            let kind = compressed[offset];
            let raw_len =
                u32::from_le_bytes(compressed[offset + 4..offset + 8].try_into().unwrap()) as u64;
            let pay_len =
                u32::from_le_bytes(compressed[offset + 8..offset + 12].try_into().unwrap()) as u64;
            if kind == REC_END {
                break;
            }
            assert!(raw_len <= opts.maxout && pay_len <= opts.maxout);
            records += 1;
            offset += REC_HEADER_LEN + pay_len as usize;
        }
        assert!(records >= 4);
        assert_eq!(decompress_bytes(&compressed, &opts).unwrap(), input);

        // Decoding rejects a raw record larger than maxout.
        let payload = vec![0xAAu8; 101];
        let rec = record_header(
            REC_RAW,
            101,
            101,
            crc32(&payload),
            crc32(&payload),
        );
        let mut stream = stream_with_records(&rec);
        stream.extend_from_slice(&payload);
        stream.extend_from_slice(&record_header(REC_END, 0, 0, 0, 0));
        let small = Options {
            maxout: 100,
            ..Options::default()
        };
        assert_eq!(
            decompress_bytes(&stream, &small),
            Err(ClsError::BadCompressedData)
        );
        assert_eq!(decompress_bytes(&stream, &Options::default()).unwrap(), payload);

        // Decoding rejects a PC2 payload larger than maxout before decoding.
        let rec = record_header(REC_PC2, 1, 101, 0, 0);
        let mut stream = stream_with_records(&rec);
        stream.extend_from_slice(&vec![0u8; 101]);
        let calls = AtomicUsize::new(0);
        let decoder = |_: &[u8], _: &DecodeConfig| -> Result<Vec<u8>, precomp2::Error> {
            calls.fetch_add(1, Ordering::SeqCst);
            Ok(vec![0u8; 1])
        };
        let mut io = MockIo::new(stream);
        assert_eq!(
            decompress_stream_with(&mut io, &small, &decoder).unwrap_err(),
            ClsError::BadCompressedData
        );
        assert_eq!(calls.load(Ordering::SeqCst), 0);
    }

    #[test]
    fn no_more_data_required_propagates_exactly() {
        let opts = Options::default();
        // Compress: first write (PC21 header) returns -9.
        let mut io = MockIo::new(b"hello world".to_vec());
        io.fail_write_after = Some(0);
        assert_eq!(
            compress_stream(&mut io, &opts),
            Err(ClsError::NoMoreDataRequired)
        );

        // Decompress: decoder output write returns -9.
        let compressed = compress_bytes(b"hello world", &opts).unwrap();
        let mut io = MockIo::new(compressed);
        io.fail_write_after = Some(0);
        assert_eq!(
            decompress_stream(&mut io, &opts),
            Err(ClsError::NoMoreDataRequired)
        );
    }

    #[test]
    fn option_parser_valid_and_invalid() {
        let d = parse_options("").unwrap();
        assert_eq!(d, Options::default());
        assert!(d.pngwebp && d.pdfpred && d.verify);

        let full = parse_options(
            "B=64K:depth=8:RATIO=1:maxout=1g:pngwebp=0:maxwebp=0:pdfpred=false:pdfdct=0:pdfascii=1:pdfimg=TRUE:pdffilters=32:verify=0",
        )
        .unwrap();
        assert_eq!(full.block_size, 64 * 1024);
        assert_eq!(full.depth, 8);
        assert_eq!(full.ratio, 1.0);
        assert_eq!(full.maxout, 1024 * 1024 * 1024);
        assert!(!full.pngwebp);
        assert_eq!(full.maxwebp, 0);
        assert!(!full.pdfpred);
        assert!(!full.pdfdct);
        assert!(full.pdfascii);
        assert!(full.pdfimg);
        assert_eq!(full.pdffilters, 32);
        assert!(!full.verify);

        let more = parse_options(
            "b=256mb:ratio=256:maxout=1024k:pngwebp=true:maxwebp=268435456:pdffilters=1:depth=1",
        )
        .unwrap();
        assert_eq!(more.block_size, 256 * 1024 * 1024);
        assert_eq!(more.ratio, 256.0);
        assert_eq!(more.maxout, 1024 * 1024);
        assert_eq!(more.maxwebp, 268_435_456);
        assert!(more.pngwebp);

        let raw = parse_options("b=65536:maxout=1048576").unwrap();
        assert_eq!(raw.block_size, 65536);
        assert_eq!(raw.maxout, 1 << 20);

        let canonical = canonical_params(&full);
        assert!(canonical.len() < CLS_MAX_PARAMSTR_SIZE);
        assert_eq!(parse_options(&canonical).unwrap(), full);

        for bad in [
            "bogus=1",
            "depth=0",
            "depth=9",
            "b=1k",
            "b=257m",
            "b=64k:",
            ":depth=2",
            "b",
            "=1",
            "b=",
            "depth=abc",
            "ratio=0.5",
            "ratio=-1",
            "ratio=nan",
            "ratio=NaN",
            "ratio=inf",
            "ratio=-inf",
            "ratio=256.0001",
            "maxout=100",
            "maxout=2g",
            "pngwebp=2",
            "pdfpred=x",
            "pdfdct=x",
            "pdfascii=x",
            "pdfimg=x",
            "verify=2",
            "pdffilters=0",
            "pdffilters=33",
            "pdffilters=x",
            "maxwebp=268435457",
            "maxwebp=-1",
            "maxout=1m:junk",
            "depth=4:ratio=1:unknown=0",
        ] {
            assert_eq!(
                parse_options(bad),
                Err(ClsError::InvalidCompressor),
                "option {bad:?} must be rejected"
            );
        }
    }

    #[test]
    fn legacy_v1_pcf2_fixtures_decode_exactly() {
        let cfg = DecodeConfig::default();
        for idx in 0..3 {
            let (Some(pcf), Some(pdf)) = (
                try_fixture(&format!("pdf-v1-{idx}.pcf")),
                try_fixture(&format!("pdf-v1-{idx}.pdf")),
            ) else {
                continue;
            };
            let decoded = precomp2::decode_bytes(&pcf, &cfg)
                .unwrap_or_else(|e| panic!("decode pdf-v1-{idx}.pcf: {e}"));
            assert_eq!(decoded, pdf, "legacy fixture {idx}");
        }
    }

    #[test]
    fn png_webp_carrier_enabled_by_default() {
        let png = synthetic_alpha_zero_png();
        let opts = Options::default();
        let compressed = compress_bytes(&png, &opts).unwrap();
        let file = Pcf2File::decode(first_pc2_payload(&compressed)).unwrap();
        let idat = file
            .segments
            .iter()
            .find(|s| s.kind == SegmentKind::PngIdat as u8)
            .expect("PNG segment expected");
        assert!(idat.meta.len() > 2 && idat.meta[2] == 1, "WebP carrier expected");
        assert_eq!(decompress_bytes(&compressed, &opts).unwrap(), png);

        let opts_no_webp = parse_options("pngwebp=0").unwrap();
        let compressed2 = compress_bytes(&png, &opts_no_webp).unwrap();
        let file2 = Pcf2File::decode(first_pc2_payload(&compressed2)).unwrap();
        let idat2 = file2
            .segments
            .iter()
            .find(|s| s.kind == SegmentKind::PngIdat as u8)
            .expect("PNG segment expected");
        assert!(idat2.meta.len() > 2 && idat2.meta[2] == 0, "no WebP carrier expected");
        assert_eq!(decompress_bytes(&compressed2, &opts_no_webp).unwrap(), png);
    }

    #[test]
    fn concurrent_encode_decode_thread_safety() {
        let pdf = Arc::new(
            try_fixture("qpdf/image-streams-small.pdf").unwrap_or_else(b64_bzip2_mime),
        );
        let png = Arc::new(synthetic_alpha_zero_png());
        let b64 = Arc::new(b64_bzip2_mime());
        let barrier = Arc::new(Barrier::new(4));
        let opts = Arc::new(Options::default());
        let results: Arc<Mutex<Vec<u64>>> = Arc::new(Mutex::new(Vec::new()));

        std::thread::scope(|scope| {
            for _ in 0..4 {
                let pdf = Arc::clone(&pdf);
                let png = Arc::clone(&png);
                let b64 = Arc::clone(&b64);
                let barrier = Arc::clone(&barrier);
                let opts = Arc::clone(&opts);
                let results = Arc::clone(&results);
                scope.spawn(move || {
                    barrier.wait();
                    let mut total = 0u64;
                    for _ in 0..3 {
                        for (label, data) in
                            [("pdf", pdf.as_slice()), ("png", png.as_slice()), ("b64", b64.as_slice())]
                        {
                            let compressed = compress_bytes(data, &opts)
                                .unwrap_or_else(|e| panic!("compress {label}: {e}"));
                            let decoded = decompress_bytes(&compressed, &opts)
                                .unwrap_or_else(|e| panic!("decompress {label}: {e}"));
                            assert_eq!(decoded, data, "thread roundtrip {label}");
                            total += compressed.len() as u64;
                        }
                    }
                    results.lock().unwrap().push(total);
                });
            }
        });
        assert_eq!(results.lock().unwrap().len(), 4);
    }

    struct Harness {
        params: &'static str,
        input: Vec<u8>,
        pos: usize,
        output: Vec<u8>,
        trickle: usize,
        fail_write: bool,
    }

    unsafe extern "C" fn harness_cb(
        instance: *mut c_void,
        op: c_int,
        ptr: *mut c_void,
        n: c_int,
    ) -> c_int {
        let h = unsafe { &mut *(instance as *mut Harness) };
        match op {
            CLS_GET_PARAMSTR => {
                let n = n as usize;
                let dst = unsafe { std::slice::from_raw_parts_mut(ptr as *mut u8, n) };
                let bytes = h.params.as_bytes();
                let len = bytes.len().min(n.saturating_sub(1));
                dst[..len].copy_from_slice(&bytes[..len]);
                dst[len] = 0;
                0
            }
            CLS_FULL_READ => {
                let n = n as usize;
                let dst = unsafe { std::slice::from_raw_parts_mut(ptr as *mut u8, n) };
                let remaining = h.input.len().saturating_sub(h.pos);
                let cap = if h.trickle == 0 { usize::MAX } else { h.trickle };
                let take = n.min(remaining).min(cap);
                dst[..take].copy_from_slice(&h.input[h.pos..h.pos + take]);
                h.pos += take;
                take as c_int
            }
            CLS_FULL_WRITE => {
                if h.fail_write {
                    return CLS_ERROR_NO_MORE_DATA_REQUIRED;
                }
                let n = n as usize;
                let src = unsafe { std::slice::from_raw_parts(ptr as *const u8, n) };
                h.output.extend_from_slice(src);
                n as c_int
            }
            _ => 0,
        }
    }

    struct PanicPlugin;

    impl ClsPlugin for PanicPlugin {
        const ID: &'static str = "panic-test";
        const VERSION: &'static str = "0";

        fn compress(_host: &ClsHost, _params: &str) -> Result<(), ClsError> {
            panic!("intentional test panic");
        }

        fn decompress(_host: &ClsHost, _params: &str) -> Result<(), ClsError> {
            panic!("intentional test panic");
        }
    }

    #[test]
    fn dispatch_roundtrip_init_prepare_and_minus9() {
        // CLS_INIT succeeds.
        let mut h_init = Box::new(Harness {
            params: "",
            input: vec![],
            pos: 0,
            output: vec![],
            trickle: 0,
            fail_write: false,
        });
        let rc = dispatch::<Precomp2Plugin>(
            CLS_INIT,
            Some(harness_cb),
            &mut *h_init as *mut Harness as *mut c_void,
        );
        assert_eq!(rc, 0);

        // CLS_PREPARE_METHOD accepts valid params and rejects invalid ones.
        let mut h_prep = Box::new(Harness {
            params: "b=64k:depth=3:verify=1",
            input: vec![],
            pos: 0,
            output: vec![],
            trickle: 0,
            fail_write: false,
        });
        let rc = dispatch::<Precomp2Plugin>(
            CLS_PREPARE_METHOD,
            Some(harness_cb),
            &mut *h_prep as *mut Harness as *mut c_void,
        );
        assert_eq!(rc, 0);
        let mut h_bad = Box::new(Harness {
            params: "bogus=1",
            input: vec![],
            pos: 0,
            output: vec![],
            trickle: 0,
            fail_write: false,
        });
        let rc = dispatch::<Precomp2Plugin>(
            CLS_PREPARE_METHOD,
            Some(harness_cb),
            &mut *h_bad as *mut Harness as *mut c_void,
        );
        assert_eq!(rc, ClsError::InvalidCompressor.code());

        // Full compress/decompress through dispatch with 17-byte trickle reads.
        let data = try_fixture("qpdf/filter-abbreviation.pdf")
            .unwrap_or_else(synthetic_alpha_zero_png);
        let mut h_c = Box::new(Harness {
            params: "depth=3:ratio=8",
            input: data.clone(),
            pos: 0,
            output: vec![],
            trickle: 17,
            fail_write: false,
        });
        let rc = dispatch::<Precomp2Plugin>(
            CLS_COMPRESS,
            Some(harness_cb),
            &mut *h_c as *mut Harness as *mut c_void,
        );
        assert_eq!(rc, 0);
        let compressed = h_c.output.clone();
        assert!(compressed.len() > 32);

        let mut h_d = Box::new(Harness {
            params: "",
            input: compressed,
            pos: 0,
            output: vec![],
            trickle: 17,
            fail_write: false,
        });
        let rc = dispatch::<Precomp2Plugin>(
            CLS_DECOMPRESS,
            Some(harness_cb),
            &mut *h_d as *mut Harness as *mut c_void,
        );
        assert_eq!(rc, 0);
        assert_eq!(h_d.output, data);

        // -9 from CLS_FULL_WRITE propagates unchanged in both directions.
        let mut h_w = Box::new(Harness {
            params: "",
            input: h_d.input.clone(),
            pos: 0,
            output: vec![],
            trickle: 17,
            fail_write: true,
        });
        let rc = dispatch::<Precomp2Plugin>(
            CLS_DECOMPRESS,
            Some(harness_cb),
            &mut *h_w as *mut Harness as *mut c_void,
        );
        assert_eq!(rc, CLS_ERROR_NO_MORE_DATA_REQUIRED);

        let mut h_cw = Box::new(Harness {
            params: "",
            input: data,
            pos: 0,
            output: vec![],
            trickle: 17,
            fail_write: true,
        });
        let rc = dispatch::<Precomp2Plugin>(
            CLS_COMPRESS,
            Some(harness_cb),
            &mut *h_cw as *mut Harness as *mut c_void,
        );
        assert_eq!(rc, CLS_ERROR_NO_MORE_DATA_REQUIRED);

        // Invalid option at compress returns -7.
        let mut h_inv = Box::new(Harness {
            params: "depth=9",
            input: b"abc".to_vec(),
            pos: 0,
            output: vec![],
            trickle: 0,
            fail_write: false,
        });
        let rc = dispatch::<Precomp2Plugin>(
            CLS_COMPRESS,
            Some(harness_cb),
            &mut *h_inv as *mut Harness as *mut c_void,
        );
        assert_eq!(rc, ClsError::InvalidCompressor.code());
    }

    #[test]
    fn panic_is_contained_by_dispatch() {
        let mut h = Box::new(Harness {
            params: "",
            input: vec![],
            pos: 0,
            output: vec![],
            trickle: 0,
            fail_write: false,
        });
        let rc = dispatch::<PanicPlugin>(
            CLS_COMPRESS,
            Some(harness_cb),
            &mut *h as *mut Harness as *mut c_void,
        );
        assert_eq!(rc, CLS_ERROR_GENERAL);
    }

    fn b64_bzip2_mime() -> Vec<u8> {
        std::str::from_utf8(B64_BZIP2)
            .unwrap()
            .replace('\n', "\r\n")
            .into_bytes()
    }

    #[test]
    fn b64_bzip2_nested_payload_exercises_expected_segments() {
        let opts = Options::default();
        let input = b64_bzip2_mime();
        let compressed = compress_bytes(&input, &opts).unwrap();
        let file = Pcf2File::decode(first_pc2_payload(&compressed)).unwrap();
        let b64 = file
            .segments
            .iter()
            .find(|s| s.kind == SegmentKind::Base64 as u8)
            .expect("expected Base64 segment");
        assert_eq!(b64.meta.get(1), Some(&1), "expected nested payload");
        let nested = Pcf2File::decode(b64.data.as_slice()).unwrap();
        assert!(
            nested
                .segments
                .iter()
                .any(|s| s.kind == SegmentKind::Bzip2 as u8),
            "expected Bzip2 segment, got {:?}",
            nested.segments.iter().map(|s| s.kind).collect::<Vec<_>>()
        );
        assert_eq!(decompress_bytes(&compressed, &opts).unwrap(), input);
    }
}
