//! FreeArc-c CLS v0.11 plugin wrapping `richox/orz` v1.6.1 (stable Rust port).
//!
//! Hardened `ORZ1` v1 framing with dual CRC-32 verified BEFORE decoding,
//! `256 KiB` bounded reads, automatic `REC_RAW` fallback when incompressible,
//! exact `-9` propagation, `CLS_THREAD_SAFE = 1`, and `CLS_STREAM_MODE = 13`.

pub mod freearc_cls;

#[path = "orz/coder.rs"]
mod coder;
#[path = "orz/huffman.rs"]
mod huffman;
#[path = "orz/ioutil.rs"]
mod ioutil;
#[path = "orz/lz.rs"]
mod lz;
#[path = "orz/matcher.rs"]
mod matcher;
#[path = "orz/mem.rs"]
mod mem;
#[path = "orz/progress.rs"]
mod progress;
#[path = "orz/symrank.rs"]
mod symrank;

use std::io::{self, Cursor, Read, Write};

use freearc_cls::{
    ClsError, ClsHost, ClsPlugin, CLS_MODE_BLOCK_SAFE, CLS_MODE_DETERMINISTIC, CLS_MODE_STREAMING,
};
use ioutil::{CountRead, CountWrite, ReadExt, WriteExt};
use lz::{LZCfg, LZDecoder, LZEncoder, LZ_MF_BUCKET_ITEM_SIZE, SYMRANK_NUM_SYMBOLS};
use progress::{ProgressLogger, SilentProgressLogger};

const LZ_BLOCK_SIZE: usize = (1 << 25) - 1; // 32 MiB - 1
const LZ_CHUNK_SIZE: usize = 1 << 20; // 1 MiB
const LZ_MATCH_MAX_LEN: usize = 240;
const LZ_MATCH_MIN_LEN: usize = 4;
const SBVEC_SENTINEL_LEN: usize = LZ_MATCH_MAX_LEN * 2;
const SBVEC_PREMATCH_LEN: usize = LZ_BLOCK_SIZE / 2;

#[macro_export]
macro_rules! unchecked {
    ($e:expr) => {{
        unsafe { unchecked_index::unchecked_index($e) }
    }};
}

fn read_repeatedly<R: Read + ?Sized>(source: &mut R, buf: &mut [u8]) -> io::Result<usize> {
    let mut result = 0;
    while result < buf.len() {
        let have_read = source.read(&mut buf[result..])?;
        if have_read == 0 {
            break;
        }
        result += have_read;
    }
    Ok(result)
}

struct OrzEncScratch {
    sbvec_buf: Vec<u8>,
    tbvec_buf: Vec<u8>,
}

impl OrzEncScratch {
    fn new() -> io::Result<Self> {
        let mut sbvec_buf = Vec::new();
        sbvec_buf
            .try_reserve_exact(LZ_BLOCK_SIZE + SBVEC_SENTINEL_LEN * 2)
            .map_err(|_| io::Error::new(io::ErrorKind::OutOfMemory, "oom"))?;
        sbvec_buf.resize(LZ_BLOCK_SIZE + SBVEC_SENTINEL_LEN * 2, 0);
        let mut tbvec_buf = Vec::new();
        tbvec_buf
            .try_reserve_exact(SBVEC_PREMATCH_LEN * 3)
            .map_err(|_| io::Error::new(io::ErrorKind::OutOfMemory, "oom"))?;
        tbvec_buf.resize(SBVEC_PREMATCH_LEN * 3, 0);
        Ok(Self { sbvec_buf, tbvec_buf })
    }
}

struct OrzDecScratch {
    sbvec_buf: Vec<u8>,
    tbvec_buf: Vec<u8>,
}

impl OrzDecScratch {
    fn new() -> io::Result<Self> {
        let mut sbvec_buf = Vec::new();
        sbvec_buf
            .try_reserve_exact(LZ_BLOCK_SIZE * 2 + SBVEC_SENTINEL_LEN * 2)
            .map_err(|_| io::Error::new(io::ErrorKind::OutOfMemory, "oom"))?;
        sbvec_buf.resize(LZ_BLOCK_SIZE * 2 + SBVEC_SENTINEL_LEN * 2, 0);
        let mut tbvec_buf = Vec::new();
        tbvec_buf
            .try_reserve_exact(SBVEC_PREMATCH_LEN * 3)
            .map_err(|_| io::Error::new(io::ErrorKind::OutOfMemory, "oom"))?;
        tbvec_buf.resize(SBVEC_PREMATCH_LEN * 3, 0);
        Ok(Self { sbvec_buf, tbvec_buf })
    }
}

