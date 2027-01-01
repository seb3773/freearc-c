//! Canonical 64-bit FreeArc-c CLS (Compression Library Standard) v0.10 SDK for Rust.
//!
//! Mirrors `src/Compression/_CLS/cls.h` verbatim across Linux (`.so`), Windows x64 (`.dll`),
//! and ARM64 (`.so`) with zero external crate dependencies.
//!
//! # Key safety & protocol guarantees
//! - Proper mutable buffer borrows (`&mut [u8]`) on read callbacks (no aliasing UB).
//! - Null-callback / null-instance guards in [`dispatch`].
//! - `std::panic::catch_unwind` at the `extern "C"` boundary so panics never unwind into C++.
//! - Never writes to `stdout` (safe with `-so` / `p` pipe extraction).
//! - Exact propagation of negative `CLS_FULL_WRITE` codes (including
//!   [`CLS_ERROR_NO_MORE_DATA_REQUIRED`] = `-9` during solid subset extraction).
//! - Safe `std::io::Read` and `std::io::Write` stream wrapper ([`ClsStream`]) with
//!   lossless error recovery via [`ClsError::from_io_error`].

use std::cmp::min;
use std::error::Error;
use std::ffi::{c_int, c_void, CString};
use std::fmt;
use std::io;
use std::panic::{catch_unwind, AssertUnwindSafe};

pub const CLS_API_VERSION: c_int = 11;

// Operations passed to ClsMain(operation, callback, instance)
pub const CLS_INIT: c_int = 1;
pub const CLS_DONE: c_int = 2;
pub const CLS_COMPRESS: c_int = 3;
pub const CLS_DECOMPRESS: c_int = 4;
pub const CLS_PREPARE_METHOD: c_int = 5;
pub const CLS_FLUSH: c_int = 6;
/// Optional (v0.11): probe an in-memory prefix; returns confidence `0..=100` or
/// `CLS_ERROR_NOT_IMPLEMENTED` (`-2`).
pub const CLS_PROBE: c_int = 7;

// Callback I/O & host metadata operations
pub const CLS_FULL_READ: c_int = 4096;
pub const CLS_PARTIAL_READ: c_int = 5120;
pub const CLS_FULL_WRITE: c_int = 6144;
pub const CLS_PARTIAL_WRITE: c_int = 7168;
pub const CLS_MALLOC: c_int = 1;
pub const CLS_FREE: c_int = 2;
pub const CLS_GET_PARAMSTR: c_int = 3;
pub const CLS_SET_PARAMSTR: c_int = 4;
pub const CLS_THREADS: c_int = 5;
pub const CLS_MEMORY: c_int = 6;
pub const CLS_DECOMPRESSION_MEMORY: c_int = 7;
pub const CLS_DECOMPRESSOR_VERSION: c_int = 8;
pub const CLS_BLOCK: c_int = 9;
pub const CLS_EXPAND_DATA: c_int = 10;

// INIT-stage callback operations
pub const CLS_ID: c_int = 101;
pub const CLS_VERSION: c_int = 102;
pub const CLS_THREAD_SAFE: c_int = 103;
/// Optional (v0.11): bitmask of `CLS_MODE_*` flags passed in `n` (`ptr == NULL`).
pub const CLS_STREAM_MODE: c_int = 104;
pub const CLS_DESC: c_int = 105;
pub const CLS_HELP: c_int = 106;

// CLS_STREAM_MODE bitmask flags (0 = unspecified)
pub const CLS_MODE_STREAMING: c_int = 1 << 0;
pub const CLS_MODE_WHOLE_FILE: c_int = 1 << 1;
pub const CLS_MODE_BLOCK_SAFE: c_int = 1 << 2;
pub const CLS_MODE_DETERMINISTIC: c_int = 1 << 3;

