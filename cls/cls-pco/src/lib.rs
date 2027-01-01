//! FreeArc-c CLS v0.11 plugin wrapping `pcodec` (`pco` 1.1.0, Apache-2.0).
//!
//! Compresses numerical sequences losslessly with bit-exact round-trip:
//! - Automatic NumPy `.npy` (v1.0 / v2.0 / v3.0) detection & verbatim header preservation.
//! - Explicit raw typed arrays (`type=f16|f32|f64|i8..i64|u8..u64`, `be=0|1`, `hdr=N`, `cols=N`).
//! - Hardened `PCO1` v1 framing with dual CRC-32 verified before decoding, bounded
//!   `256 KiB` payload reads, and exact `CLS_ERROR_NO_MORE_DATA_REQUIRED` (`-9`) propagation.

pub mod freearc_cls;
mod npy;

use freearc_cls::{
    ClsError, ClsHost, ClsPlugin, CLS_MODE_DETERMINISTIC, CLS_MODE_STREAMING, CLS_MODE_WHOLE_FILE,
};
use half::f16;
use npy::{parse_npy_header, probe_npy_prefix, ElemType};
use pco::data_types::Number;
use pco::standalone::{simple_compress, simple_decompress_into};
use pco::{ChunkConfig, DeltaSpec, ModeSpec, PagingSpec, DEFAULT_MAX_PAGE_N};

const PCO1_MAGIC: [u8; 4] = *b"PCO1";
const PCO1_VERSION: u8 = 1;
const PCO1_HEADER_LEN: usize = 12;
const REC_HEADER_LEN: usize = 20;
const PCO_SUBHDR_LEN: usize = 22;

const REC_RAW: u8 = 0x00;
const REC_PCO: u8 = 0x01;
const REC_END: u8 = 0xFF;

const PCO_FLAG_IS_NPY: u8 = 0x01;
const PCO_FLAG_BIG_ENDIAN: u8 = 0x02;
const PCO_FLAG_DEINTERLEAVED: u8 = 0x04;

const MIN_BLOCK: u64 = 64 * 1024;
const MAX_BLOCK: u64 = 256 * 1024 * 1024;
const IO_QUANTUM: usize = 256 * 1024;
const MIN_MAXOUT: u64 = 1024 * 1024;
const MAX_MAXOUT: u64 = 512 * 1024 * 1024;
const MAX_HDR_SKIP: u64 = 16 * 1024 * 1024;
const MAX_COLS: u32 = 65_536;

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
enum DeltaOpt {
    Auto,
    None,
    Lookback,
    Consecutive(usize),
}

impl DeltaOpt {
    fn to_spec(self) -> DeltaSpec {
        match self {
            Self::Auto => DeltaSpec::Auto,
            Self::None => DeltaSpec::NoOp,
            Self::Lookback => DeltaSpec::TryLookback,
            Self::Consecutive(n) => DeltaSpec::TryConsecutive(n),
        }
    }

    fn as_str(self) -> &'static str {
        match self {
            Self::Auto => "auto",
            Self::None => "none",
            Self::Lookback => "lookback",
            Self::Consecutive(1) => "c1",
            Self::Consecutive(2) => "c2",
            Self::Consecutive(3) => "c3",
            Self::Consecutive(4) => "c4",
            Self::Consecutive(5) => "c5",
            Self::Consecutive(6) => "c6",
            Self::Consecutive(7) => "c7",
            Self::Consecutive(_) => "auto",
        }
    }
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
enum ModeOpt {
    Auto,
    Classic,
    Dict,
}

impl ModeOpt {
    fn to_spec(self) -> ModeSpec {
        match self {
            Self::Auto => ModeSpec::Auto,
            Self::Classic => ModeSpec::Classic,
            Self::Dict => ModeSpec::TryDict,
        }
    }

    fn as_str(self) -> &'static str {
        match self {
            Self::Auto => "auto",
            Self::Classic => "classic",
            Self::Dict => "dict",
        }
    }
}

#[derive(Clone, Debug, PartialEq, Eq)]
struct Options {
    level: usize,
    block_size: u64,
    maxout: u64,
    npy: bool,
    elem_type: Option<ElemType>,
    big_endian: bool,
    hdr_skip: usize,
    cols: u32,
    delta: DeltaOpt,
    mode: ModeOpt,
    verify: bool,
}