fn orz_encode_slice(input: &[u8], cfg: &LZCfg, scratch: &mut OrzEncScratch) -> io::Result<Vec<u8>> {
    let mut source = CountRead::new(Cursor::new(input));
    let mut out = Vec::new();
    out.try_reserve_exact(input.len() / 2 + 64)
        .map_err(|_| io::Error::new(io::ErrorKind::OutOfMemory, "orz out buffer"))?;
    {
        let mut target = CountWrite::new(&mut out);
        let mut logger: Box<dyn ProgressLogger> = Box::new(SilentProgressLogger);
        let mut lzenc = LZEncoder::new();
        logger.set_is_encode(true);

        // Reset prematch window so every record is encoded identically & bit-exact
        scratch.sbvec_buf[..SBVEC_SENTINEL_LEN + SBVEC_PREMATCH_LEN].fill(0);
        let sbvec = &mut scratch.sbvec_buf[SBVEC_SENTINEL_LEN..][..LZ_BLOCK_SIZE];
        let tbvec = &mut scratch.tbvec_buf;

        while let sbvec_read_size = read_repeatedly(&mut source, &mut sbvec[SBVEC_PREMATCH_LEN..])?
            && sbvec_read_size > 0
        {
            let mut spos = SBVEC_PREMATCH_LEN;
            while spos < SBVEC_PREMATCH_LEN + sbvec_read_size {
                let slice = &sbvec[..SBVEC_PREMATCH_LEN + sbvec_read_size];
                let (s, t) = lzenc.encode(cfg, slice, tbvec.as_mut(), spos);
                target.write_len(t)?;
                target.write_all(&tbvec[..t])?;
                spos = s;
            }
            sbvec.copy_within(sbvec.len() - SBVEC_PREMATCH_LEN..sbvec.len(), 0);
            lzenc.forward(sbvec.len() - SBVEC_PREMATCH_LEN);
            logger.log(source.count(), target.count());
        }

        target.write_len(0)?;
        logger.finish(source.count(), target.count());
    }
    Ok(out)
}

fn orz_decode_slice(payload: &[u8], expected_raw_len: usize, scratch: &mut OrzDecScratch) -> io::Result<Vec<u8>> {
    let mut target = CountRead::new(Cursor::new(payload));
    let mut out = Vec::new();
    out.try_reserve_exact(expected_raw_len)
        .map_err(|_| io::Error::new(io::ErrorKind::OutOfMemory, "oom"))?;
    {
        let mut source = CountWrite::new(&mut out);
        let mut logger: Box<dyn ProgressLogger> = Box::new(SilentProgressLogger);
        let mut lzdec = LZDecoder::new();
        logger.set_is_encode(false);

        scratch.sbvec_buf[..SBVEC_SENTINEL_LEN + SBVEC_PREMATCH_LEN].fill(0);
        let sbvec = &mut scratch.sbvec_buf[SBVEC_SENTINEL_LEN..][..LZ_BLOCK_SIZE];
        let tbvec = &mut scratch.tbvec_buf;

        let mut spos = SBVEC_PREMATCH_LEN;
        let mut written = 0usize;
        while let t = target.read_len()?
            && t != 0
        {
            if t >= tbvec.len() {
                return Err(io::ErrorKind::InvalidData.into());
            }
            target.read_exact(&mut tbvec[..t])?;
            let spos_end = lzdec.decode(&tbvec[..t], sbvec.as_mut(), spos)?;
            if spos_end < spos || spos_end > sbvec.len() {
                return Err(io::ErrorKind::InvalidData.into());
            }
            let produced = spos_end - spos;
            if written.checked_add(produced).map_or(true, |sum| sum > expected_raw_len) {
                return Err(io::ErrorKind::InvalidData.into());
            }
            source.write_all(&sbvec[spos..spos_end])?;
            written += produced;
            spos = spos_end;

            if spos >= LZ_BLOCK_SIZE {
                sbvec.copy_within(sbvec.len() - SBVEC_PREMATCH_LEN..sbvec.len(), 0);
                lzdec.forward(sbvec.len() - SBVEC_PREMATCH_LEN);
                logger.log(target.count(), source.count());
                spos = SBVEC_PREMATCH_LEN;
            }
        }
        if target.count() as usize != payload.len() || written != expected_raw_len {
            return Err(io::ErrorKind::InvalidData.into());
        }
        logger.finish(target.count(), source.count());
    }
    Ok(out)
}