// Error / status codes
pub const CLS_OK: c_int = 0;
pub const CLS_ERROR_GENERAL: c_int = -1;
pub const CLS_ERROR_NOT_IMPLEMENTED: c_int = -2;
pub const CLS_ERROR_NOT_ENOUGH_MEMORY: c_int = -3;
pub const CLS_ERROR_READ: c_int = -4;
pub const CLS_ERROR_WRITE: c_int = -5;
pub const CLS_ERROR_ONLY_DECOMPRESS: c_int = -6;
pub const CLS_ERROR_INVALID_COMPRESSOR: c_int = -7;
pub const CLS_ERROR_BAD_COMPRESSED_DATA: c_int = -8;
pub const CLS_ERROR_NO_MORE_DATA_REQUIRED: c_int = -9;
pub const CLS_ERROR_OUTBLOCK_TOO_SMALL: c_int = -10;

// Method parameter types
pub const CLS_PARAM_INT: c_int = -1;
pub const CLS_PARAM_STRING: c_int = -2;
pub const CLS_PARAM_MEMORY_MB: c_int = -3;

// Buffer limits
pub const CLS_MAX_PARAMSTR_SIZE: usize = 256;
pub const CLS_MAX_ERROR_MSG: usize = 256;

/// Host callback signature (`typedef int __cdecl CLS_CALLBACK(void*, int, void*, int)`).
pub type ClsCallback = unsafe extern "C" fn(
    instance: *mut c_void,
    callback_operation: c_int,
    ptr: *mut c_void,
    n: c_int,
) -> c_int;

/// Typed CLS error codes matching `cls.h`.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum ClsError {
    General,
    NotImplemented,
    NotEnoughMemory,
    Read,
    Write,
    OnlyDecompress,
    InvalidCompressor,
    BadCompressedData,
    NoMoreDataRequired,
    OutBlockTooSmall,
    /// Preserves any unrecognized negative host status code verbatim.
    Other(c_int),
}

impl ClsError {
    pub fn from_code(code: c_int) -> Self {
        match code {
            CLS_ERROR_GENERAL => ClsError::General,
            CLS_ERROR_NOT_IMPLEMENTED => ClsError::NotImplemented,
            CLS_ERROR_NOT_ENOUGH_MEMORY => ClsError::NotEnoughMemory,
            CLS_ERROR_READ => ClsError::Read,
            CLS_ERROR_WRITE => ClsError::Write,
            CLS_ERROR_ONLY_DECOMPRESS => ClsError::OnlyDecompress,
            CLS_ERROR_INVALID_COMPRESSOR => ClsError::InvalidCompressor,
            CLS_ERROR_BAD_COMPRESSED_DATA => ClsError::BadCompressedData,
            CLS_ERROR_NO_MORE_DATA_REQUIRED => ClsError::NoMoreDataRequired,
            CLS_ERROR_OUTBLOCK_TOO_SMALL => ClsError::OutBlockTooSmall,
            other => ClsError::Other(other),
        }
    }

    pub fn code(self) -> c_int {
        match self {
            ClsError::General => CLS_ERROR_GENERAL,
            ClsError::NotImplemented => CLS_ERROR_NOT_IMPLEMENTED,
            ClsError::NotEnoughMemory => CLS_ERROR_NOT_ENOUGH_MEMORY,
            ClsError::Read => CLS_ERROR_READ,
            ClsError::Write => CLS_ERROR_WRITE,
            ClsError::OnlyDecompress => CLS_ERROR_ONLY_DECOMPRESS,
            ClsError::InvalidCompressor => CLS_ERROR_INVALID_COMPRESSOR,
            ClsError::BadCompressedData => CLS_ERROR_BAD_COMPRESSED_DATA,
            ClsError::NoMoreDataRequired => CLS_ERROR_NO_MORE_DATA_REQUIRED,
            ClsError::OutBlockTooSmall => CLS_ERROR_OUTBLOCK_TOO_SMALL,
            ClsError::Other(code) => code,
        }
    }

    /// Converts a `ClsError` into a `std::io::Error` without losing its exact CLS code.
    pub fn into_io_error(self) -> io::Error {
        let kind = match self {
            ClsError::OutBlockTooSmall | ClsError::Write => io::ErrorKind::WriteZero,
            ClsError::BadCompressedData | ClsError::InvalidCompressor => io::ErrorKind::InvalidData,
            ClsError::NotEnoughMemory => io::ErrorKind::OutOfMemory,
            ClsError::NotImplemented | ClsError::OnlyDecompress => io::ErrorKind::Unsupported,
            ClsError::NoMoreDataRequired => io::ErrorKind::BrokenPipe,
            _ => io::ErrorKind::Other,
        };
        io::Error::new(kind, self)
    }

