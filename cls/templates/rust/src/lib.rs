//! Reference 64-bit FreeArc-c CLS v0.10 plugin template in Rust (`cls-xor`).
//!
//! Demonstrates:
//! - Canonical ABI binding via `src/Compression/_CLS/freearc_cls.rs` (zero external crates)
//! - Safe `CLS_THREAD_SAFE = true` for `-m4x4` and parallel block extraction
//! - Parameter parsing and validation during `CLS_PREPARE_METHOD`
//! - Idiomatic `std::io::Read` / `std::io::Write` loop over `ClsHost::stream()`
//! - Lossless propagation of negative write codes (`CLS_ERROR_NO_MORE_DATA_REQUIRED` = `-9`)
//! - Panic-safe `ClsMain` export via `export_cls!`

#[path = "../../../../src/Compression/_CLS/freearc_cls.rs"]
#[allow(dead_code)]
mod freearc_cls;

use std::io::{Read, Write};

use freearc_cls::{ClsError, ClsHost, ClsPlugin};

const DEFAULT_XOR_KEY: u8 = 0xAA;
const IO_BUFSZ: usize = 65536;

fn parse_key(params: &str) -> Result<u8, ClsError> {
    let trimmed = params.trim();
    if trimmed.is_empty() {
        return Ok(DEFAULT_XOR_KEY);
    }

    // Support optional k=<val> prefix as well as bare decimal / 0xNN / $NN
    let value = trimmed
        .strip_prefix("k=")
        .or_else(|| trimmed.strip_prefix("K="))
        .unwrap_or(trimmed);

    let parsed = if let Some(hex) = value
        .strip_prefix("0x")
        .or_else(|| value.strip_prefix("0X"))
        .or_else(|| value.strip_prefix('$'))
    {
        u8::from_str_radix(hex, 16)
    } else {
        value.parse::<u8>()
    };

    parsed.map_err(|_| ClsError::InvalidCompressor)
}

fn run_xor(host: &ClsHost, params: &str) -> Result<(), ClsError> {
    let key = parse_key(params)?;
    let mut stream = host.stream();
    let mut buf = vec![0u8; IO_BUFSZ];

    loop {
        let n = stream.read(&mut buf)?;
        if n == 0 {
            break;
        }
        for b in &mut buf[..n] {
            *b ^= key;
        }
        // Propagates CLS_ERROR_NO_MORE_DATA_REQUIRED (-9) losslessly via From<io::Error>
        stream.write_all(&buf[..n])?;
    }

    Ok(())
}

struct XorPlugin;

impl ClsPlugin for XorPlugin {
    const ID: &'static str = "example.rust.xor";
    const VERSION: &'static str = "1.0.0";
    const THREAD_SAFE: bool = true;

    fn prepare(_host: &ClsHost, params: &str) -> Result<(), ClsError> {
        let _ = parse_key(params)?;
        Ok(())
    }

    fn compress(host: &ClsHost, params: &str) -> Result<(), ClsError> {
        run_xor(host, params)
    }

    fn decompress(host: &ClsHost, params: &str) -> Result<(), ClsError> {
        run_xor(host, params)
    }
}

export_cls!(XorPlugin);

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn parses_key_formats() {
        assert_eq!(parse_key(""), Ok(0xAA));
        assert_eq!(parse_key("0x55"), Ok(0x55));
        assert_eq!(parse_key("k=0x3C"), Ok(0x3C));
        assert_eq!(parse_key("$1f"), Ok(0x1F));
        assert_eq!(parse_key("42"), Ok(42));
        assert_eq!(parse_key("300"), Err(ClsError::InvalidCompressor));
        assert_eq!(parse_key("bogus"), Err(ClsError::InvalidCompressor));
    }
}

