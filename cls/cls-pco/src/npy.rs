//! Minimal, strict NumPy `.npy` (v1.0 / v2.0 / v3.0) header parser.
//!
//! Only accepts numeric scalar dtypes supported natively by `pco` (`u8`..`u64`,
//! `i8`..`i64`, `f16`, `f32`, `f64`). Preserves header bytes verbatim so any
//! archive round-trip is 100% bit-exact.

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
#[repr(u8)]
pub enum ElemType {
    U8 = 1,
    U16 = 2,
    U32 = 3,
    U64 = 4,
    I8 = 5,
    I16 = 6,
    I32 = 7,
    I64 = 8,
    F16 = 9,
    F32 = 10,
    F64 = 11,
}

impl ElemType {
    pub fn from_tag(tag: u8) -> Option<Self> {
        match tag {
            1 => Some(Self::U8),
            2 => Some(Self::U16),
            3 => Some(Self::U32),
            4 => Some(Self::U64),
            5 => Some(Self::I8),
            6 => Some(Self::I16),
            7 => Some(Self::I32),
            8 => Some(Self::I64),
            9 => Some(Self::F16),
            10 => Some(Self::F32),
            11 => Some(Self::F64),
            _ => None,
        }
    }

    pub fn from_name(s: &str) -> Option<Self> {
        match s.to_ascii_lowercase().as_str() {
            "u8" | "uint8" => Some(Self::U8),
            "u16" | "uint16" => Some(Self::U16),
            "u32" | "uint32" => Some(Self::U32),
            "u64" | "uint64" => Some(Self::U64),
            "i8" | "int8" => Some(Self::I8),
            "i16" | "int16" => Some(Self::I16),
            "i32" | "int32" => Some(Self::I32),
            "i64" | "int64" => Some(Self::I64),
            "f16" | "float16" => Some(Self::F16),
            "f32" | "float32" => Some(Self::F32),
            "f64" | "float64" => Some(Self::F64),
            _ => None,
        }
    }

    pub fn as_str(self) -> &'static str {
        match self {
            Self::U8 => "u8",
            Self::U16 => "u16",
            Self::U32 => "u32",
            Self::U64 => "u64",
            Self::I8 => "i8",
            Self::I16 => "i16",
            Self::I32 => "i32",
            Self::I64 => "i64",
            Self::F16 => "f16",
            Self::F32 => "f32",
            Self::F64 => "f64",
        }
    }

    pub fn byte_size(self) -> usize {
        match self {
            Self::U8 | Self::I8 => 1,
            Self::U16 | Self::I16 | Self::F16 => 2,
            Self::U32 | Self::I32 | Self::F32 => 4,
            Self::U64 | Self::I64 | Self::F64 => 8,
        }
    }
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct NpyInfo {
    pub header_len: usize,
    pub elem_type: ElemType,
    pub big_endian: bool,
    pub fortran_order: bool,
    pub num_elements: u64,
}

const NPY_MAGIC: &[u8; 6] = b"\x93NUMPY";
const MAX_NPY_HEADER: usize = 16 * 1024 * 1024;

/// Fast CLS_PROBE helper for `.npy` streams.
pub fn probe_npy_prefix(prefix: &[u8]) -> i32 {
    if prefix.len() < 8 || &prefix[0..6] != NPY_MAGIC {
        return 0;
    }
    let major = prefix[6];
    let minor = prefix[7];
    if !matches!((major, minor), (1, 0) | (2, 0) | (3, 0)) {
        return 0;
    }
    let hdr_field_offset = 8;
    let dict_start = if major == 1 {
        if prefix.len() < 10 {
            return 90;
        }
        let hlen = u16::from_le_bytes([prefix[hdr_field_offset], prefix[hdr_field_offset + 1]]) as usize;
        if hlen == 0 || hlen > MAX_NPY_HEADER {
            return 0;
        }
        let total = 10 + hlen;
        if prefix.len() >= total {
            return if parse_npy_header(&prefix[..total]).is_some() { 95 } else { 0 };
        }
        10
    } else {
        if prefix.len() < 12 {
            return 90;
        }
        let hlen = u32::from_le_bytes([
            prefix[hdr_field_offset],
            prefix[hdr_field_offset + 1],
            prefix[hdr_field_offset + 2],
            prefix[hdr_field_offset + 3],
        ]) as usize;
        if hlen == 0 || hlen > MAX_NPY_HEADER {
            return 0;
        }
        let total = 12 + hlen;
        if prefix.len() >= total {
            return if parse_npy_header(&prefix[..total]).is_some() { 95 } else { 0 };
        }
        12
    };
    // Partial header: confirm it begins like a Python dict.
    if dict_start < prefix.len() && prefix[dict_start] != b'{' {
        return 0;
    }
    90
}