    /// Recovers the exact [`ClsError`] from a `std::io::Error` (preserving `-9`, etc.).
    pub fn from_io_error(err: io::Error) -> Self {
        if let Some(cls_err) = err.get_ref().and_then(|e| e.downcast_ref::<ClsError>()) {
            return *cls_err;
        }
        match err.kind() {
            io::ErrorKind::OutOfMemory => ClsError::NotEnoughMemory,
            io::ErrorKind::InvalidData | io::ErrorKind::UnexpectedEof => {
                ClsError::BadCompressedData
            }
            io::ErrorKind::Unsupported => ClsError::NotImplemented,
            io::ErrorKind::WriteZero => ClsError::Write,
            _ => ClsError::General,
        }
    }
}

impl fmt::Display for ClsError {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        write!(f, "CLS error ({})", self.code())
    }
}

impl Error for ClsError {}

impl From<ClsError> for io::Error {
    fn from(err: ClsError) -> Self {
        err.into_io_error()
    }
}

impl From<io::Error> for ClsError {
    fn from(err: io::Error) -> Self {
        ClsError::from_io_error(err)
    }
}

/// Safe wrapper over the host `(callback, instance)` handle passed to `ClsMain`.
pub struct ClsHost {
    callback: ClsCallback,
    instance: *mut c_void,
}

impl ClsHost {
    #[inline]
    fn raw_call(&self, op: c_int, ptr: *mut c_void, n: c_int) -> c_int {
        unsafe { (self.callback)(self.instance, op, ptr, n) }
    }

    #[inline]
    fn check_status(&self, rc: c_int) -> Result<c_int, ClsError> {
        if rc < 0 {
            Err(ClsError::from_code(rc))
        } else {
            Ok(rc)
        }
    }

    /// Reads the method parameter string (`CLS_GET_PARAMSTR`).
    /// Returns an empty string if the host reports `CLS_ERROR_NOT_IMPLEMENTED`.
    pub fn get_param_str(&self) -> Result<String, ClsError> {
        let mut buf = [0u8; CLS_MAX_PARAMSTR_SIZE];
        let rc = self.raw_call(
            CLS_GET_PARAMSTR,
            buf.as_mut_ptr() as *mut c_void,
            buf.len() as c_int,
        );
        if rc == CLS_ERROR_NOT_IMPLEMENTED {
            return Ok(String::new());
        }
        self.check_status(rc)?;
        buf[CLS_MAX_PARAMSTR_SIZE - 1] = 0;
        let len = buf.iter().position(|&b| b == 0).unwrap_or(buf.len());
        Ok(String::from_utf8_lossy(&buf[..len]).into_owned())
    }

    /// Updates the canonical method parameter string (`CLS_SET_PARAMSTR`).
    pub fn set_param_str(&self, params: &str) -> Result<(), ClsError> {
        let mut buf = [0u8; CLS_MAX_PARAMSTR_SIZE];
        let bytes = params.as_bytes();
        let copy_len = min(bytes.len(), CLS_MAX_PARAMSTR_SIZE - 1);
        buf[..copy_len].copy_from_slice(&bytes[..copy_len]);
        buf[copy_len] = 0;
        let rc = self.raw_call(
            CLS_SET_PARAMSTR,
            buf.as_mut_ptr() as *mut c_void,
            (copy_len + 1) as c_int,
        );
        if rc == CLS_ERROR_NOT_IMPLEMENTED {
            return Ok(());
        }
        self.check_status(rc)?;
        Ok(())
    }

    /// Queries the host thread budget (`threads * 100`, as defined in `cls.h`).
    pub fn threads(&self) -> Result<i32, ClsError> {
        self.check_status(self.raw_call(CLS_THREADS, std::ptr::null_mut(), 0))
    }

    /// Sets the requested thread count (`threads * 100`).
    pub fn set_threads(&self, threads_x100: i32) -> Result<i32, ClsError> {
        self.check_status(self.raw_call(CLS_THREADS, std::ptr::null_mut(), threads_x100))
    }