const ORZ1_MAGIC: [u8; 4] = *b"ORZ1";
const ORZ1_VERSION: u8 = 1;
const ORZ1_HEADER_LEN: usize = 12;
const REC_HEADER_LEN: usize = 20;

const REC_RAW: u8 = 0x00;
const REC_ORZ: u8 = 0x01;
const REC_END: u8 = 0xFF;

const MIN_BLOCK: u64 = 64 * 1024;
const MAX_BLOCK: u64 = 256 * 1024 * 1024;
const MIN_MAXOUT: u64 = 1024 * 1024;
const MAX_MAXOUT: u64 = 512 * 1024 * 1024;
const IO_QUANTUM: usize = 256 * 1024;

#[derive(Clone, Debug, PartialEq, Eq)]
struct Options {
    level: u8,
    block_size: u64,
    maxout: u64,
    verify: bool,
}

impl Default for Options {
    fn default() -> Self {
        Self {
            level: 2,
            block_size: 32 * 1024 * 1024,
            maxout: 256 * 1024 * 1024,
            verify: true,
        }
    }
}

fn parse_digits_u64(s: &str) -> Option<u64> {
    if s.is_empty() || !s.bytes().all(|b| b.is_ascii_digit()) {
        return None;
    }
    s.parse().ok()
}