impl Default for Options {
    fn default() -> Self {
        Self {
            level: 8,
            block_size: 16 * 1024 * 1024,
            maxout: 256 * 1024 * 1024,
            npy: true,
            elem_type: None,
            big_endian: false,
            hdr_skip: 0,
            cols: 1,
            delta: DeltaOpt::Auto,
            mode: ModeOpt::Auto,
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
                if v > 12 {
                    return Err(ClsError::InvalidCompressor);
                }
                opts.level = v as usize;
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
            "npy" => {
                opts.npy = parse_bool(val).ok_or(ClsError::InvalidCompressor)?;
            }
            "type" => {
                if val.eq_ignore_ascii_case("none") || val.eq_ignore_ascii_case("auto") {
                    opts.elem_type = None;
                } else {
                    opts.elem_type = Some(ElemType::from_name(val).ok_or(ClsError::InvalidCompressor)?);
                }
            }
            "be" => {
                opts.big_endian = parse_bool(val).ok_or(ClsError::InvalidCompressor)?;
            }
            "endian" => match val.to_ascii_lowercase().as_str() {
                "le" => opts.big_endian = false,
                "be" => opts.big_endian = true,
                _ => return Err(ClsError::InvalidCompressor),
            },
            "hdr" => {
                let v = parse_size(val).ok_or(ClsError::InvalidCompressor)?;
                if v > MAX_HDR_SKIP {
                    return Err(ClsError::InvalidCompressor);
                }
                opts.hdr_skip = v as usize;
            }
            "cols" | "stride" => {
                let v = parse_digits_u64(val).ok_or(ClsError::InvalidCompressor)?;
                if v == 0 || v > MAX_COLS as u64 {
                    return Err(ClsError::InvalidCompressor);
                }
                opts.cols = v as u32;
            }
            "delta" => {
                opts.delta = match val.to_ascii_lowercase().as_str() {
                    "auto" => DeltaOpt::Auto,
                    "none" | "0" => DeltaOpt::None,
                    "lookback" | "lb" => DeltaOpt::Lookback,
                    "c1" | "1" => DeltaOpt::Consecutive(1),
                    "c2" | "2" => DeltaOpt::Consecutive(2),
                    "c3" | "3" => DeltaOpt::Consecutive(3),
                    "c4" | "4" => DeltaOpt::Consecutive(4),
                    "c5" | "5" => DeltaOpt::Consecutive(5),
                    "c6" | "6" => DeltaOpt::Consecutive(6),
                    "c7" | "7" => DeltaOpt::Consecutive(7),
                    _ => return Err(ClsError::InvalidCompressor),
                };
            }
            "mode" => {
                opts.mode = match val.to_ascii_lowercase().as_str() {
                    "auto" => ModeOpt::Auto,
                    "classic" => ModeOpt::Classic,
                    "dict" => ModeOpt::Dict,
                    _ => return Err(ClsError::InvalidCompressor),
                };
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
    if let Some(ty) = opts.elem_type {
        if ty.byte_size() == 1 && opts.big_endian {
            return Err(ClsError::InvalidCompressor);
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

fn canonical_params(o: &Options) -> String {
    let ty = o.elem_type.map_or("none", ElemType::as_str);
    format!(
        "l={}:b={}:maxout={}:npy={}:type={}:be={}:hdr={}:cols={}:delta={}:mode={}:verify={}",
        o.level,
        format_size(o.block_size),
        format_size(o.maxout),
        u8::from(o.npy),
        ty,
        u8::from(o.big_endian),
        o.hdr_skip,
        o.cols,
        o.delta.as_str(),
        o.mode.as_str(),
        u8::from(o.verify),
    )
}

fn crc32(data: &[u8]) -> u32 {
    crc32fast::hash(data)
}

fn make_chunk_config(opts: &Options, enable_8_bit: bool) -> ChunkConfig {
    ChunkConfig::default()
        .with_compression_level(opts.level)
        .with_mode_spec(opts.mode.to_spec())
        .with_delta_spec(opts.delta.to_spec())
        .with_paging_spec(PagingSpec::EqualPagesUpTo(DEFAULT_MAX_PAGE_N))
        .with_enable_8_bit(enable_8_bit)
}

// Generic raw-bit encode/decode helpers preserving IEEE-754 signed zero and NaN payloads verbatim.
trait RawBits: Number {
    const SIZE: usize;
    fn read_raw(bytes: &[u8], be: bool) -> Self;
    fn write_raw(self, out: &mut [u8], be: bool);
}

macro_rules! impl_raw_bits_int {
    ($t:ty, $n:expr) => {
        impl RawBits for $t {
            const SIZE: usize = $n;
            #[inline]
            fn read_raw(bytes: &[u8], be: bool) -> Self {
                let arr: [u8; $n] = bytes[..$n].try_into().unwrap();
                if be {
                    Self::from_be_bytes(arr)
                } else {
                    Self::from_le_bytes(arr)
                }
            }
            #[inline]
            fn write_raw(self, out: &mut [u8], be: bool) {
                let b = if be { self.to_be_bytes() } else { self.to_le_bytes() };
                out[..$n].copy_from_slice(&b);
            }
        }
    };
}

impl_raw_bits_int!(u8, 1);
impl_raw_bits_int!(u16, 2);
impl_raw_bits_int!(u32, 4);
impl_raw_bits_int!(u64, 8);
impl_raw_bits_int!(i8, 1);
impl_raw_bits_int!(i16, 2);
impl_raw_bits_int!(i32, 4);
impl_raw_bits_int!(i64, 8);

impl RawBits for f16 {
    const SIZE: usize = 2;
    #[inline]
    fn read_raw(bytes: &[u8], be: bool) -> Self {
        let arr: [u8; 2] = bytes[..2].try_into().unwrap();
        Self::from_bits(if be { u16::from_be_bytes(arr) } else { u16::from_le_bytes(arr) })
    }
    #[inline]
    fn write_raw(self, out: &mut [u8], be: bool) {
        let bits = self.to_bits();
        let b = if be { bits.to_be_bytes() } else { bits.to_le_bytes() };
        out[..2].copy_from_slice(&b);
    }
}

impl RawBits for f32 {
    const SIZE: usize = 4;
    #[inline]
    fn read_raw(bytes: &[u8], be: bool) -> Self {
        let arr: [u8; 4] = bytes[..4].try_into().unwrap();
        Self::from_bits(if be { u32::from_be_bytes(arr) } else { u32::from_le_bytes(arr) })
    }
    #[inline]
    fn write_raw(self, out: &mut [u8], be: bool) {
        let bits = self.to_bits();
        let b = if be { bits.to_be_bytes() } else { bits.to_le_bytes() };
        out[..4].copy_from_slice(&b);
    }
}

impl RawBits for f64 {
    const SIZE: usize = 8;
    #[inline]
    fn read_raw(bytes: &[u8], be: bool) -> Self {
        let arr: [u8; 8] = bytes[..8].try_into().unwrap();
        Self::from_bits(if be { u64::from_be_bytes(arr) } else { u64::from_le_bytes(arr) })
    }
    #[inline]
    fn write_raw(self, out: &mut [u8], be: bool) {
        let bits = self.to_bits();
        let b = if be { bits.to_be_bytes() } else { bits.to_le_bytes() };
        out[..8].copy_from_slice(&b);
    }
}

fn encode_typed<T: RawBits>(
    data: &[u8],
    be: bool,
    cols: usize,
    cfg: &ChunkConfig,
    out: &mut Vec<u8>,
) -> Option<()> {
    let sz = T::SIZE;
    if data.is_empty() || data.len() % (sz * cols) != 0 {
        return None;
    }
    let total_elems = data.len() / sz;
    if cols == 1 {
        let mut vals = Vec::with_capacity(total_elems);
        for chunk in data.chunks_exact(sz) {
            vals.push(T::read_raw(chunk, be));
        }
        let compressed = simple_compress(&vals, cfg).ok()?;
        out.extend_from_slice(&compressed);
    } else {
        let rows = total_elems / cols;
        let stride = sz * cols;
        let mut col_vals = Vec::with_capacity(rows);
        for c in 0..cols {
            col_vals.clear();
            let col_off = c * sz;
            for r in 0..rows {
                let off = r * stride + col_off;
                col_vals.push(T::read_raw(&data[off..off + sz], be));
            }
            let compressed = simple_compress(&col_vals, cfg).ok()?;
            let clen = u32::try_from(compressed.len()).ok()?;
            out.extend_from_slice(&clen.to_le_bytes());
            out.extend_from_slice(&compressed);
        }
    }
    Some(())
}

fn decode_typed<T: RawBits>(
    payload: &[u8],
    be: bool,
    cols: usize,
    total_elems: usize,
    out: &mut [u8],
) -> Result<(), ClsError> {
    let sz = T::SIZE;
    let expected_bytes = total_elems.checked_mul(sz).ok_or(ClsError::BadCompressedData)?;
    if out.len() != expected_bytes || cols == 0 || total_elems % cols != 0 {
        return Err(ClsError::BadCompressedData);
    }
    if cols == 1 {
        let mut vals = Vec::new();
        vals.try_reserve_exact(total_elems)
            .map_err(|_| ClsError::NotEnoughMemory)?;
        vals.resize(total_elems, T::read_raw(&vec![0u8; sz], false));
        let progress = simple_decompress_into(payload, &mut vals).map_err(|_| ClsError::BadCompressedData)?;
        if !progress.finished || progress.n_processed != total_elems {
            return Err(ClsError::BadCompressedData);
        }
        for (i, v) in vals.into_iter().enumerate() {
            let off = i * sz;
            v.write_raw(&mut out[off..off + sz], be);
        }
    } else {
        let rows = total_elems / cols;
        let stride = sz * cols;
        let mut pos = 0usize;
        let mut col_vals = Vec::new();
        col_vals
            .try_reserve_exact(rows)
            .map_err(|_| ClsError::NotEnoughMemory)?;
        col_vals.resize(rows, T::read_raw(&vec![0u8; sz], false));
        for c in 0..cols {
            if pos.checked_add(4).map_or(true, |end| end > payload.len()) {
                return Err(ClsError::BadCompressedData);
            }
            let clen = u32::from_le_bytes(payload[pos..pos + 4].try_into().unwrap()) as usize;
            pos += 4;
            let end = pos.checked_add(clen).ok_or(ClsError::BadCompressedData)?;
            if end > payload.len() {
                return Err(ClsError::BadCompressedData);
            }
            let progress =
                simple_decompress_into(&payload[pos..end], &mut col_vals).map_err(|_| ClsError::BadCompressedData)?;
            if !progress.finished || progress.n_processed != rows {
                return Err(ClsError::BadCompressedData);
            }
            pos = end;
            let col_off = c * sz;
            for (r, &v) in col_vals.iter().enumerate() {
                let off = r * stride + col_off;
                v.write_raw(&mut out[off..off + sz], be);
            }
        }
        if pos != payload.len() {
            return Err(ClsError::BadCompressedData);
        }
    }
    Ok(())
}

struct NpyStreamState {
    elem_type: ElemType,
    big_endian: bool,
    cols: u32,
    remaining_bytes: u64,
}

fn encode_chunk_with_spec(
    chunk: &[u8],
    opts: &Options,
    is_npy: bool,
    elem_type: ElemType,
    big_endian: bool,
    hdr_len: usize,
    n_elems: u64,
    cols: u32,
) -> Option<Vec<u8>> {
    let data_bytes = (n_elems as usize).checked_mul(elem_type.byte_size())?;
    let data_start = hdr_len;
    let data_end = data_start.checked_add(data_bytes)?;
    if data_end > chunk.len() {
        return None;
    }
    let tail_len = chunk.len() - data_end;

    let big_endian = if elem_type.byte_size() == 1 { false } else { big_endian };
    let mut codec_flags = 0u8;
    if is_npy {
        codec_flags |= PCO_FLAG_IS_NPY;
    }
    if big_endian {
        codec_flags |= PCO_FLAG_BIG_ENDIAN;
    }
    if cols > 1 {
        codec_flags |= PCO_FLAG_DEINTERLEAVED;
    }

    let mut payload = Vec::new();
    payload.push(codec_flags);
    payload.push(elem_type as u8);
    payload.extend_from_slice(&(hdr_len as u32).to_le_bytes());
    payload.extend_from_slice(&cols.to_le_bytes());
    payload.extend_from_slice(&n_elems.to_le_bytes());
    payload.extend_from_slice(&(tail_len as u32).to_le_bytes());
    payload.extend_from_slice(&chunk[..hdr_len]);
    payload.extend_from_slice(&chunk[data_end..]);

    let enable_8_bit = matches!(elem_type, ElemType::U8 | ElemType::I8);
    let cfg = make_chunk_config(opts, enable_8_bit);
    let data = &chunk[data_start..data_end];
    let c = cols as usize;

    let ok = match elem_type {
        ElemType::U8 => encode_typed::<u8>(data, big_endian, c, &cfg, &mut payload),
        ElemType::U16 => encode_typed::<u16>(data, big_endian, c, &cfg, &mut payload),
        ElemType::U32 => encode_typed::<u32>(data, big_endian, c, &cfg, &mut payload),
        ElemType::U64 => encode_typed::<u64>(data, big_endian, c, &cfg, &mut payload),
        ElemType::I8 => encode_typed::<i8>(data, big_endian, c, &cfg, &mut payload),
        ElemType::I16 => encode_typed::<i16>(data, big_endian, c, &cfg, &mut payload),
        ElemType::I32 => encode_typed::<i32>(data, big_endian, c, &cfg, &mut payload),
        ElemType::I64 => encode_typed::<i64>(data, big_endian, c, &cfg, &mut payload),
        ElemType::F16 => encode_typed::<f16>(data, big_endian, c, &cfg, &mut payload),
        ElemType::F32 => encode_typed::<f32>(data, big_endian, c, &cfg, &mut payload),
        ElemType::F64 => encode_typed::<f64>(data, big_endian, c, &cfg, &mut payload),
    };
    ok?;

    if payload.len() >= chunk.len() {
        return None;
    }
    Some(payload)
}

#[allow(dead_code)]
fn encode_chunk(chunk: &[u8], opts: &Options) -> Option<Vec<u8>> {
    if chunk.is_empty() {
        return None;
    }

    let (is_npy, elem_type, big_endian, hdr_len, n_elems, cols) = if opts.npy {
        if let Some(info) = parse_npy_header(chunk) {
            let sz = info.elem_type.byte_size() as u64;
            let body_len = (chunk.len() - info.header_len) as u64;
            let expected = info.num_elements.checked_mul(sz)?;
            if expected == 0 || expected != body_len {
                return None;
            }
            let cols = if opts.cols > 1 && info.num_elements % (opts.cols as u64) == 0 {
                opts.cols
            } else {
                1
            };
            (true, info.elem_type, info.big_endian, info.header_len, info.num_elements, cols)
        } else if let Some(ty) = opts.elem_type {
            let hdr_len = opts.hdr_skip.min(chunk.len());
            let body_len = chunk.len() - hdr_len;
            let group_sz = ty.byte_size().checked_mul(opts.cols as usize)?;
            let groups = body_len / group_sz;
            if groups == 0 {
                return None;
            }
            let n_elems = (groups as u64).checked_mul(opts.cols as u64)?;
            (false, ty, opts.big_endian, hdr_len, n_elems, opts.cols)
        } else {
            return None;
        }
    } else if let Some(ty) = opts.elem_type {
        let hdr_len = opts.hdr_skip.min(chunk.len());
        let body_len = chunk.len() - hdr_len;
        let group_sz = ty.byte_size().checked_mul(opts.cols as usize)?;
        let groups = body_len / group_sz;
        if groups == 0 {
            return None;
        }
        let n_elems = (groups as u64).checked_mul(opts.cols as u64)?;
        (false, ty, opts.big_endian, hdr_len, n_elems, opts.cols)
    } else {
        return None;
    };

    encode_chunk_with_spec(chunk, opts, is_npy, elem_type, big_endian, hdr_len, n_elems, cols)
}

fn decode_chunk(payload: &[u8], expected_raw_len: usize, maxout: u64) -> Result<Vec<u8>, ClsError> {
    if (expected_raw_len as u64) > maxout || payload.len() < PCO_SUBHDR_LEN {
        return Err(ClsError::BadCompressedData);
    }
    let codec_flags = payload[0];
    if (codec_flags & !(PCO_FLAG_IS_NPY | PCO_FLAG_BIG_ENDIAN | PCO_FLAG_DEINTERLEAVED)) != 0 {
        return Err(ClsError::BadCompressedData);
    }
    let elem_type = ElemType::from_tag(payload[1]).ok_or(ClsError::BadCompressedData)?;
    let big_endian = (codec_flags & PCO_FLAG_BIG_ENDIAN) != 0;
    let deinterleaved = (codec_flags & PCO_FLAG_DEINTERLEAVED) != 0;

    let hdr_len = u32::from_le_bytes(payload[2..6].try_into().unwrap()) as usize;
    let cols = u32::from_le_bytes(payload[6..10].try_into().unwrap());
    let n_elems = u64::from_le_bytes(payload[10..18].try_into().unwrap());
    let tail_len = u32::from_le_bytes(payload[18..22].try_into().unwrap()) as usize;

    if cols == 0 || cols > MAX_COLS || (deinterleaved != (cols > 1)) {
        return Err(ClsError::BadCompressedData);
    }
    if elem_type.byte_size() == 1 && big_endian {
        return Err(ClsError::BadCompressedData);
    }

    let data_bytes_u64 = n_elems
        .checked_mul(elem_type.byte_size() as u64)
        .ok_or(ClsError::BadCompressedData)?;
    let data_bytes = usize::try_from(data_bytes_u64).map_err(|_| ClsError::BadCompressedData)?;
    let total_raw = hdr_len
        .checked_add(data_bytes)
        .and_then(|v| v.checked_add(tail_len))
        .ok_or(ClsError::BadCompressedData)?;
    if total_raw != expected_raw_len {
        return Err(ClsError::BadCompressedData);
    }

    let pay_hdr_end = PCO_SUBHDR_LEN
        .checked_add(hdr_len)
        .and_then(|v| v.checked_add(tail_len))
        .ok_or(ClsError::BadCompressedData)?;
    if pay_hdr_end > payload.len() {
        return Err(ClsError::BadCompressedData);
    }
    let hdr_bytes = &payload[PCO_SUBHDR_LEN..PCO_SUBHDR_LEN + hdr_len];
    let tail_bytes = &payload[PCO_SUBHDR_LEN + hdr_len..pay_hdr_end];
    let pco_data = &payload[pay_hdr_end..];

    let n_elems_usize = usize::try_from(n_elems).map_err(|_| ClsError::BadCompressedData)?;
    let mut out = Vec::new();
    out.try_reserve_exact(expected_raw_len)
        .map_err(|_| ClsError::NotEnoughMemory)?;
    out.resize(expected_raw_len, 0u8);
    out[..hdr_len].copy_from_slice(hdr_bytes);
    if tail_len > 0 {
        out[hdr_len + data_bytes..].copy_from_slice(tail_bytes);
    }

    let data_out = &mut out[hdr_len..hdr_len + data_bytes];
    let c = cols as usize;
    match elem_type {
        ElemType::U8 => decode_typed::<u8>(pco_data, big_endian, c, n_elems_usize, data_out)?,
        ElemType::U16 => decode_typed::<u16>(pco_data, big_endian, c, n_elems_usize, data_out)?,
        ElemType::U32 => decode_typed::<u32>(pco_data, big_endian, c, n_elems_usize, data_out)?,
        ElemType::U64 => decode_typed::<u64>(pco_data, big_endian, c, n_elems_usize, data_out)?,
        ElemType::I8 => decode_typed::<i8>(pco_data, big_endian, c, n_elems_usize, data_out)?,
        ElemType::I16 => decode_typed::<i16>(pco_data, big_endian, c, n_elems_usize, data_out)?,
        ElemType::I32 => decode_typed::<i32>(pco_data, big_endian, c, n_elems_usize, data_out)?,
        ElemType::I64 => decode_typed::<i64>(pco_data, big_endian, c, n_elems_usize, data_out)?,
        ElemType::F16 => decode_typed::<f16>(pco_data, big_endian, c, n_elems_usize, data_out)?,
        ElemType::F32 => decode_typed::<f32>(pco_data, big_endian, c, n_elems_usize, data_out)?,
        ElemType::F64 => decode_typed::<f64>(pco_data, big_endian, c, n_elems_usize, data_out)?,
    }
    Ok(out)
}

fn write_stream_header(host: &ClsHost) -> Result<(), ClsError> {
    let mut hdr = [0u8; PCO1_HEADER_LEN];
    hdr[0..4].copy_from_slice(&PCO1_MAGIC);
    hdr[4] = PCO1_VERSION;
    let crc = crc32(&hdr[0..8]);
    hdr[8..12].copy_from_slice(&crc.to_le_bytes());
    host.full_write(&hdr).map(|_| ())
}

fn write_record(host: &ClsHost, kind: u8, raw_len: u32, raw_crc: u32, payload: &[u8]) -> Result<(), ClsError> {
    let pay_len = u32::try_from(payload.len()).map_err(|_| ClsError::Write)?;
    let pay_crc = if payload.is_empty() { 0 } else { crc32(payload) };
    let mut hdr = [0u8; REC_HEADER_LEN];
    hdr[0] = kind;
    hdr[4..8].copy_from_slice(&raw_len.to_le_bytes());
    hdr[8..12].copy_from_slice(&pay_len.to_le_bytes());
    hdr[12..16].copy_from_slice(&raw_crc.to_le_bytes());
    hdr[16..20].copy_from_slice(&pay_crc.to_le_bytes());
    host.full_write(&hdr)?;
    if !payload.is_empty() {
        host.full_write(payload)?;
    }
    Ok(())
}

/// Read at most `max_len` bytes using partial reads (propagating negative host codes).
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

/// Read exactly `len` bytes using bounded `256 KiB` allocation quanta to resist forged headers.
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

fn compress_stream(host: &ClsHost, opts: &Options) -> Result<(), ClsError> {
    write_stream_header(host)?;
    let block_size = opts.block_size as usize;
    let mut npy_state: Option<NpyStreamState> = None;
    let mut first_chunk = true;
    let mut carry: Vec<u8> = Vec::new();
    let mut eof = false;

    loop {
        let mut chunk = std::mem::take(&mut carry);
        if !eof && chunk.len() < block_size {
            let more = read_up_to(host, block_size - chunk.len())?;
            if more.is_empty() {
                eof = true;
            } else {
                chunk.extend_from_slice(&more);
            }
        }
        if chunk.is_empty() {
            break;
        }

        if first_chunk && opts.npy {
            first_chunk = false;
            if let Some(info) = parse_npy_header(&chunk) {
                let sz = info.elem_type.byte_size() as u64;
                if let Some(expected) = info.num_elements.checked_mul(sz) {
                    if expected > 0 {
                        let cols = if opts.cols > 1 && info.num_elements % (opts.cols as u64) == 0 {
                            opts.cols
                        } else {
                            1
                        };
                        let group_sz = sz * (cols as u64);
                        let avail_body = (chunk.len() - info.header_len) as u64;
                        let take_body = (avail_body.min(expected) / group_sz) * group_sz;
                        let take_end = info.header_len + (take_body as usize);
                        let slice = &chunk[..take_end];
                        let raw_len = u32::try_from(slice.len()).map_err(|_| ClsError::Write)?;
                        let raw_crc = crc32(slice);
                        let n_elems = take_body / sz;
                        if n_elems > 0 {
                            if let Some(payload) = encode_chunk_with_spec(
                                slice, opts, true, info.elem_type, info.big_endian,
                                info.header_len, n_elems, cols,
                            ) {
                                write_record(host, REC_PCO, raw_len, raw_crc, &payload)?;
                            } else {
                                write_record(host, REC_RAW, raw_len, raw_crc, slice)?;
                            }
                        } else {
                            write_record(host, REC_RAW, raw_len, raw_crc, slice)?;
                        }
                        if take_end < chunk.len() {
                            carry = chunk[take_end..].to_vec();
                        }
                        let rem = expected - take_body;
                        if rem > 0 {
                            npy_state = Some(NpyStreamState {
                                elem_type: info.elem_type,
                                big_endian: info.big_endian,
                                cols,
                                remaining_bytes: rem,
                            });
                        }
                        continue;
                    }
                }
            }
        }
        first_chunk = false;

        if let Some(mut st) = npy_state.take() {
            let sz = st.elem_type.byte_size() as u64;
            let group_sz = sz * (st.cols as u64);
            let take_body = ((chunk.len() as u64).min(st.remaining_bytes) / group_sz) * group_sz;
            if take_body > 0 {
                let take_end = take_body as usize;
                let slice = &chunk[..take_end];
                let raw_len = u32::try_from(slice.len()).map_err(|_| ClsError::Write)?;
                let raw_crc = crc32(slice);
                let n_elems = take_body / sz;
                if let Some(payload) = encode_chunk_with_spec(
                    slice, opts, true, st.elem_type, st.big_endian, 0, n_elems, st.cols,
                ) {
                    write_record(host, REC_PCO, raw_len, raw_crc, &payload)?;
                } else {
                    write_record(host, REC_RAW, raw_len, raw_crc, slice)?;
                }
                if take_end < chunk.len() {
                    carry = chunk[take_end..].to_vec();
                }
                st.remaining_bytes -= take_body;
                if st.remaining_bytes > 0 {
                    npy_state = Some(st);
                }
                continue;
            }
            // Less than one element group left (unexpected EOF or trailing bytes): emit raw
        }

        let raw_len = u32::try_from(chunk.len()).map_err(|_| ClsError::Write)?;
        let raw_crc = crc32(&chunk);
        if let Some(payload) = encode_chunk(&chunk, opts) {
            write_record(host, REC_PCO, raw_len, raw_crc, &payload)?;
        } else {
            write_record(host, REC_RAW, raw_len, raw_crc, &chunk)?;
        }
    }
    write_record(host, REC_END, 0, 0, &[])
}

fn decompress_stream(host: &ClsHost, opts: &Options) -> Result<(), ClsError> {
    let shdr = read_exact_arr::<PCO1_HEADER_LEN>(host)?;
    if shdr[0..4] != PCO1_MAGIC || shdr[4] != PCO1_VERSION || shdr[5] != 0 || shdr[6] != 0 || shdr[7] != 0 {
        return Err(ClsError::BadCompressedData);
    }
    let stored_crc = u32::from_le_bytes(shdr[8..12].try_into().unwrap());
    if stored_crc != crc32(&shdr[0..8]) {
        return Err(ClsError::BadCompressedData);
    }

    loop {
        let rhdr = read_exact_arr::<REC_HEADER_LEN>(host)?;
        let kind = rhdr[0];
        if rhdr[1] != 0 || rhdr[2] != 0 || rhdr[3] != 0 {
            return Err(ClsError::BadCompressedData);
        }
        let raw_len = u32::from_le_bytes(rhdr[4..8].try_into().unwrap());
        let pay_len = u32::from_le_bytes(rhdr[8..12].try_into().unwrap());
        let raw_crc = u32::from_le_bytes(rhdr[12..16].try_into().unwrap());
        let pay_crc = u32::from_le_bytes(rhdr[16..20].try_into().unwrap());

        match kind {
            REC_END => {
                if raw_len != 0 || pay_len != 0 || raw_crc != 0 || pay_crc != 0 {
                    return Err(ClsError::BadCompressedData);
                }
                let mut extra = [0u8; 1];
                if host.partial_read(&mut extra)? != 0 {
                    return Err(ClsError::BadCompressedData);
                }
                return Ok(());
            }
            REC_RAW => {
                if raw_len != pay_len || raw_crc != pay_crc || (raw_len as u64) > opts.maxout {
                    return Err(ClsError::BadCompressedData);
                }
                let raw = read_exact_vec(host, raw_len as usize)?;
                if crc32(&raw) != raw_crc {
                    return Err(ClsError::BadCompressedData);
                }
                if !raw.is_empty() {
                    host.full_write(&raw)?;
                }
            }
            REC_PCO => {
                if (raw_len as u64) > opts.maxout || (pay_len as u64) > opts.maxout || pay_len < PCO_SUBHDR_LEN as u32 {
                    return Err(ClsError::BadCompressedData);
                }
                let payload = read_exact_vec(host, pay_len as usize)?;
                if crc32(&payload) != pay_crc {
                    return Err(ClsError::BadCompressedData);
                }
                let decoded = decode_chunk(&payload, raw_len as usize, opts.maxout)?;
                if crc32(&decoded) != raw_crc {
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

fn clamped_i32(v: u64) -> i32 {
    v.min(i32::MAX as u64) as i32
}

pub struct PcoPlugin;

impl ClsPlugin for PcoPlugin {
    const ID: &'static str = "pco";
    const VERSION: &'static str = "1.1.0-cls1";
    const THREAD_SAFE: bool = true;
    const STREAM_MODE: std::ffi::c_int =
        CLS_MODE_STREAMING | CLS_MODE_WHOLE_FILE | CLS_MODE_DETERMINISTIC;
    const DESC: &'static str = "Pcodec lossless numeric/NPY compressor (Rust)";
    const HELP: &'static str = "Usage: -mpco[:type=f16|f32|f64|i8..i64|u8..u64][:be=0|1][:hdr=N][:cols=N][:maxout=size]";

    fn probe(host: &ClsHost) -> Result<std::ffi::c_int, ClsError> {
        let mut buf = [0u8; 256];
        let mut got = 0usize;
        while got < buf.len() {
            match host.partial_read(&mut buf[got..]) {
                Ok(0) => break,
                Ok(n) => got += n,
                Err(ClsError::NotImplemented) if got == 0 => {
                    got = host.full_read(&mut buf)?;
                    break;
                }
                Err(e) => return Err(e),
            }
        }
        Ok(probe_npy_prefix(&buf[..got]))
    }

    fn prepare(host: &ClsHost, params: &str) -> Result<(), ClsError> {
        let opts = parse_options(params)?;
        let canon = canonical_params(&opts);
        match host.set_param_str(&canon) {
            Ok(()) | Err(ClsError::NotImplemented) => {}
            Err(e) => return Err(e),
        }
        let mem = opts.block_size.saturating_mul(4).saturating_add(32 << 20);
        let dmem = opts
            .block_size
            .saturating_mul(2)
            .saturating_add(opts.maxout.max(opts.block_size))
            .saturating_add(16 << 20);
        host.set_block_size(clamped_i32(opts.block_size))?;
        host.set_memory(clamped_i32(mem))?;
        host.set_decompression_memory(clamped_i32(dmem))?;
        host.set_expand_data(true)?;
        Ok(())
    }

    fn compress(host: &ClsHost, params: &str) -> Result<(), ClsError> {
        let opts = parse_options(params)?;
        compress_stream(host, &opts)
    }

    fn decompress(host: &ClsHost, params: &str) -> Result<(), ClsError> {
        let opts = parse_options(params)?;
        decompress_stream(host, &opts)
    }
}

export_cls!(PcoPlugin);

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
                let cap = n.max(0) as usize;
                if bytes.len() + 1 > cap {
                    return freearc_cls::CLS_ERROR_OUTBLOCK_TOO_SMALL;
                }
                unsafe {
                    std::ptr::copy_nonoverlapping(bytes.as_ptr(), ptr as *mut u8, bytes.len());
                    *(ptr as *mut u8).add(bytes.len()) = 0;
                }
                bytes.len() as i32
            }
            freearc_cls::CLS_SET_PARAMSTR => {
                let cstr = unsafe { std::ffi::CStr::from_ptr(ptr as *const std::ffi::c_char) };
                h.params = cstr.to_string_lossy().into_owned();
                freearc_cls::CLS_OK
            }
            freearc_cls::CLS_PARTIAL_READ => {
                let want = (n.max(0) as usize).min(h.max_read);
                let avail = h.input.len().saturating_sub(h.pos);
                let take = want.min(avail);
                if take > 0 {
                    let start = h.pos;
                    unsafe {
                        std::ptr::copy_nonoverlapping(h.input.as_ptr().add(start), ptr as *mut u8, take);
                    }
                    h.pos += take;
                }
                take as i32
            }
            freearc_cls::CLS_FULL_READ => {
                let want = n.max(0) as usize;
                let avail = h.input.len().saturating_sub(h.pos);
                let take = want.min(avail);
                if take > 0 {
                    let start = h.pos;
                    unsafe {
                        std::ptr::copy_nonoverlapping(h.input.as_ptr().add(start), ptr as *mut u8, take);
                    }
                    h.pos += take;
                }
                take as i32
            }
            freearc_cls::CLS_FULL_WRITE | freearc_cls::CLS_PARTIAL_WRITE => {
                let len = n.max(0) as usize;
                if let Some(limit) = h.stop_after {
                    if h.output.len() + len > limit {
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

    fn make_npy(descr: &str, fortran: bool, shape: &str, data: &[u8], v2: bool) -> Vec<u8> {
        let fstr = if fortran { "True" } else { "False" };
        let mut dict = format!("{{'descr': '{descr}', 'fortran_order': {fstr}, 'shape': ({shape}), }}");
        let prefix_len = if v2 { 12 } else { 10 };
        while (prefix_len + dict.len() + 1) % 64 != 0 {
            dict.push(' ');
        }
        dict.push('\n');
        let mut out = Vec::with_capacity(prefix_len + dict.len() + data.len());
        out.extend_from_slice(b"\x93NUMPY");
        if v2 {
            out.push(2);
            out.push(0);
            out.extend_from_slice(&(dict.len() as u32).to_le_bytes());
        } else {
            out.push(1);
            out.push(0);
            out.extend_from_slice(&(dict.len() as u16).to_le_bytes());
        }
        out.extend_from_slice(dict.as_bytes());
        out.extend_from_slice(data);
        out
    }

    fn smooth_f64_bytes(n: usize, be: bool) -> Vec<u8> {
        let mut out = Vec::with_capacity(n * 8);
        for i in 0..n {
            let mut v = 100.0 + (i as f64) * 0.01 + ((i as f64) * 0.02).sin() * 2.5;
            if i == 5 {
                v = -0.0;
            }
            let b = if i == 9 {
                0x7ff8_0000_0000_1234u64
            } else {
                v.to_bits()
            };
            out.extend_from_slice(&if be { b.to_be_bytes() } else { b.to_le_bytes() });
        }
        out
    }

    #[test]
    fn roundtrip_npy_v1_v2_and_ratio() {
        let raw_f64 = smooth_f64_bytes(20_000, false);
        let npy_v1 = make_npy("<f8", false, "20000,", &raw_f64, false);
        let (rc, comp) = run_op(freearc_cls::CLS_COMPRESS, npy_v1.clone(), "", 17, None);
        assert_eq!(rc, freearc_cls::CLS_OK);
        assert!(comp.len() * 2 < npy_v1.len(), "expected >2x compression: {} vs {}", comp.len(), npy_v1.len());
        let (rc, decomp) = run_op(freearc_cls::CLS_DECOMPRESS, comp, "", 13, None);
        assert_eq!(rc, freearc_cls::CLS_OK);
        assert_eq!(decomp, npy_v1);

        let raw_be = smooth_f64_bytes(4_000, true);
        let npy_v2 = make_npy(">f8", true, "40, 100", &raw_be, true);
        let (rc, comp) = run_op(freearc_cls::CLS_COMPRESS, npy_v2.clone(), "l=6", usize::MAX, None);
        assert_eq!(rc, freearc_cls::CLS_OK);
        let (rc, decomp) = run_op(freearc_cls::CLS_DECOMPRESS, comp, "", usize::MAX, None);
        assert_eq!(rc, freearc_cls::CLS_OK);
        assert_eq!(decomp, npy_v2);
    }

    #[test]
    fn roundtrip_raw_types_cols_hdr_and_tail() {
        // f32 interleaved 3-column sensor stream + 11-byte header + 3-byte unaligned tail
        let mut raw = b"HDR12345678".to_vec();
        for i in 0..10_000usize {
            let x = (i as f32) * 0.1;
            let y = 500.0 + ((i as f32) * 0.05).sin() * 10.0;
            let z = -(i as f32) * 0.02;
            raw.extend_from_slice(&x.to_le_bytes());
            raw.extend_from_slice(&y.to_le_bytes());
            raw.extend_from_slice(&z.to_le_bytes());
        }
        raw.extend_from_slice(&[0xDE, 0xAD, 0xBE]);
        let (rc, comp) = run_op(freearc_cls::CLS_COMPRESS, raw.clone(), "type=f32:hdr=11:cols=3:l=8", usize::MAX, None);
        assert_eq!(rc, freearc_cls::CLS_OK);
        assert!(comp.len() < raw.len() / 2);
        let (rc, decomp) = run_op(freearc_cls::CLS_DECOMPRESS, comp, "", usize::MAX, None);
        assert_eq!(rc, freearc_cls::CLS_OK);
        assert_eq!(decomp, raw);

        // f16, i64, u8, i8
        let f16_bytes: Vec<u8> = (0..4000u16)
            .flat_map(|i| f16::from_f32((i as f32) * 0.01).to_le_bytes())
            .collect();
        let (rc, c16) = run_op(freearc_cls::CLS_COMPRESS, f16_bytes.clone(), "type=f16:delta=c1", usize::MAX, None);
        assert_eq!(rc, freearc_cls::CLS_OK);
        let (rc, d16) = run_op(freearc_cls::CLS_DECOMPRESS, c16, "", usize::MAX, None);
        assert_eq!(rc, freearc_cls::CLS_OK);
        assert_eq!(d16, f16_bytes);

        let u8_bytes: Vec<u8> = (0..16000u32).map(|i| ((i / 8) % 256) as u8).collect();
        let (rc, cu8) = run_op(freearc_cls::CLS_COMPRESS, u8_bytes.clone(), "type=u8", usize::MAX, None);
        assert_eq!(rc, freearc_cls::CLS_OK);
        let (rc, du8) = run_op(freearc_cls::CLS_DECOMPRESS, cu8, "", usize::MAX, None);
        assert_eq!(rc, freearc_cls::CLS_OK);
        assert_eq!(du8, u8_bytes);

        let i64_bytes: Vec<u8> = (0..4000i64).flat_map(|i| (i * 1000).to_be_bytes()).collect();
        let (rc, ci64) = run_op(freearc_cls::CLS_COMPRESS, i64_bytes.clone(), "type=i64:be=1:mode=classic", usize::MAX, None);
        assert_eq!(rc, freearc_cls::CLS_OK);
        let (rc, di64) = run_op(freearc_cls::CLS_DECOMPRESS, ci64, "", usize::MAX, None);
        assert_eq!(rc, freearc_cls::CLS_OK);
        assert_eq!(di64, i64_bytes);
    }

    #[test]
    fn probe_empty_raw_fallback_and_adversarial() {
        let raw_f32: Vec<u8> = (0..1000u32).flat_map(|i| (i as f32).to_le_bytes()).collect();
        let npy = make_npy("<f4", false, "1000,", &raw_f32, false);
        let (score, _) = run_op(freearc_cls::CLS_PROBE, npy[..64].to_vec(), "", usize::MAX, None);
        assert_eq!(score, 90);
        let (score, _) = run_op(freearc_cls::CLS_PROBE, npy.clone(), "", usize::MAX, None);
        assert_eq!(score, 95);
        let (score, _) = run_op(freearc_cls::CLS_PROBE, b"not numpy data".to_vec(), "", usize::MAX, None);
        assert_eq!(score, 0);

        // Probe must fall back to CLS_FULL_READ when CLS_PARTIAL_READ returns -2
        extern "C" fn mock_cb_no_partial(
            inst: *mut c_void,
            op: i32,
            ptr: *mut c_void,
            n: i32,
        ) -> i32 {
            if op == freearc_cls::CLS_PARTIAL_READ {
                return freearc_cls::CLS_ERROR_NOT_IMPLEMENTED;
            }
            mock_cb(inst, op, ptr, n)
        }
        let mut cell = RefCell::new(MockHost {
            input: npy.clone(),
            pos: 0,
            output: Vec::new(),
            params: String::new(),
            max_read: usize::MAX,
            stop_after: None,
        });
        let score_fb = ClsMain(
            freearc_cls::CLS_PROBE,
            Some(mock_cb_no_partial),
            &mut cell as *mut _ as *mut c_void,
        );
        assert_eq!(score_fb, 95);

        // Empty stream
        let (rc, comp_empty) = run_op(freearc_cls::CLS_COMPRESS, Vec::new(), "", usize::MAX, None);
        assert_eq!(rc, freearc_cls::CLS_OK);
        assert_eq!(comp_empty.len(), PCO1_HEADER_LEN + REC_HEADER_LEN);
        let (rc, d_empty) = run_op(freearc_cls::CLS_DECOMPRESS, comp_empty.clone(), "", usize::MAX, None);
        assert_eq!(rc, freearc_cls::CLS_OK);
        assert!(d_empty.is_empty());

        // Trailing garbage after REC_END rejected
        let mut with_extra = comp_empty;
        with_extra.push(0x42);
        let (rc, _) = run_op(freearc_cls::CLS_DECOMPRESS, with_extra, "", usize::MAX, None);
        assert_eq!(rc, freearc_cls::CLS_ERROR_BAD_COMPRESSED_DATA);

        // Unrecognized data falls back to REC_RAW losslessly
        let noise = b"hello world plain text".to_vec();
        let (rc, c_noise) = run_op(freearc_cls::CLS_COMPRESS, noise.clone(), "", usize::MAX, None);
        assert_eq!(rc, freearc_cls::CLS_OK);
        assert_eq!(c_noise[PCO1_HEADER_LEN], REC_RAW);
        let (rc, d_noise) = run_op(freearc_cls::CLS_DECOMPRESS, c_noise, "", usize::MAX, None);
        assert_eq!(rc, freearc_cls::CLS_OK);
        assert_eq!(d_noise, noise);

        // Bitflip in REC_PCO payload rejected
        let (rc, mut comp) = run_op(freearc_cls::CLS_COMPRESS, npy, "", usize::MAX, None);
        assert_eq!(rc, freearc_cls::CLS_OK);
        let mid = comp.len() / 2;
        comp[mid] ^= 0xFF;
        let (rc, _) = run_op(freearc_cls::CLS_DECOMPRESS, comp, "", usize::MAX, None);
        assert_eq!(rc, freearc_cls::CLS_ERROR_BAD_COMPRESSED_DATA);

        // Forged huge raw_len/pay_len rejected without OOM
        let mut forged = vec![0u8; PCO1_HEADER_LEN + REC_HEADER_LEN];
        forged[0..4].copy_from_slice(&PCO1_MAGIC);
        forged[4] = PCO1_VERSION;
        let hcrc = crc32(&forged[0..8]);
        forged[8..12].copy_from_slice(&hcrc.to_le_bytes());
        forged[12] = REC_PCO;
        forged[16..20].copy_from_slice(&u32::MAX.to_le_bytes());
        forged[20..24].copy_from_slice(&u32::MAX.to_le_bytes());
        let (rc, _) = run_op(freearc_cls::CLS_DECOMPRESS, forged, "", usize::MAX, None);
        assert_eq!(rc, freearc_cls::CLS_ERROR_BAD_COMPRESSED_DATA);

        // Exact -9 propagation during partial/solid extract
        let raw_big = smooth_f64_bytes(10_000, false);
        let npy_big = make_npy("<f8", false, "10000,", &raw_big, false);
        let (rc, comp_big) = run_op(freearc_cls::CLS_COMPRESS, npy_big, "", usize::MAX, None);
        assert_eq!(rc, freearc_cls::CLS_OK);
        let (rc, _) = run_op(freearc_cls::CLS_DECOMPRESS, comp_big, "", usize::MAX, Some(100));
        assert_eq!(rc, freearc_cls::CLS_ERROR_NO_MORE_DATA_REQUIRED);

        // Invalid options rejected
        for bad in ["l=13", "type=foo", "b=1k", "cols=0", "delta=c9", "mode=bogus", "nope=1", "bare"] {
            assert_eq!(parse_options(bad), Err(ClsError::InvalidCompressor), "should reject {bad}");
        }
    }

    #[test]
    fn concurrent_thread_safety() {
        let raw_f64 = smooth_f64_bytes(12_000, false);
        let npy = make_npy("<f8", false, "12000,", &raw_f64, false);
        let handles: Vec<_> = (0..4)
            .map(|_| {
                let data = npy.clone();
                thread::spawn(move || {
                    for _ in 0..3 {
                        let (rc, comp) = run_op(freearc_cls::CLS_COMPRESS, data.clone(), "l=6", usize::MAX, None);
                        assert_eq!(rc, freearc_cls::CLS_OK);
                        let (rc, decomp) = run_op(freearc_cls::CLS_DECOMPRESS, comp, "", usize::MAX, None);
                        assert_eq!(rc, freearc_cls::CLS_OK);
                        assert_eq!(decomp, data);
                    }
                })
            })
            .collect();
        for h in handles {
            h.join().unwrap();
        }
    }

    #[test]
    fn roundtrip_multiblock_npy_streaming() {
        // 30,000 f64 = 240 KiB > 64 KiB block -> spans 4 blocks, ALL compressed
        let raw_f64 = smooth_f64_bytes(30_000, false);
        let npy = make_npy("<f8", false, "30000,", &raw_f64, false);
        let (rc, comp) = run_op(freearc_cls::CLS_COMPRESS, npy.clone(), "b=64k", 131, None);
        assert_eq!(rc, freearc_cls::CLS_OK);
        assert!(comp.len() * 2 < npy.len(), "multi-block .npy failed to compress: {} vs {}", comp.len(), npy.len());
        let (rc, decomp) = run_op(freearc_cls::CLS_DECOMPRESS, comp, "b=64k", 113, None);
        assert_eq!(rc, freearc_cls::CLS_OK);
        assert_eq!(decomp, npy);
    }
}