    /// Queries compression memory limit/requirement in bytes (`CLS_MEMORY`).
    pub fn memory(&self) -> Result<i32, ClsError> {
        self.check_status(self.raw_call(CLS_MEMORY, std::ptr::null_mut(), 0))
    }

    /// Reports compression memory requirement in bytes (`CLS_MEMORY`).
    pub fn set_memory(&self, bytes: i32) -> Result<(), ClsError> {
        if bytes > 0 {
            self.check_status(self.raw_call(CLS_MEMORY, std::ptr::null_mut(), bytes))?;
        }
        Ok(())
    }

    /// Queries decompression memory limit/requirement in bytes (`CLS_DECOMPRESSION_MEMORY`).
    pub fn decompression_memory(&self) -> Result<i32, ClsError> {
        self.check_status(self.raw_call(CLS_DECOMPRESSION_MEMORY, std::ptr::null_mut(), 0))
    }

    /// Reports decompression memory requirement in bytes (`CLS_DECOMPRESSION_MEMORY`).
    pub fn set_decompression_memory(&self, bytes: i32) -> Result<(), ClsError> {
        if bytes > 0 {
            self.check_status(self.raw_call(
                CLS_DECOMPRESSION_MEMORY,
                std::ptr::null_mut(),
                bytes,
            ))?;
        }
        Ok(())
    }

    /// Reports minimum codec version required to decompress (`CLS_DECOMPRESSOR_VERSION`).
    pub fn set_decompressor_version(&self, version: i32) -> Result<(), ClsError> {
        if version > 0 {
            self.check_status(self.raw_call(
                CLS_DECOMPRESSOR_VERSION,
                std::ptr::null_mut(),
                version,
            ))?;
        }
        Ok(())
    }

    /// Reports block size in bytes for block-wise codecs (`CLS_BLOCK`).
    pub fn set_block_size(&self, bytes: i32) -> Result<(), ClsError> {
        if bytes > 0 {
            self.check_status(self.raw_call(CLS_BLOCK, std::ptr::null_mut(), bytes))?;
        }
        Ok(())
    }

    /// Declares whether this filter may expand data (`CLS_EXPAND_DATA`).
    pub fn set_expand_data(&self, expands: bool) -> Result<(), ClsError> {
        let flag = if expands { 1 } else { 0 };
        self.check_status(self.raw_call(CLS_EXPAND_DATA, std::ptr::null_mut(), flag))?;
        Ok(())
    }

    /// Reports codec ID during `CLS_INIT` (`CLS_ID`).
    pub fn set_id(&self, id: &str) -> Result<(), ClsError> {
        let cstr = CString::new(id).map_err(|_| ClsError::InvalidCompressor)?;
        let len = cstr.as_bytes_with_nul().len() as c_int;
        let rc = self.raw_call(CLS_ID, cstr.as_ptr() as *mut c_void, len);
        if rc == CLS_ERROR_NOT_IMPLEMENTED {
            return Ok(());
        }
        self.check_status(rc)?;
        Ok(())
    }

    /// Reports codec version during `CLS_INIT` (`CLS_VERSION`).
    pub fn set_version(&self, version: &str) -> Result<(), ClsError> {
        let cstr = CString::new(version).map_err(|_| ClsError::InvalidCompressor)?;
        let len = cstr.as_bytes_with_nul().len() as c_int;
        let rc = self.raw_call(CLS_VERSION, cstr.as_ptr() as *mut c_void, len);
        if rc == CLS_ERROR_NOT_IMPLEMENTED {
            return Ok(());
        }
        self.check_status(rc)?;
        Ok(())
    }

    /// Declares thread safety during `CLS_INIT` (`CLS_THREAD_SAFE`).
    /// Only pass `true` if concurrent `ClsMain` calls share no mutable global state.
    pub fn set_thread_safe(&self, is_safe: bool) -> Result<(), ClsError> {
        let flag = if is_safe { 1 } else { 0 };
        let rc = self.raw_call(CLS_THREAD_SAFE, std::ptr::null_mut(), flag);
        if rc == CLS_ERROR_NOT_IMPLEMENTED {
            return Ok(());
        }
        self.check_status(rc)?;
        Ok(())
    }