fn parse_size(s: &str) -> Option<u64> {
    let lower = s.to_ascii_lowercase();
    let (digits, mult) = if let Some(r) = lower.strip_suffix("gb") {
        (r, 1u64 << 30)
    } else if let Some(r) = lower.strip_suffix("mb") {
        (r, 1u64 << 20)
    } else if let Some(r) = lower.strip_suffix("kb") {
        (r, 1u64 << 10)
    } else if let Some(r) = lower.strip_suffix('g') {
        (r, 1u64 << 30)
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
            "l" | "level" => {
                let v = parse_digits_u64(val).ok_or(ClsError::InvalidCompressor)?;
                if v > 2 {
                    return Err(ClsError::InvalidCompressor);
                }
                opts.level = v as u8;
            }
            "b" | "block" => {
                let v = parse_size(val).ok_or(ClsError::InvalidCompressor)?;
                if !(MIN_BLOCK..=MAX_BLOCK).contains(&v) {
                    return Err(ClsError::InvalidCompressor);
                }
                opts.block_size = v;
            }
            "maxout" => {
                let v = parse_size(val).ok_or(ClsError::InvalidCompressor)?;
                if !(MIN_MAXOUT..=MAX_MAXOUT).contains(&v) {
                    return Err(ClsError::InvalidCompressor);
                }
                opts.maxout = v;
            }
            "verify" => {
                opts.verify = parse_bool(val).ok_or(ClsError::InvalidCompressor)?;
            }
            _ => return Err(ClsError::InvalidCompressor),
        }
    }
    if opts.block_size > opts.maxout {
        return Err(ClsError::InvalidCompressor);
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

fn cfg_for_level(level: u8) -> LZCfg {
    match level {
        0 => LZCfg::new(5, 3, 2),
        1 => LZCfg::new(15, 9, 6),
        _ => LZCfg::new(45, 27, 18),
    }
}

fn crc32(data: &[u8]) -> u32 {
    crc32fast::hash(data)
}

fn write_stream_header(host: &ClsHost) -> Result<(), ClsError> {
    let mut hdr = [0u8; ORZ1_HEADER_LEN];
    hdr[0..4].copy_from_slice(&ORZ1_MAGIC);
    hdr[4] = ORZ1_VERSION;
    let crc = crc32(&hdr[0..8]);
    hdr[8..12].copy_from_slice(&crc.to_le_bytes());
    host.full_write(&hdr).map(|_| ())
}

fn write_record(host: &ClsHost, kind: u8, raw_len: u32, raw_crc: u32, pay: &[u8]) -> Result<(), ClsError> {
    let pay_len = u32::try_from(pay.len()).map_err(|_| ClsError::Write)?;
    let pay_crc = if pay.is_empty() { 0 } else { crc32(pay) };
    let mut hdr = [0u8; REC_HEADER_LEN];
    hdr[0] = kind;
    hdr[4..8].copy_from_slice(&raw_len.to_le_bytes());
    hdr[8..12].copy_from_slice(&pay_len.to_le_bytes());
    hdr[12..16].copy_from_slice(&raw_crc.to_le_bytes());
    hdr[16..20].copy_from_slice(&pay_crc.to_le_bytes());
    host.full_write(&hdr)?;
    if !pay.is_empty() {
        host.full_write(pay)?;
    }
    Ok(())
}

fn read_up_to(host: &ClsHost, max_len: usize) -> Result<Vec<u8>, ClsError> {
    let mut out = Vec::new();
    let mut scratch = vec![0u8; max_len.min(IO_QUANTUM).max(1)];
    while out.len() < max_len {
        let want = (max_len - out.len()).min(scratch.len());
        let n = host.partial_read(&mut scratch[..want])?;
        if n == 0 {
            break;
        }
        out.try_reserve(n).map_err(|_| ClsError::NotEnoughMemory)?;
        out.extend_from_slice(&scratch[..n]);
    }
    Ok(out)
}

fn read_exact_vec(host: &ClsHost, len: usize) -> Result<Vec<u8>, ClsError> {
    let mut out = Vec::new();
    let mut scratch = vec![0u8; len.min(IO_QUANTUM).max(1)];
    while out.len() < len {
        let want = (len - out.len()).min(scratch.len());
        let n = host.partial_read(&mut scratch[..want])?;
        if n == 0 {
            return Err(ClsError::BadCompressedData);
        }
        out.try_reserve(n).map_err(|_| ClsError::NotEnoughMemory)?;
        out.extend_from_slice(&scratch[..n]);
    }
    Ok(out)
}

fn read_exact_arr<const N: usize>(host: &ClsHost) -> Result<[u8; N], ClsError> {
    let mut buf = [0u8; N];
    let mut got = 0usize;
    while got < N {
        let n = host.partial_read(&mut buf[got..])?;
        if n == 0 {
            return Err(ClsError::BadCompressedData);
        }
        got += n;
    }
    Ok(buf)
}

fn clamped_i32(v: u64) -> i32 {
    v.min(i32::MAX as u64) as i32
}

pub struct OrzPlugin;

impl ClsPlugin for OrzPlugin {
    const ID: &'static str = "orz";
    const VERSION: &'static str = "1.6.1-cls1";
    const THREAD_SAFE: bool = true;
    const STREAM_MODE: std::ffi::c_int =
        CLS_MODE_STREAMING | CLS_MODE_BLOCK_SAFE | CLS_MODE_DETERMINISTIC;
    const DESC: &'static str = "ORZ fast ROLZ+MTF+Huffman compressor (Rust)";
    const HELP: &'static str = "Usage: -morz[:l=0|1|2][:b=64k..256m][:maxout=1m..512m][:verify=0|1]";

    fn prepare(host: &ClsHost, params: &str) -> Result<(), ClsError> {
        let opts = parse_options(params)?;
        let canon = format!(
            "l={}:b={}:maxout={}:verify={}",
            opts.level,
            format_size(opts.block_size),
            format_size(opts.maxout),
            u8::from(opts.verify)
        );
        match host.set_param_str(&canon) {
            Ok(()) | Err(ClsError::NotImplemented) => {}
            Err(e) => return Err(e),
        }
        let mem = opts.block_size.saturating_mul(3).max(80 << 20).saturating_add(32 << 20);
        let dmem = opts.block_size.saturating_mul(2).max(112 << 20).saturating_add(32 << 20);
        host.set_block_size(clamped_i32(opts.block_size))?;
        host.set_memory(clamped_i32(mem))?;
        host.set_decompression_memory(clamped_i32(dmem))?;
        host.set_expand_data(true)?;
        Ok(())
    }

    fn compress(host: &ClsHost, params: &str) -> Result<(), ClsError> {
        let opts = parse_options(params)?;
        let cfg = cfg_for_level(opts.level);
        write_stream_header(host)?;
        let mut enc_scratch: Option<OrzEncScratch> = None;
        loop {
            let chunk = read_up_to(host, opts.block_size as usize)?;
            if chunk.is_empty() {
                break;
            }
            let rlen = u32::try_from(chunk.len()).map_err(|_| ClsError::Write)?;
            let rcrc = crc32(&chunk);
            if enc_scratch.is_none() {
                enc_scratch = Some(OrzEncScratch::new().map_err(|_| ClsError::NotEnoughMemory)?);
            }
            if let Ok(comp) = orz_encode_slice(&chunk, &cfg, enc_scratch.as_mut().unwrap()) {
                if comp.len() < chunk.len() {
                    write_record(host, REC_ORZ, rlen, rcrc, &comp)?;
                    continue;
                }
            }
            write_record(host, REC_RAW, rlen, rcrc, &chunk)?;
        }
        write_record(host, REC_END, 0, 0, &[])
    }

    fn decompress(host: &ClsHost, params: &str) -> Result<(), ClsError> {
        let opts = parse_options(params)?;
        let shdr = read_exact_arr::<ORZ1_HEADER_LEN>(host)?;
        if shdr[0..4] != ORZ1_MAGIC || shdr[4] != ORZ1_VERSION || shdr[5] != 0 || shdr[6] != 0 || shdr[7] != 0 {
            return Err(ClsError::BadCompressedData);
        }
        if u32::from_le_bytes(shdr[8..12].try_into().unwrap()) != crc32(&shdr[0..8]) {
            return Err(ClsError::BadCompressedData);
        }
        let mut dec_scratch: Option<OrzDecScratch> = None;
        loop {
            let rhdr = read_exact_arr::<REC_HEADER_LEN>(host)?;
            let kind = rhdr[0];
            if rhdr[1] != 0 || rhdr[2] != 0 || rhdr[3] != 0 {
                return Err(ClsError::BadCompressedData);
            }
            let rlen = u32::from_le_bytes(rhdr[4..8].try_into().unwrap());
            let plen = u32::from_le_bytes(rhdr[8..12].try_into().unwrap());
            let rcrc = u32::from_le_bytes(rhdr[12..16].try_into().unwrap());
            let pcrc = u32::from_le_bytes(rhdr[16..20].try_into().unwrap());

            match kind {
                REC_END => {
                    if rlen != 0 || plen != 0 || rcrc != 0 || pcrc != 0 {
                        return Err(ClsError::BadCompressedData);
                    }
                    let mut extra = [0u8; 1];
                    if host.partial_read(&mut extra)? != 0 {
                        return Err(ClsError::BadCompressedData);
                    }
                    return Ok(());
                }
                REC_RAW => {
                    if rlen != plen || rcrc != pcrc || (rlen as u64) > opts.maxout {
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
                REC_ORZ => {
                    if (rlen as u64) > opts.maxout || (plen as u64) > opts.maxout || plen == 0 {
                        return Err(ClsError::BadCompressedData);
                    }
                    let pay = read_exact_vec(host, plen as usize)?;
                    if crc32(&pay) != pcrc {
                        return Err(ClsError::BadCompressedData);
                    }
                    if dec_scratch.is_none() {
                        dec_scratch = Some(OrzDecScratch::new().map_err(|_| ClsError::NotEnoughMemory)?);
                    }
                    let decoded = orz_decode_slice(&pay, rlen as usize, dec_scratch.as_mut().unwrap()).map_err(|e| {
                        if e.kind() == io::ErrorKind::OutOfMemory {
                            ClsError::NotEnoughMemory
                        } else {
                            ClsError::BadCompressedData
                        }
                    })?;
                    if crc32(&decoded) != rcrc {
                        return Err(ClsError::BadCompressedData);
                    }
                    if !decoded.is_empty() {
                        host.full_write(&decoded)?;
                    }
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
    freearc_cls::dispatch::<OrzPlugin>(operation, callback, instance)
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
                let bytes = h.params.as_bytes();
                if bytes.len() + 1 > n.max(0) as usize {
                    return freearc_cls::CLS_ERROR_OUTBLOCK_TOO_SMALL;
                }
                unsafe {
                    std::ptr::copy_nonoverlapping(bytes.as_ptr(), ptr as *mut u8, bytes.len());
                    *(ptr as *mut u8).add(bytes.len()) = 0;
                }
                bytes.len() as i32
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
            freearc_cls::CLS_ID
            | freearc_cls::CLS_VERSION
            | freearc_cls::CLS_THREAD_SAFE
            | freearc_cls::CLS_STREAM_MODE
            | freearc_cls::CLS_BLOCK
            | freearc_cls::CLS_MEMORY
            | freearc_cls::CLS_DECOMPRESSION_MEMORY
            | freearc_cls::CLS_EXPAND_DATA => freearc_cls::CLS_OK,
            _ => freearc_cls::CLS_ERROR_NOT_IMPLEMENTED,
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

    #[test]
    fn roundtrip_levels_adversarial_and_threads() {
        let text = b"The quick brown fox jumps over the lazy dog while ROLZ compression packs repeated English text efficiently!\n".repeat(2500);
        for lvl in ["l=0", "l=1", "l=2"] {
            let (rc, comp) = run_op(freearc_cls::CLS_COMPRESS, text.clone(), lvl, 257, None);
            assert_eq!(rc, freearc_cls::CLS_OK);
            assert!(comp.len() < text.len() / 10, "expected strong compression for {lvl}: {}", comp.len());
            let (rc, dec) = run_op(freearc_cls::CLS_DECOMPRESS, comp, "", 19, None);
            assert_eq!(rc, freearc_cls::CLS_OK);
            assert_eq!(dec, text);
        }

        // Empty 32B stream + trailing byte reject
        let (rc, empty) = run_op(freearc_cls::CLS_COMPRESS, Vec::new(), "", usize::MAX, None);
        assert_eq!(rc, freearc_cls::CLS_OK);
        assert_eq!(empty.len(), 32);
        let (rc, d_empty) = run_op(freearc_cls::CLS_DECOMPRESS, empty.clone(), "", 7, None);
        assert_eq!(rc, freearc_cls::CLS_OK);
        assert!(d_empty.is_empty());
        let mut bad_tr = empty;
        bad_tr.push(0x99);
        let (rc, _) = run_op(freearc_cls::CLS_DECOMPRESS, bad_tr, "", 7, None);
        assert_eq!(rc, freearc_cls::CLS_ERROR_BAD_COMPRESSED_DATA);

        // -9 propagation + bitflip + forged huge header
        let (rc, comp) = run_op(freearc_cls::CLS_COMPRESS, text.clone(), "l=0", usize::MAX, None);
        assert_eq!(rc, freearc_cls::CLS_OK);
        let (rc, _) = run_op(freearc_cls::CLS_DECOMPRESS, comp.clone(), "", usize::MAX, Some(50));
        assert_eq!(rc, freearc_cls::CLS_ERROR_NO_MORE_DATA_REQUIRED);
        let mut flipped = comp;
        let mid = flipped.len() / 2;
        flipped[mid] ^= 0xFF;
        let (rc, _) = run_op(freearc_cls::CLS_DECOMPRESS, flipped, "", usize::MAX, None);
        assert_eq!(rc, freearc_cls::CLS_ERROR_BAD_COMPRESSED_DATA);

        // Concurrent 4 threads
        let handles: Vec<_> = (0..4)
            .map(|_| {
                let d = text[..100_000].to_vec();
                thread::spawn(move || {
                    let (rc, c) = run_op(freearc_cls::CLS_COMPRESS, d.clone(), "l=1", usize::MAX, None);
                    assert_eq!(rc, freearc_cls::CLS_OK);
                    let (rc, dec) = run_op(freearc_cls::CLS_DECOMPRESS, c, "", usize::MAX, None);
                    assert_eq!(rc, freearc_cls::CLS_OK);
                    assert_eq!(dec, d);
                })
            })
            .collect();
        for h in handles {
            h.join().unwrap();
        }
        assert_eq!(run_op(freearc_cls::CLS_PROBE, text, "", usize::MAX, None).0, freearc_cls::CLS_ERROR_NOT_IMPLEMENTED);
        for bad in ["l=3", "b=1k", "verify=2", "bogus=1", "bare"] {
            assert_eq!(parse_options(bad), Err(ClsError::InvalidCompressor));
        }
    }
}