fn parse_descr(s: &str) -> Option<(ElemType, bool)> {
    let bytes = s.as_bytes();
    if bytes.len() < 3 {
        return None;
    }
    let big_endian = match bytes[0] {
        b'<' | b'|' => false,
        b'>' => true,
        b'=' => cfg!(target_endian = "big"),
        _ => return None,
    };
    let elem = match &s[1..] {
        "u1" => ElemType::U8,
        "u2" => ElemType::U16,
        "u4" => ElemType::U32,
        "u8" => ElemType::U64,
        "i1" => ElemType::I8,
        "i2" => ElemType::I16,
        "i4" => ElemType::I32,
        "i8" => ElemType::I64,
        "f2" => ElemType::F16,
        "f4" => ElemType::F32,
        "f8" => ElemType::F64,
        _ => return None,
    };
    if elem.byte_size() == 1 {
        Some((elem, false))
    } else {
        Some((elem, big_endian))
    }
}

fn extract_quoted_value<'a>(dict: &'a str, key: &str) -> Option<&'a str> {
    for quote in ['\'', '"'] {
        let needle = format!("{quote}{key}{quote}");
        if let Some(pos) = dict.find(&needle) {
            let rest = dict[pos + needle.len()..].trim_start();
            let rest = rest.strip_prefix(':')?.trim_start();
            let q = rest.chars().next()?;
            if q != '\'' && q != '"' {
                return None;
            }
            let inner = &rest[q.len_utf8()..];
            let end = inner.find(q)?;
            return Some(&inner[..end]);
        }
    }
    None
}

fn extract_bool_value(dict: &str, key: &str) -> Option<bool> {
    for quote in ['\'', '"'] {
        let needle = format!("{quote}{key}{quote}");
        if let Some(pos) = dict.find(&needle) {
            let rest = dict[pos + needle.len()..].trim_start();
            let rest = rest.strip_prefix(':')?.trim_start();
            if rest.starts_with("True") {
                return Some(true);
            }
            if rest.starts_with("False") {
                return Some(false);
            }
            return None;
        }
    }
    None
}

fn extract_shape_count(dict: &str) -> Option<u64> {
    for quote in ['\'', '"'] {
        let needle = format!("{quote}shape{quote}");
        if let Some(pos) = dict.find(&needle) {
            let rest = dict[pos + needle.len()..].trim_start();
            let rest = rest.strip_prefix(':')?.trim_start();
            let rest = rest.strip_prefix('(')?;
            let end = rest.find(')')?;
            let inner = rest[..end].trim();
            if inner.is_empty() {
                return Some(1); // 0-d scalar array
            }
            let mut total: u64 = 1;
            for part in inner.split(',') {
                let p = part.trim();
                if p.is_empty() {
                    continue;
                }
                if !p.bytes().all(|b| b.is_ascii_digit()) {
                    return None;
                }
                let dim: u64 = p.parse().ok()?;
                total = total.checked_mul(dim)?;
            }
            return Some(total);
        }
    }
    None
}

/// Parse a complete `.npy` header from the beginning of `buf`.
pub fn parse_npy_header(buf: &[u8]) -> Option<NpyInfo> {
    if buf.len() < 10 || &buf[0..6] != NPY_MAGIC {
        return None;
    }
    let major = buf[6];
    let minor = buf[7];
    let (dict_start, hdr_len) = match (major, minor) {
        (1, 0) => {
            let hlen = u16::from_le_bytes([buf[8], buf[9]]) as usize;
            (10usize, hlen)
        }
        (2, 0) | (3, 0) => {
            if buf.len() < 12 {
                return None;
            }
            let hlen = u32::from_le_bytes([buf[8], buf[9], buf[10], buf[11]]) as usize;
            (12usize, hlen)
        }
        _ => return None,
    };
    if hdr_len == 0 || hdr_len > MAX_NPY_HEADER {
        return None;
    }
    let total_hdr = dict_start.checked_add(hdr_len)?;
    if buf.len() < total_hdr {
        return None;
    }
    let dict_bytes = &buf[dict_start..total_hdr];
    // Reject missing newline terminator on standard .npy headers.
    if *dict_bytes.last()? != b'\n' {
        return None;
    }
    let dict = std::str::from_utf8(dict_bytes).ok()?.trim();
    if !dict.starts_with('{') || !dict.ends_with('}') {
        return None;
    }
    // Reject structured/nested dtypes containing '[' or '('.
    let descr = extract_quoted_value(dict, "descr")?;
    let (elem_type, big_endian) = parse_descr(descr)?;
    let fortran_order = extract_bool_value(dict, "fortran_order")?;
    let num_elements = extract_shape_count(dict)?;

    Some(NpyInfo {
        header_len: total_hdr,
        elem_type,
        big_endian,
        fortran_order,
        num_elements,
    })
}