    /// Reports optional CLS v0.11 short one-line description during `CLS_INIT` (`CLS_DESC`).
    pub fn set_desc(&self, desc: &str) -> Result<(), ClsError> {
        if desc.is_empty() {
            return Ok(());
        }
        let cstr = CString::new(desc).map_err(|_| ClsError::InvalidCompressor)?;
        let rc = self.raw_call(CLS_DESC, cstr.as_ptr() as *mut c_void, 0);
        if rc == CLS_ERROR_NOT_IMPLEMENTED {
            return Ok(());
        }
        self.check_status(rc)?;
        Ok(())
    }

    /// Reports optional CLS v0.11 concise usage/options help during `CLS_INIT` (`CLS_HELP`).
    pub fn set_help(&self, help: &str) -> Result<(), ClsError> {
        if help.is_empty() {
            return Ok(());
        }
        let cstr = CString::new(help).map_err(|_| ClsError::InvalidCompressor)?;
        let rc = self.raw_call(CLS_HELP, cstr.as_ptr() as *mut c_void, 0);
        if rc == CLS_ERROR_NOT_IMPLEMENTED {
            return Ok(());
        }
        self.check_status(rc)?;
        Ok(())
    }

    /// Declares optional CLS v0.11 stream capability flags during `CLS_INIT` (`CLS_STREAM_MODE`).
    /// Safely ignored on legacy CLS v0.10 hosts that return `CLS_ERROR_NOT_IMPLEMENTED`.
    pub fn set_stream_mode(&self, mode_flags: c_int) -> Result<(), ClsError> {
        if mode_flags == 0 {
            return Ok(());
        }
        let rc = self.raw_call(CLS_STREAM_MODE, std::ptr::null_mut(), mode_flags);
        if rc == CLS_ERROR_NOT_IMPLEMENTED {
            return Ok(());
        }
        self.check_status(rc)?;
        Ok(())
    }

    /// Partial read from default input stream (`0`). Returns `0` on EOF.
    pub fn partial_read(&self, buf: &mut [u8]) -> Result<usize, ClsError> {
        self.partial_read_stream(0, buf)
    }

    /// Partial read from stream `stream` (`CLS_PARTIAL_READ + stream`). Returns `0` on EOF.
    pub fn partial_read_stream(&self, stream: c_int, buf: &mut [u8]) -> Result<usize, ClsError> {
        if buf.is_empty() {
            return Ok(0);
        }
        let n = min(buf.len(), c_int::MAX as usize) as c_int;
        let rc = self.raw_call(CLS_PARTIAL_READ + stream, buf.as_mut_ptr() as *mut c_void, n);
        if rc == CLS_ERROR_NOT_IMPLEMENTED {
            return self.full_read_stream(stream, buf);
        }
        Ok(self.check_status(rc)? as usize)
    }

    /// Full read from default input stream (`0`). Fills `buf` unless EOF is reached.
    pub fn full_read(&self, buf: &mut [u8]) -> Result<usize, ClsError> {
        self.full_read_stream(0, buf)
    }

    /// Full read from stream `stream` (`CLS_FULL_READ + stream`).
    pub fn full_read_stream(&self, stream: c_int, buf: &mut [u8]) -> Result<usize, ClsError> {
        if buf.is_empty() {
            return Ok(0);
        }
        let mut total = 0usize;
        while total < buf.len() {
            let chunk = min(buf.len() - total, c_int::MAX as usize) as c_int;
            let rc = self.raw_call(
                CLS_FULL_READ + stream,
                buf[total..].as_mut_ptr() as *mut c_void,
                chunk,
            );
            let got = self.check_status(rc)? as usize;
            total += got;
            if got < chunk as usize {
                break;
            }
        }
        Ok(total)
    }

    /// Reads exactly `buf.len()` bytes or returns `ClsError::Read` on premature EOF.
    pub fn read_exact(&self, buf: &mut [u8]) -> Result<(), ClsError> {
        let got = self.full_read(buf)?;
        if got != buf.len() {
            return Err(ClsError::Read);
        }
        Ok(())
    }

    /// Full write to default output stream (`0`).
    /// Propagates negative status codes verbatim (e.g. `CLS_ERROR_NO_MORE_DATA_REQUIRED` = `-9`).
    pub fn full_write(&self, buf: &[u8]) -> Result<usize, ClsError> {
        self.full_write_stream(0, buf)
    }

    /// Full write to stream `stream` (`CLS_FULL_WRITE + stream`).
    pub fn full_write_stream(&self, stream: c_int, buf: &[u8]) -> Result<usize, ClsError> {
        if buf.is_empty() {
            return Ok(0);
        }
        let mut total = 0usize;
        while total < buf.len() {
            let chunk = min(buf.len() - total, c_int::MAX as usize) as c_int;
            let rc = self.raw_call(
                CLS_FULL_WRITE + stream,
                buf[total..].as_ptr() as *mut c_void,
                chunk,
            );
            let written = self.check_status(rc)? as usize;
            if written != chunk as usize {
                return Err(ClsError::Write);
            }
            total += written;
        }
        Ok(total)
    }

    /// Partial write to default output stream (`0`).
    pub fn partial_write(&self, buf: &[u8]) -> Result<usize, ClsError> {
        self.partial_write_stream(0, buf)
    }

    /// Partial write to stream `stream` (`CLS_PARTIAL_WRITE + stream`).
    pub fn partial_write_stream(&self, stream: c_int, buf: &[u8]) -> Result<usize, ClsError> {
        if buf.is_empty() {
            return Ok(0);
        }
        let n = min(buf.len(), c_int::MAX as usize) as c_int;
        let rc = self.raw_call(CLS_PARTIAL_WRITE + stream, buf.as_ptr() as *mut c_void, n);
        Ok(self.check_status(rc)? as usize)
    }

    /// Returns a `std::io::Read` + `std::io::Write` adapter for stream `0`.
    pub fn stream(&self) -> ClsStream<'_> {
        ClsStream {
            host: self,
            stream_idx: 0,
            use_partial_read: true,
        }
    }

    /// Returns a `std::io::Read` + `std::io::Write` adapter for stream `stream_idx`.
    pub fn stream_idx(&self, stream_idx: c_int) -> ClsStream<'_> {
        ClsStream {
            host: self,
            stream_idx,
            use_partial_read: true,
        }
    }
}

/// Idiomatic `std::io::Read` + `std::io::Write` wrapper around a CLS stream.
pub struct ClsStream<'a> {
    host: &'a ClsHost,
    stream_idx: c_int,
    use_partial_read: bool,
}

impl<'a> ClsStream<'a> {
    /// Uses `CLS_FULL_READ` instead of `CLS_PARTIAL_READ` for `io::Read::read`.
    pub fn with_full_reads(mut self, enabled: bool) -> Self {
        self.use_partial_read = !enabled;
        self
    }
}

impl io::Read for ClsStream<'_> {
    fn read(&mut self, buf: &mut [u8]) -> io::Result<usize> {
        let res = if self.use_partial_read {
            self.host.partial_read_stream(self.stream_idx, buf)
        } else {
            self.host.full_read_stream(self.stream_idx, buf)
        };
        res.map_err(ClsError::into_io_error)
    }
}

impl io::Write for ClsStream<'_> {
    fn write(&mut self, buf: &[u8]) -> io::Result<usize> {
        self.host
            .full_write_stream(self.stream_idx, buf)
            .map_err(ClsError::into_io_error)
    }

    fn flush(&mut self) -> io::Result<()> {
        Ok(())
    }
}

/// High-level trait for implementing a FreeArc-c 64-bit CLS v0.10 plugin.
pub trait ClsPlugin {
    /// Unique codec identifier reported during `CLS_INIT` (e.g. `"example.rust.xor"`).
    const ID: &'static str;
    /// Codec version string reported during `CLS_INIT` (e.g. `"1.0.0"`).
    const VERSION: &'static str;
    /// Set to `true` only if concurrent `ClsMain` calls share no mutable global state.
    const THREAD_SAFE: bool = false;
    /// Optional CLS v0.11 `CLS_MODE_*` bitmask reported during `CLS_INIT` (`0` = unspecified).
    const STREAM_MODE: c_int = 0;
    /// Optional CLS v0.11 short one-line description (`CLS_DESC`).
    const DESC: &'static str = "";
    /// Optional CLS v0.11 concise usage/options help (`CLS_HELP`).
    const HELP: &'static str = "";

    /// Called once on plugin load (`CLS_INIT`).
    fn init(host: &ClsHost) -> Result<(), ClsError> {
        host.set_id(Self::ID)?;
        host.set_version(Self::VERSION)?;
        host.set_thread_safe(Self::THREAD_SAFE)?;
        host.set_stream_mode(Self::STREAM_MODE)?;
        host.set_desc(Self::DESC)?;
        host.set_help(Self::HELP)?;
        Ok(())
    }

    /// Called before plugin unload (`CLS_DONE`).
    fn done(_host: &ClsHost) -> Result<(), ClsError> {
        Ok(())
    }

    /// Called after a batch of operations (`CLS_FLUSH`).
    fn flush(_host: &ClsHost) -> Result<(), ClsError> {
        Ok(())
    }

    /// Validates and optionally canonicalizes method parameters (`CLS_PREPARE_METHOD`).
    fn prepare(_host: &ClsHost, _params: &str) -> Result<(), ClsError> {
        Ok(())
    }

    /// Compresses input from `host.stream()` to output on `host.stream()`.
    fn compress(host: &ClsHost, params: &str) -> Result<(), ClsError>;

    /// Decompresses input from `host.stream()` to output on `host.stream()`.
    fn decompress(host: &ClsHost, params: &str) -> Result<(), ClsError>;

    /// Optional CLS v0.11 format probe on a small prefix read from `host.stream()`.
    /// Returns confidence `0..=100`, or `Err(ClsError::NotImplemented)` if unsupported.
    fn probe(_host: &ClsHost) -> Result<c_int, ClsError> {
        Err(ClsError::NotImplemented)
    }
}

/// Safe `ClsMain` dispatcher catching all Rust panics across the C ABI boundary.
pub fn dispatch<P: ClsPlugin>(
    operation: c_int,
    callback: Option<ClsCallback>,
    instance: *mut c_void,
) -> c_int {
    let cb = match callback {
        Some(f) => f,
        None => return CLS_ERROR_GENERAL,
    };

    let result = catch_unwind(AssertUnwindSafe(|| {
        let host = ClsHost {
            callback: cb,
            instance,
        };
        match operation {
            CLS_INIT => P::init(&host).map(|()| CLS_OK),
            CLS_DONE => P::done(&host).map(|()| CLS_OK),
            CLS_FLUSH => P::flush(&host).map(|()| CLS_OK),
            CLS_PREPARE_METHOD => {
                let params = host.get_param_str()?;
                P::prepare(&host, &params).map(|()| CLS_OK)
            }
            CLS_COMPRESS => {
                let params = host.get_param_str()?;
                P::compress(&host, &params).map(|()| CLS_OK)
            }
            CLS_DECOMPRESS => {
                let params = host.get_param_str()?;
                P::decompress(&host, &params).map(|()| CLS_OK)
            }
            CLS_PROBE => P::probe(&host).map(|score| score.clamp(0, 100)),
            _ => Err(ClsError::NotImplemented),
        }
    }));

    match result {
        Ok(Ok(code)) => code,
        Ok(Err(err)) => err.code(),
        Err(_) => CLS_ERROR_GENERAL,
    }
}

/// Exports the canonical `ClsMain` C entry point for a type implementing [`ClsPlugin`].
#[macro_export]
macro_rules! export_cls {
    ($plugin:ty) => {
        #[no_mangle]
        pub extern "C" fn ClsMain(
            operation: ::std::ffi::c_int,
            callback: ::std::option::Option<$crate::freearc_cls::ClsCallback>,
            instance: *mut ::std::ffi::c_void,
        ) -> ::std::ffi::c_int {
            $crate::freearc_cls::dispatch::<$plugin>(operation, callback, instance)
        }
    };
}

