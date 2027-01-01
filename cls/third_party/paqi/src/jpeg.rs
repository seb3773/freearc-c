//! Baseline-JPEG coefficient transcoder.
//!
//! Instead of decoding a JPEG to pixels, this module parses the frame and
//! Huffman-coded scan, extracts the quantised DCT coefficients, entropy-codes
//! them with a dedicated context model, and stores everything needed to rebuild
//! the *exact* original JPEG bitstream. Progressive or otherwise unsupported
//! files fall back to an exact byte-for-byte passthrough container.

#[cfg(feature = "decoder")]
use crate::arith::Decoder;
#[cfg(feature = "encoder")]
use crate::arith::Encoder;
use crate::codec::crc32_bytes;
use crate::counter::CounterTable;

const MAGIC: &[u8; 4] = b"PAQJ";
const VERSION: u8 = 1;
const MODEL_VERSION: u8 = 3;
const HEADER_LEN: usize = 36;
const MAX_E: u32 = 12;
/// Safety limit for coefficient-plane allocation (4.2 M blocks ≈ 536 MB).
const MAX_BLOCKS: usize = 1 << 22;

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
#[repr(u8)]
pub enum JpegMode {
    Coefficients = 0,
    Raw = 1,
}

#[cfg(feature = "decoder")]
impl JpegMode {
    fn from_u8(v: u8) -> Result<Self, String> {
        match v {
            0 => Ok(JpegMode::Coefficients),
            1 => Ok(JpegMode::Raw),
            _ => Err(format!("invalid JPEG container mode {v}")),
        }
    }
}

#[derive(Clone, Debug)]
pub struct JpegInfo {
    pub width: u32,
    pub height: u32,
    pub components: u8,
    pub precision: u8,
    pub restart_interval: u16,
    pub mode: JpegMode,
    pub original_size: usize,
}

#[derive(Clone, Debug)]
#[cfg(feature = "encoder")]
pub struct TranscodeOutcome {
    pub bytes: Vec<u8>,
    pub mode: JpegMode,
    pub note: String,
}

pub fn is_jpeg(data: &[u8]) -> bool {
    data.len() >= 2 && data[0] == 0xFF && data[1] == 0xD8
}

pub fn is_container(data: &[u8]) -> bool {
    data.len() >= HEADER_LEN && &data[0..4] == MAGIC
}

#[derive(Clone, Debug)]
struct Frame {
    precision: u8,
    width: usize,
    height: usize,
    comps: Vec<Comp>,
}

#[derive(Clone, Debug)]
struct Comp {
    id: u8,
    h: usize,
    v: usize,
    tq: usize,
}

#[derive(Clone, Debug)]
struct ScanComp {
    ci: usize,
    td: usize,
    ta: usize,
}

#[derive(Clone)]
struct HuffTable {
    codes: [u16; 256],
    sizes: [u8; 256],
    symbols: Vec<u8>,
    mincode: [i32; 17],
    maxcode: [i32; 17],
    valptr: [usize; 17],
}

struct JpegFile {
    frame: Frame,
    dc_huff: Vec<Option<HuffTable>>,
    ac_huff: Vec<Option<HuffTable>>,
    restart_interval: u16,
    scan_comps: Vec<ScanComp>,
    scan_offset: usize,
    prefix: Vec<u8>,
    suffix: Vec<u8>,
    scan: Vec<u8>,
    mcux: usize,
    mcuy: usize,
    qclass: Vec<[u8; 64]>,
}

#[derive(Clone)]
struct Plane {
    bw: usize,
    data: Vec<i16>,
}

impl Plane {
    fn new(bw: usize, bh: usize) -> Self {
        Self {
            bw,
            data: vec![0i16; bw * bh * 64],
        }
    }

    #[inline]
    fn block(&self, bx: usize, by: usize) -> &[i16] {
        let i = (by * self.bw + bx) * 64;
        &self.data[i..i + 64]
    }

    #[inline]
    fn store(&mut self, bx: usize, by: usize, block: &[i16; 64]) {
        let i = (by * self.bw + bx) * 64;
        self.data[i..i + 64].copy_from_slice(block);
    }
}

struct Coeffs {
    planes: Vec<Plane>,
}

#[inline]
fn be16(b: &[u8], i: usize) -> u16 {
    ((b[i] as u16) << 8) | b[i + 1] as u16
}

fn bit_length(v: u32) -> u32 {
    if v == 0 {
        0
    } else {
        32 - v.leading_zeros()
    }
}

fn quant_class(q: u16) -> u8 {
    let q = (q as u32).max(1);
    (31 - q.leading_zeros()).min(7) as u8
}

fn build_huff(counts: &[u8; 16], symbols: &[u8]) -> Result<HuffTable, String> {
    let total: usize = counts.iter().map(|&c| c as usize).sum();
    if total == 0 || total > 256 || symbols.len() < total {
        return Err("invalid Huffman table".into());
    }
    let mut huffcode = Vec::with_capacity(total);
    let mut huffsize = Vec::with_capacity(total);
    let mut code = 0u32;
    for l in 1..=16usize {
        for _ in 0..counts[l - 1] {
            if code >= (1u32 << l) {
                return Err("oversubscribed Huffman table".into());
            }
            huffcode.push(code as u16);
            huffsize.push(l as u8);
            code += 1;
        }
        code <<= 1;
    }
    if code > (1 << 17) {
        return Err("Huffman table too long".into());
    }
    let mut codes = [0u16; 256];
    let mut sizes = [0u8; 256];
    for k in 0..total {
        let sym = symbols[k] as usize;
        codes[sym] = huffcode[k];
        sizes[sym] = huffsize[k];
    }
    let mut mincode = [0i32; 17];
    let mut maxcode = [-1i32; 17];
    let mut valptr = [0usize; 17];
    let mut p = 0usize;
    for l in 1..=16usize {
        let n = counts[l - 1] as usize;
        if n > 0 {
            valptr[l] = p;
            mincode[l] = huffcode[p] as i32;
            maxcode[l] = huffcode[p + n - 1] as i32;
            p += n;
        }
    }
    Ok(HuffTable {
        codes,
        sizes,
        symbols: symbols[..total].to_vec(),
        mincode,
        maxcode,
        valptr,
    })
}

fn parse_structure(data: &[u8]) -> Result<JpegFile, String> {
    if data.len() < 4 || data[0] != 0xFF || data[1] != 0xD8 {
        return Err("not a JPEG file".into());
    }
    let mut frame: Option<Frame> = None;
    let mut quant: Vec<Option<[u16; 64]>> = (0..4).map(|_| None).collect();
    let mut dc_huff: Vec<Option<HuffTable>> = (0..4).map(|_| None).collect();
    let mut ac_huff: Vec<Option<HuffTable>> = (0..4).map(|_| None).collect();
    let mut restart_interval = 0u16;
    let mut pos = 2usize;

    while pos + 1 < data.len() {
        if data[pos] != 0xFF {
            return Err("expected a JPEG marker".into());
        }
        while pos < data.len() && data[pos] == 0xFF {
            pos += 1;
        }
        if pos >= data.len() {
            return Err("truncated JPEG marker".into());
        }
        let marker = data[pos];
        pos += 1;
        if marker == 0xD9 {
            return Err("JPEG has no scan".into());
        }
        if marker == 0xD8 {
            return Err("unexpected SOI".into());
        }
        if (0xD0..=0xD7).contains(&marker) || marker == 0x01 {
            continue;
        }
        if pos + 2 > data.len() {
            return Err("truncated JPEG segment".into());
        }
        let seg_len = be16(data, pos) as usize;
        if seg_len < 2 || pos + seg_len > data.len() {
            return Err("invalid JPEG segment length".into());
        }
        let seg = &data[pos + 2..pos + seg_len];
        match marker {
            0xC0..=0xC2 => {
                if marker == 0xC2 {
                    return Err("progressive JPEG is not supported".into());
                }
                if frame.is_some() {
                    return Err("multiple frame headers".into());
                }
                if seg.len() < 6 {
                    return Err("truncated SOF".into());
                }
                let precision = seg[0];
                let height = be16(seg, 1) as usize;
                let width = be16(seg, 3) as usize;
                let n = seg[5] as usize;
                if precision != 8 {
                    return Err("only 8-bit JPEG is supported".into());
                }
                if width == 0 || height == 0 || n == 0 || n > 4 {
                    return Err("unsupported JPEG frame".into());
                }
                if seg.len() < 6 + 3 * n {
                    return Err("truncated SOF components".into());
                }
                let mut comps = Vec::with_capacity(n);
                for i in 0..n {
                    let id = seg[6 + 3 * i];
                    let hv = seg[7 + 3 * i];
                    let tq = seg[8 + 3 * i] as usize;
                    let h = (hv >> 4) as usize;
                    let v = (hv & 15) as usize;
                    if h == 0 || v == 0 || h > 4 || v > 4 || tq >= 4 {
                        return Err("unsupported JPEG sampling".into());
                    }
                    comps.push(Comp { id, h, v, tq });
                }
                frame = Some(Frame {
                    precision,
                    width,
                    height,
                    comps,
                });
            }
            0xC3 | 0xC5 | 0xC6 | 0xC7 | 0xC9 | 0xCA | 0xCB | 0xCD | 0xCE | 0xCF => {
                return Err("unsupported JPEG coding process".into());
            }
            0xC4 => {
                let mut p = 0usize;
                while p < seg.len() {
                    if p + 17 > seg.len() {
                        return Err("truncated DHT".into());
                    }
                    let tc = seg[p] >> 4;
                    let th = (seg[p] & 15) as usize;
                    if th >= 4 || tc > 1 {
                        return Err("invalid DHT".into());
                    }
                    let mut counts = [0u8; 16];
                    counts.copy_from_slice(&seg[p + 1..p + 17]);
                    let total: usize = counts.iter().map(|&c| c as usize).sum();
                    p += 17;
                    if total == 0 || p + total > seg.len() {
                        return Err("truncated DHT".into());
                    }
                    let table = build_huff(&counts, &seg[p..p + total])?;
                    p += total;
                    if tc == 0 {
                        dc_huff[th] = Some(table);
                    } else {
                        ac_huff[th] = Some(table);
                    }
                }
            }
            0xDB => {
                let mut p = 0usize;
                while p < seg.len() {
                    let pq = seg[p] >> 4;
                    let tq = (seg[p] & 15) as usize;
                    p += 1;
                    if tq >= 4 || pq > 1 {
                        return Err("invalid DQT".into());
                    }
                    let need = if pq == 0 { 64 } else { 128 };
                    if p + need > seg.len() {
                        return Err("truncated DQT".into());
                    }
                    let mut vals = [0u16; 64];
                    for k in 0..64 {
                        vals[k] = if pq == 0 {
                            seg[p + k] as u16
                        } else {
                            be16(seg, p + 2 * k)
                        };
                    }
                    p += need;
                    quant[tq] = Some(vals);
                }
            }
            0xDD => {
                if seg.len() < 2 {
                    return Err("truncated DRI".into());
                }
                restart_interval = be16(seg, 0);
            }
            0xDA => {
                let Some(frame) = frame.take() else {
                    return Err("scan before frame header".into());
                };
                if seg.is_empty() {
                    return Err("truncated SOS".into());
                }
                let ns = seg[0] as usize;
                if ns != frame.comps.len() || ns == 0 || seg.len() < 1 + 2 * ns + 3 {
                    return Err("unsupported non-interleaved JPEG scan".into());
                }
                if seg[1 + 2 * ns] != 0 || seg[2 + 2 * ns] != 63 || seg[3 + 2 * ns] != 0 {
                    return Err("unsupported JPEG scan parameters".into());
                }
                let mut scan_comps = Vec::with_capacity(ns);
                for i in 0..ns {
                    let cs = seg[1 + 2 * i];
                    let t = seg[2 + 2 * i];
                    let ci = frame
                        .comps
                        .iter()
                        .position(|c| c.id == cs)
                        .ok_or_else(|| "scan component not in frame".to_string())?;
                    scan_comps.push(ScanComp {
                        ci,
                        td: (t >> 4) as usize,
                        ta: (t & 15) as usize,
                    });
                }
                for sc in &scan_comps {
                    if sc.td >= 4 || sc.ta >= 4 {
                        return Err("invalid Huffman table selector".into());
                    }
                    if dc_huff[sc.td].is_none() || ac_huff[sc.ta].is_none() {
                        return Err("missing Huffman table".into());
                    }
                }
                for comp in &frame.comps {
                    if quant[comp.tq].is_none() {
                        return Err("missing quantisation table".into());
                    }
                }
                let hmax = frame.comps.iter().map(|c| c.h).max().unwrap_or(1);
                let vmax = frame.comps.iter().map(|c| c.v).max().unwrap_or(1);
                let mcux = frame.width.div_ceil(8 * hmax);
                let mcuy = frame.height.div_ceil(8 * vmax);
                let mut qclass = Vec::with_capacity(frame.comps.len());
                for comp in &frame.comps {
                    let q = quant[comp.tq].as_ref().unwrap();
                    let mut arr = [0u8; 64];
                    for k in 0..64 {
                        arr[k] = quant_class(q[k]);
                    }
                    qclass.push(arr);
                }
                return Ok(JpegFile {
                    frame,
                    dc_huff,
                    ac_huff,
                    restart_interval,
                    scan_comps,
                    scan_offset: pos + seg_len,
                    prefix: Vec::new(),
                    suffix: Vec::new(),
                    scan: Vec::new(),
                    mcux,
                    mcuy,
                    qclass,
                });
            }
            _ => {}
        }
        pos += seg_len;
    }
    Err("JPEG ended before a scan".into())
}

fn block_count(file: &JpegFile) -> usize {
    file.frame
        .comps
        .iter()
        .map(|c| file.mcux * c.h * file.mcuy * c.v)
        .sum()
}

#[cfg(feature = "encoder")]
fn find_scan_end(data: &[u8], start: usize) -> Result<usize, String> {
    let mut i = start;
    while i + 1 < data.len() {
        if data[i] == 0xFF {
            let n = data[i + 1];
            if n == 0x00 || (0xD0..=0xD7).contains(&n) {
                i += 2;
                continue;
            }
            return Ok(i);
        }
        i += 1;
    }
    Err("entropy-coded scan is not terminated".into())
}

#[cfg(feature = "encoder")]
struct BitReader<'a> {
    data: &'a [u8],
    pos: usize,
    buf: u32,
    n: u8,
}

#[cfg(feature = "encoder")]
impl<'a> BitReader<'a> {
    fn new(data: &'a [u8]) -> Self {
        Self {
            data,
            pos: 0,
            buf: 0,
            n: 0,
        }
    }

    fn read_byte(&mut self) -> Result<u8, String> {
        if self.pos >= self.data.len() {
            return Err("truncated JPEG scan".into());
        }
        let b = self.data[self.pos];
        self.pos += 1;
        if b == 0xFF {
            if self.pos >= self.data.len() {
                return Err("truncated JPEG scan".into());
            }
            let n = self.data[self.pos];
            self.pos += 1;
            if n == 0x00 {
                Ok(0xFF)
            } else {
                Err("unexpected marker in entropy-coded data".into())
            }
        } else {
            Ok(b)
        }
    }

    #[inline]
    fn read_bit(&mut self) -> Result<u32, String> {
        if self.n == 0 {
            self.buf = self.read_byte()? as u32;
            self.n = 8;
        }
        self.n -= 1;
        Ok((self.buf >> self.n) & 1)
    }

    fn read_bits(&mut self, count: u32) -> Result<u32, String> {
        let mut v = 0u32;
        for _ in 0..count {
            v = (v << 1) | self.read_bit()?;
        }
        Ok(v)
    }

    fn align(&mut self) {
        self.n = 0;
    }

    fn restart(&mut self, expected: u8) -> Result<(), String> {
        self.align();
        while self.pos + 1 < self.data.len() {
            if self.data[self.pos] != 0xFF {
                return Err("expected a restart marker".into());
            }
            let code = self.data[self.pos + 1];
            if code == 0xFF {
                self.pos += 1;
                continue;
            }
            if code == 0xD0 + expected {
                self.pos += 2;
                return Ok(());
            }
            return Err("wrong restart marker".into());
        }
        Err("missing restart marker".into())
    }
}

struct BitWriter {
    out: Vec<u8>,
    buf: u32,
    n: u8,
}

impl BitWriter {
    fn new() -> Self {
        Self {
            out: Vec::new(),
            buf: 0,
            n: 0,
        }
    }

    #[inline]
    fn push_bit(&mut self, bit: u32) {
        self.buf = (self.buf << 1) | (bit & 1);
        self.n += 1;
        if self.n == 8 {
            let b = (self.buf & 0xFF) as u8;
            self.out.push(b);
            if b == 0xFF {
                self.out.push(0);
            }
            self.buf = 0;
            self.n = 0;
        }
    }

    fn write_bits(&mut self, value: u32, count: u32) {
        for i in (0..count).rev() {
            self.push_bit((value >> i) & 1);
        }
    }

    fn pad_ones(&mut self) {
        while self.n != 0 {
            self.push_bit(1);
        }
    }

    fn restart(&mut self, index: u8) {
        self.pad_ones();
        self.out.push(0xFF);
        self.out.push(0xD0 + index);
    }

    fn finish(mut self) -> Vec<u8> {
        self.pad_ones();
        self.out
    }

    fn symbol(&mut self, table: &HuffTable, symbol: u8) -> Result<(), String> {
        let size = table.sizes[symbol as usize] as u32;
        if size == 0 {
            return Err(format!("symbol {symbol} is not in the Huffman table"));
        }
        self.write_bits(table.codes[symbol as usize] as u32, size);
        Ok(())
    }
}

#[cfg(feature = "encoder")]
fn decode_symbol(br: &mut BitReader, table: &HuffTable) -> Result<u8, String> {
    let mut code = 0i32;
    for l in 1..=16usize {
        code = (code << 1) | br.read_bit()? as i32;
        if table.maxcode[l] >= 0 && code <= table.maxcode[l] {
            let idx = table.valptr[l] + (code - table.mincode[l]) as usize;
            return table
                .symbols
                .get(idx)
                .copied()
                .ok_or_else(|| "bad Huffman symbol".to_string());
        }
    }
    Err("invalid Huffman code".into())
}

#[cfg(feature = "encoder")]
fn extend(v: u32, s: u32) -> i32 {
    if s == 0 {
        return 0;
    }
    let v = v as i32;
    if v < (1 << (s - 1)) {
        v - (1 << s) + 1
    } else {
        v
    }
}

#[cfg(feature = "encoder")]
fn decode_jpeg_coeffs(file: &JpegFile) -> Result<Coeffs, String> {
    let ncomp = file.frame.comps.len();
    let mut planes = Vec::with_capacity(ncomp);
    for comp in &file.frame.comps {
        planes.push(Plane::new(file.mcux * comp.h, file.mcuy * comp.v));
    }
    let mut br = BitReader::new(&file.scan);
    let mut prev_dc = vec![0i32; ncomp];
    let mut restart = 0u8;
    let interval = file.restart_interval as usize;
    let mut mcu = 0usize;
    for my in 0..file.mcuy {
        for mx in 0..file.mcux {
            if interval > 0 && mcu > 0 && mcu.is_multiple_of(interval) {
                br.restart(restart)?;
                restart = (restart + 1) & 7;
                prev_dc.fill(0);
            }
            for sc in &file.scan_comps {
                let comp = &file.frame.comps[sc.ci];
                let dc_table = file.dc_huff[sc.td].as_ref().unwrap();
                let ac_table = file.ac_huff[sc.ta].as_ref().unwrap();
                for by in 0..comp.v {
                    for bx in 0..comp.h {
                        let block =
                            decode_jpeg_block(&mut br, dc_table, ac_table, &mut prev_dc[sc.ci])?;
                        planes[sc.ci].store(mx * comp.h + bx, my * comp.v + by, &block);
                    }
                }
            }
            mcu += 1;
        }
    }
    Ok(Coeffs { planes })
}

#[cfg(feature = "encoder")]
fn decode_jpeg_block(
    br: &mut BitReader,
    dc_table: &HuffTable,
    ac_table: &HuffTable,
    prev_dc: &mut i32,
) -> Result<[i16; 64], String> {
    let mut c = [0i16; 64];
    let s = decode_symbol(br, dc_table)? as u32;
    if s > 11 {
        return Err("invalid DC category".into());
    }
    let diff = extend(br.read_bits(s)?, s);
    let dc = *prev_dc + diff;
    if dc < i16::MIN as i32 || dc > i16::MAX as i32 {
        return Err("DC coefficient out of range".into());
    }
    *prev_dc = dc;
    c[0] = dc as i16;

    let mut k = 1usize;
    while k < 64 {
        let rs = decode_symbol(br, ac_table)?;
        let r = (rs >> 4) as usize;
        let s = (rs & 15) as u32;
        if s == 0 {
            if r == 15 {
                k += 16;
                if k > 64 {
                    return Err("AC run past end of block".into());
                }
                continue;
            }
            break;
        }
        if s > 10 {
            return Err("invalid AC category".into());
        }
        k += r;
        if k >= 64 {
            return Err("AC run past end of block".into());
        }
        let v = extend(br.read_bits(s)?, s);
        if v < i16::MIN as i32 || v > i16::MAX as i32 {
            return Err("AC coefficient out of range".into());
        }
        c[k] = v as i16;
        k += 1;
    }
    Ok(c)
}

fn encode_jpeg_scan(file: &JpegFile, coeffs: &Coeffs) -> Result<Vec<u8>, String> {
    let ncomp = file.frame.comps.len();
    let mut bw = BitWriter::new();
    let mut prev_dc = vec![0i32; ncomp];
    let mut restart = 0u8;
    let interval = file.restart_interval as usize;
    let mut mcu = 0usize;
    for my in 0..file.mcuy {
        for mx in 0..file.mcux {
            if interval > 0 && mcu > 0 && mcu.is_multiple_of(interval) {
                bw.restart(restart);
                restart = (restart + 1) & 7;
                prev_dc.fill(0);
            }
            for sc in &file.scan_comps {
                let comp = &file.frame.comps[sc.ci];
                let dc_table = file.dc_huff[sc.td].as_ref().unwrap();
                let ac_table = file.ac_huff[sc.ta].as_ref().unwrap();
                for by in 0..comp.v {
                    for bx in 0..comp.h {
                        let c = coeffs.planes[sc.ci].block(mx * comp.h + bx, my * comp.v + by);
                        let diff = c[0] as i32 - prev_dc[sc.ci];
                        prev_dc[sc.ci] = c[0] as i32;
                        let s = bit_length(diff.unsigned_abs());
                        if s > 11 {
                            return Err("DC category too large to re-encode".into());
                        }
                        bw.symbol(dc_table, s as u8)?;
                        if s > 0 {
                            let v = if diff < 0 { diff + (1 << s) - 1 } else { diff };
                            bw.write_bits(v as u32, s);
                        }
                        let mut run = 0u32;
                        for &coef in &c[1..] {
                            let v = coef as i32;
                            if v == 0 {
                                run += 1;
                                continue;
                            }
                            while run >= 16 {
                                bw.symbol(ac_table, 0xF0)?;
                                run -= 16;
                            }
                            let s = bit_length(v.unsigned_abs());
                            if s > 10 {
                                return Err("AC category too large to re-encode".into());
                            }
                            bw.symbol(ac_table, ((run as u8) << 4) | s as u8)?;
                            let bits = if v < 0 { v + (1 << s) - 1 } else { v };
                            bw.write_bits(bits as u32, s);
                            run = 0;
                        }
                        if run > 0 {
                            bw.symbol(ac_table, 0x00)?;
                        }
                    }
                }
            }
            mcu += 1;
        }
    }
    Ok(bw.finish())
}

// ---------------------------------------------------------------------------
// Coefficient entropy model
// ---------------------------------------------------------------------------

#[inline]
fn h2(a: u32, b: u32) -> u32 {
    let mut x = a.wrapping_mul(0x9E37_79B1) ^ b.wrapping_mul(0x85EB_CA77);
    x ^= x >> 15;
    x = x.wrapping_mul(0x2545_F491);
    x ^ (x >> 13)
}

#[inline]
fn h3(a: u32, b: u32, c: u32) -> u32 {
    h2(h2(a, b), c)
}

struct CoeffModel {
    nz: CounterTable,
    eob: CounterTable,
    cat: CounterTable,
    mant: CounterTable,
    sign: CounterTable,
    dc_cat: CounterTable,
    dc_mant: CounterTable,
    dc_sign: CounterTable,
}

impl CoeffModel {
    fn new() -> Self {
        Self {
            nz: CounterTable::with_limit(21, 15),
            eob: CounterTable::with_limit(19, 15),
            cat: CounterTable::with_limit(21, 15),
            mant: CounterTable::with_limit(18, 15),
            sign: CounterTable::with_limit(16, 15),
            dc_cat: CounterTable::with_limit(18, 15),
            dc_mant: CounterTable::with_limit(14, 15),
            dc_sign: CounterTable::with_limit(12, 15),
        }
    }
}

#[inline]
#[cfg(feature = "encoder")]
fn code_bit(t: &mut CounterTable, idx: usize, bit: u32, enc: &mut Encoder) {
    let p = t.p(idx) as u32;
    enc.encode(bit, p);
    t.update(idx, bit);
}

#[inline]
#[cfg(feature = "decoder")]
fn decode_bit(t: &mut CounterTable, idx: usize, dec: &mut Decoder) -> u32 {
    let p = t.p(idx) as u32;
    let bit = dec.decode(p);
    t.update(idx, bit);
    bit
}

#[cfg(feature = "encoder")]
fn code_unary(t: &mut CounterTable, base: u32, e: u32, enc: &mut Encoder) {
    for j in 0..=MAX_E {
        let bit = (e > j) as u32;
        code_bit(t, h2(base, j) as usize, bit, enc);
        if bit == 0 {
            break;
        }
    }
}

#[cfg(feature = "decoder")]
fn decode_unary(t: &mut CounterTable, base: u32, dec: &mut Decoder) -> Result<u32, String> {
    for j in 0..=MAX_E {
        let bit = decode_bit(t, h2(base, j) as usize, dec);
        if bit == 0 {
            return Ok(j);
        }
    }
    Err("coefficient exponent too large".into())
}

#[cfg(feature = "encoder")]
fn code_mantissa(t: &mut CounterTable, base: u32, mag: u32, e: u32, enc: &mut Encoder) {
    for j in (0..e.saturating_sub(1)).rev() {
        let bit = (mag >> j) & 1;
        code_bit(t, h2(base, j) as usize, bit, enc);
    }
}

#[cfg(feature = "decoder")]
fn decode_mantissa(t: &mut CounterTable, base: u32, e: u32, dec: &mut Decoder) -> u32 {
    let mut mag = 1u32 << (e - 1);
    for j in (0..e.saturating_sub(1)).rev() {
        let bit = decode_bit(t, h2(base, j) as usize, dec);
        mag |= bit << j;
    }
    mag
}

#[inline]
fn coeff_sign(v: i16) -> u32 {
    if v == 0 {
        0
    } else if v < 0 {
        2
    } else {
        1
    }
}

#[allow(clippy::too_many_arguments)]
#[cfg(feature = "encoder")]
fn encode_coeff_block(
    model: &mut CoeffModel,
    enc: &mut Encoder,
    plane: &Plane,
    bx: usize,
    by: usize,
    qc: &[u8; 64],
    comp: u32,
    prev_dc: &mut i32,
    prev_cat: &mut u32,
) -> Result<(), String> {
    let c = plane.block(bx, by);
    let left = if bx > 0 {
        Some(plane.block(bx - 1, by))
    } else {
        None
    };
    let up = if by > 0 {
        Some(plane.block(bx, by - 1))
    } else {
        None
    };

    let ulb = if bx > 0 && by > 0 {
        Some(plane.block(bx - 1, by - 1))
    } else {
        None
    };
    let pred = match (left, up, ulb) {
        (Some(l), Some(u), Some(ul)) => {
            let (a, b, c) = (l[0] as i32, u[0] as i32, ul[0] as i32);
            if c >= a.max(b) {
                a.min(b)
            } else if c <= a.min(b) {
                a.max(b)
            } else {
                a + b - c
            }
        }
        (Some(l), Some(u), None) => (l[0] as i32 + u[0] as i32) >> 1,
        (Some(l), None, _) => l[0] as i32,
        (None, Some(u), _) => u[0] as i32,
        (None, None, _) => *prev_dc,
    };
    let diff = c[0] as i32 - pred;
    *prev_dc = c[0] as i32;
    let mag = diff.unsigned_abs();
    let e = bit_length(mag);
    if e > MAX_E {
        return Err("DC coefficient exponent too large".into());
    }
    let le = left.map_or(0, |b| bit_length(b[0].unsigned_abs() as u32));
    let ue = up.map_or(0, |b| bit_length(b[0].unsigned_abs() as u32));
    let base = h3(
        h2(comp * 8 + qc[0] as u32, (*prev_cat).min(MAX_E)),
        h2(le.min(MAX_E), ue.min(MAX_E)),
        0xDC_0001,
    );
    code_unary(&mut model.dc_cat, base, e, enc);
    if e > 0 {
        let sidx = h2(h2(comp * 16 + e, qc[0] as u32), le.min(MAX_E)) as usize;
        code_bit(&mut model.dc_sign, sidx, (diff < 0) as u32, enc);
        let mbase = h3(h2(comp * 16 + e, qc[0] as u32), le.min(MAX_E), 0x5A5A);
        code_mantissa(&mut model.dc_mant, mbase, mag, e, enc);
    }
    *prev_cat = e;

    let any = c[1..].iter().any(|&v| v != 0);
    let la = left.is_some_and(|b| b[1..].iter().any(|&v| v != 0));
    let ua = up.is_some_and(|b| b[1..].iter().any(|&v| v != 0));
    let abase = h3(
        h2(comp * 8 + qc[1] as u32, e),
        (la as u32) | ((ua as u32) << 1),
        0xAC_0001,
    );
    code_bit(&mut model.eob, abase as usize, any as u32, enc);
    if !any {
        return Ok(());
    }

    let mut run = 0u32;
    let mut prev_e = 0u32;
    for k in 1..64usize {
        let v = c[k] as i32;
        let nz = (v != 0) as u32;
        let lnz = left.is_some_and(|b| b[k] != 0);
        let unz = up.is_some_and(|b| b[k] != 0);
        let nctx = h2(
            h2(comp * 64 + k as u32, qc[k] as u32 * 16 + prev_e.min(MAX_E)),
            h2(run.min(3), (lnz as u32) | ((unz as u32) << 1)),
        );
        code_bit(&mut model.nz, nctx as usize, nz, enc);
        if nz == 0 {
            run += 1;
            continue;
        }
        let mag = v.unsigned_abs();
        let e2 = bit_length(mag);
        if e2 == 0 || e2 > MAX_E {
            return Err("AC coefficient exponent too large".into());
        }
        let cbase = h3(
            h2(comp * 64 + k as u32, qc[k] as u32),
            prev_e.min(MAX_E),
            0xCAFE,
        );
        code_unary(&mut model.cat, cbase, e2, enc);
        let sg = left.map_or(0, |b| coeff_sign(b[k])) | (up.map_or(0, |b| coeff_sign(b[k])) << 2);
        let sidx = h3(h2(comp * 64 + k as u32, e2), qc[k] as u32, sg) as usize;
        code_bit(&mut model.sign, sidx, (v < 0) as u32, enc);
        let mbase = h3(h2(comp * 64 + k as u32, e2), qc[k] as u32, 0xBEEF);
        code_mantissa(&mut model.mant, mbase, mag, e2, enc);
        prev_e = e2;
        run = 0;
        if k < 63 {
            let more = c[k + 1..].iter().any(|&v| v != 0);
            let lm = left.is_some_and(|b| b[k + 1..].iter().any(|&v| v != 0));
            let um = up.is_some_and(|b| b[k + 1..].iter().any(|&v| v != 0));
            let mctx = h3(
                h2(comp * 64 + k as u32, qc[k] as u32),
                h2(prev_e.min(MAX_E), (lm as u32) | ((um as u32) << 1)),
                0xE0B0,
            );
            code_bit(&mut model.eob, mctx as usize, more as u32, enc);
            if !more {
                break;
            }
        }
    }
    Ok(())
}

#[allow(clippy::too_many_arguments)]
#[cfg(feature = "decoder")]
fn decode_coeff_block(
    model: &mut CoeffModel,
    dec: &mut Decoder,
    plane: &Plane,
    bx: usize,
    by: usize,
    qc: &[u8; 64],
    comp: u32,
    prev_dc: &mut i32,
    prev_cat: &mut u32,
) -> Result<[i16; 64], String> {
    let mut c = [0i16; 64];
    let left = if bx > 0 {
        Some(plane.block(bx - 1, by))
    } else {
        None
    };
    let up = if by > 0 {
        Some(plane.block(bx, by - 1))
    } else {
        None
    };

    let le = left.map_or(0, |b| bit_length(b[0].unsigned_abs() as u32));
    let ue = up.map_or(0, |b| bit_length(b[0].unsigned_abs() as u32));
    let base = h3(
        h2(comp * 8 + qc[0] as u32, (*prev_cat).min(MAX_E)),
        h2(le.min(MAX_E), ue.min(MAX_E)),
        0xDC_0001,
    );
    let ulb = if bx > 0 && by > 0 {
        Some(plane.block(bx - 1, by - 1))
    } else {
        None
    };
    let pred = match (left, up, ulb) {
        (Some(l), Some(u), Some(ul)) => {
            let (a, b, c) = (l[0] as i32, u[0] as i32, ul[0] as i32);
            if c >= a.max(b) {
                a.min(b)
            } else if c <= a.min(b) {
                a.max(b)
            } else {
                a + b - c
            }
        }
        (Some(l), Some(u), None) => (l[0] as i32 + u[0] as i32) >> 1,
        (Some(l), None, _) => l[0] as i32,
        (None, Some(u), _) => u[0] as i32,
        (None, None, _) => *prev_dc,
    };
    let e = decode_unary(&mut model.dc_cat, base, dec)?;
    let diff = if e == 0 {
        0
    } else {
        let sidx = h2(h2(comp * 16 + e, qc[0] as u32), le.min(MAX_E)) as usize;
        let sign = decode_bit(&mut model.dc_sign, sidx, dec);
        let mbase = h3(h2(comp * 16 + e, qc[0] as u32), le.min(MAX_E), 0x5A5A);
        let mag = decode_mantissa(&mut model.dc_mant, mbase, e, dec);
        if sign != 0 {
            -(mag as i32)
        } else {
            mag as i32
        }
    };
    let dc = pred + diff;
    if dc < i16::MIN as i32 || dc > i16::MAX as i32 {
        return Err("DC coefficient out of range".into());
    }
    *prev_dc = dc;
    c[0] = dc as i16;
    *prev_cat = e;

    let la = left.is_some_and(|b| b[1..].iter().any(|&v| v != 0));
    let ua = up.is_some_and(|b| b[1..].iter().any(|&v| v != 0));
    let abase = h3(
        h2(comp * 8 + qc[1] as u32, e),
        (la as u32) | ((ua as u32) << 1),
        0xAC_0001,
    );
    let any = decode_bit(&mut model.eob, abase as usize, dec);
    if any == 0 {
        return Ok(c);
    }

    let mut run = 0u32;
    let mut prev_e = 0u32;
    for k in 1..64usize {
        let lnz = left.is_some_and(|b| b[k] != 0);
        let unz = up.is_some_and(|b| b[k] != 0);
        let nctx = h2(
            h2(comp * 64 + k as u32, qc[k] as u32 * 16 + prev_e.min(MAX_E)),
            h2(run.min(3), (lnz as u32) | ((unz as u32) << 1)),
        );
        let nz = decode_bit(&mut model.nz, nctx as usize, dec);
        if nz == 0 {
            run += 1;
            continue;
        }
        let cbase = h3(
            h2(comp * 64 + k as u32, qc[k] as u32),
            prev_e.min(MAX_E),
            0xCAFE,
        );
        let e2 = decode_unary(&mut model.cat, cbase, dec)?;
        if e2 == 0 || e2 > MAX_E {
            return Err("invalid AC coefficient exponent".into());
        }
        let sg = left.map_or(0, |b| coeff_sign(b[k])) | (up.map_or(0, |b| coeff_sign(b[k])) << 2);
        let sidx = h3(h2(comp * 64 + k as u32, e2), qc[k] as u32, sg) as usize;
        let sign = decode_bit(&mut model.sign, sidx, dec);
        let mbase = h3(h2(comp * 64 + k as u32, e2), qc[k] as u32, 0xBEEF);
        let mag = decode_mantissa(&mut model.mant, mbase, e2, dec);
        let v = if sign != 0 { -(mag as i32) } else { mag as i32 };
        if v < i16::MIN as i32 || v > i16::MAX as i32 {
            return Err("AC coefficient out of range".into());
        }
        c[k] = v as i16;
        prev_e = e2;
        run = 0;
        if k < 63 {
            let lm = left.is_some_and(|b| b[k + 1..].iter().any(|&v| v != 0));
            let um = up.is_some_and(|b| b[k + 1..].iter().any(|&v| v != 0));
            let mctx = h3(
                h2(comp * 64 + k as u32, qc[k] as u32),
                h2(prev_e.min(MAX_E), (lm as u32) | ((um as u32) << 1)),
                0xE0B0,
            );
            let more = decode_bit(&mut model.eob, mctx as usize, dec);
            if more == 0 {
                break;
            }
        }
    }
    Ok(c)
}

#[cfg(feature = "encoder")]
fn encode_coeffs_payload(file: &JpegFile, coeffs: &Coeffs) -> Result<Vec<u8>, String> {
    let mut enc = Encoder::new();
    let mut model = CoeffModel::new();
    let ncomp = file.frame.comps.len();
    let mut prev_dc = vec![0i32; ncomp];
    let mut prev_cat = vec![0u32; ncomp];
    let interval = file.restart_interval as usize;
    let mut mcu = 0usize;
    for my in 0..file.mcuy {
        for mx in 0..file.mcux {
            if interval > 0 && mcu > 0 && mcu.is_multiple_of(interval) {
                prev_dc.fill(0);
            }
            for sc in &file.scan_comps {
                let comp = &file.frame.comps[sc.ci];
                for by in 0..comp.v {
                    for bx in 0..comp.h {
                        encode_coeff_block(
                            &mut model,
                            &mut enc,
                            &coeffs.planes[sc.ci],
                            mx * comp.h + bx,
                            my * comp.v + by,
                            &file.qclass[sc.ci],
                            sc.ci as u32,
                            &mut prev_dc[sc.ci],
                            &mut prev_cat[sc.ci],
                        )?;
                    }
                }
            }
            mcu += 1;
        }
    }
    Ok(enc.finish())
}

#[cfg(feature = "decoder")]
fn decode_coeffs_payload(file: &JpegFile, payload: &[u8]) -> Result<Coeffs, String> {
    let mut dec = Decoder::new(payload);
    let mut model = CoeffModel::new();
    let ncomp = file.frame.comps.len();
    let mut planes = Vec::with_capacity(ncomp);
    for comp in &file.frame.comps {
        planes.push(Plane::new(file.mcux * comp.h, file.mcuy * comp.v));
    }
    let mut prev_dc = vec![0i32; ncomp];
    let mut prev_cat = vec![0u32; ncomp];
    let interval = file.restart_interval as usize;
    let mut mcu = 0usize;
    for my in 0..file.mcuy {
        for mx in 0..file.mcux {
            if interval > 0 && mcu > 0 && mcu.is_multiple_of(interval) {
                prev_dc.fill(0);
            }
            for sc in &file.scan_comps {
                let comp = &file.frame.comps[sc.ci];
                for by in 0..comp.v {
                    for bx in 0..comp.h {
                        let bx = mx * comp.h + bx;
                        let by = my * comp.v + by;
                        let block = decode_coeff_block(
                            &mut model,
                            &mut dec,
                            &planes[sc.ci],
                            bx,
                            by,
                            &file.qclass[sc.ci],
                            sc.ci as u32,
                            &mut prev_dc[sc.ci],
                            &mut prev_cat[sc.ci],
                        )?;
                        planes[sc.ci].store(bx, by, &block);
                    }
                }
            }
            mcu += 1;
        }
    }
    Ok(Coeffs { planes })
}

// ---------------------------------------------------------------------------
// Container
// ---------------------------------------------------------------------------

#[cfg(feature = "encoder")]
fn build_container(
    mode: JpegMode,
    frame: &Frame,
    restart_interval: u16,
    original: &[u8],
    prefix: &[u8],
    suffix: &[u8],
    payload: &[u8],
) -> Vec<u8> {
    let crc = crc32_bytes(original);
    let mut out = Vec::with_capacity(HEADER_LEN + prefix.len() + suffix.len() + payload.len());
    out.extend_from_slice(MAGIC);
    out.push(VERSION);
    out.push(mode as u8);
    out.push(frame.comps.len() as u8);
    out.push(frame.precision);
    out.extend_from_slice(&(frame.width as u32).to_le_bytes());
    out.extend_from_slice(&(frame.height as u32).to_le_bytes());
    out.extend_from_slice(&restart_interval.to_le_bytes());
    out.push(MODEL_VERSION);
    out.push(0);
    out.extend_from_slice(&(original.len() as u32).to_le_bytes());
    out.extend_from_slice(&crc.to_le_bytes());
    out.extend_from_slice(&(prefix.len() as u32).to_le_bytes());
    out.extend_from_slice(&(suffix.len() as u32).to_le_bytes());
    out.extend_from_slice(prefix);
    out.extend_from_slice(suffix);
    out.extend_from_slice(payload);
    out
}

#[cfg(feature = "decoder")]
struct ContainerHeader {
    mode: JpegMode,
    info: JpegInfo,
    original_size: usize,
    crc: u32,
    prefix_len: usize,
    suffix_len: usize,
}

#[cfg(feature = "decoder")]
fn parse_container(data: &[u8]) -> Result<ContainerHeader, String> {
    if data.len() < HEADER_LEN || &data[0..4] != MAGIC {
        return Err("not a PAQJ JPEG container".into());
    }
    if data[4] != VERSION {
        return Err(format!("unsupported JPEG container version {}", data[4]));
    }
    let mode = JpegMode::from_u8(data[5])?;
    if data[18] != MODEL_VERSION {
        return Err(format!(
            "unsupported JPEG coefficient-model version {}",
            data[18]
        ));
    }
    let components = data[6];
    let precision = data[7];
    let width = u32::from_le_bytes(data[8..12].try_into().unwrap());
    let height = u32::from_le_bytes(data[12..16].try_into().unwrap());
    let restart_interval = u16::from_le_bytes(data[16..18].try_into().unwrap());
    let original_size = u32::from_le_bytes(data[20..24].try_into().unwrap()) as usize;
    let crc = u32::from_le_bytes(data[24..28].try_into().unwrap());
    let prefix_len = u32::from_le_bytes(data[28..32].try_into().unwrap()) as usize;
    let suffix_len = u32::from_le_bytes(data[32..36].try_into().unwrap()) as usize;
    if original_size > (1usize << 31) || prefix_len > original_size || suffix_len > original_size {
        return Err("invalid JPEG container sizes".into());
    }
    if mode == JpegMode::Raw {
        if HEADER_LEN + original_size > data.len() || prefix_len != original_size || suffix_len != 0
        {
            return Err("truncated raw JPEG container".into());
        }
    } else if HEADER_LEN + prefix_len + suffix_len > data.len() {
        return Err("truncated JPEG coefficient container".into());
    }
    Ok(ContainerHeader {
        mode,
        info: JpegInfo {
            width,
            height,
            components,
            precision,
            restart_interval,
            mode,
            original_size,
        },
        original_size,
        crc,
        prefix_len,
        suffix_len,
    })
}

#[cfg(feature = "decoder")]
pub fn container_info(data: &[u8]) -> Result<JpegInfo, String> {
    Ok(parse_container(data)?.info)
}

/// Information for either a PAQJ container or a passthrough/identity JPEG.
pub fn info(data: &[u8]) -> Result<JpegInfo, String> {
    #[cfg(feature = "decoder")]
    if is_container(data) {
        return container_info(data);
    }
    if is_jpeg(data) {
        let (frame, restart) = probe_frame(data);
        return Ok(JpegInfo {
            width: frame.width as u32,
            height: frame.height as u32,
            components: frame.comps.len() as u8,
            precision: frame.precision,
            restart_interval: restart,
            mode: JpegMode::Raw,
            original_size: data.len(),
        });
    }
    Err("not a JPEG or PAQJ file".into())
}

#[cfg(feature = "encoder")]
pub fn transcode(data: &[u8]) -> Result<TranscodeOutcome, String> {
    if !is_jpeg(data) {
        return Err("not a JPEG file".into());
    }
    let fallback = |note: String| TranscodeOutcome {
        bytes: data.to_vec(),
        mode: JpegMode::Raw,
        note,
    };

    let file = match parse_structure(data) {
        Ok(f) => f,
        Err(e) => return Ok(fallback(format!("stored as-is: {e}"))),
    };
    if block_count(&file) > MAX_BLOCKS {
        return Ok(fallback(
            "stored as-is: image too large for coefficient coding".into(),
        ));
    }
    let scan_end = match find_scan_end(data, file.scan_offset) {
        Ok(e) => e,
        Err(e) => return Ok(fallback(format!("stored as-is: {e}"))),
    };
    let mut file = file;
    file.prefix = data[..file.scan_offset].to_vec();
    file.suffix = data[scan_end..].to_vec();
    file.scan = data[file.scan_offset..scan_end].to_vec();

    let coeffs = match decode_jpeg_coeffs(&file) {
        Ok(c) => c,
        Err(e) => return Ok(fallback(format!("stored as-is: {e}"))),
    };
    let scan = match encode_jpeg_scan(&file, &coeffs) {
        Ok(s) => s,
        Err(e) => return Ok(fallback(format!("stored as-is: {e}"))),
    };
    if scan != file.scan {
        return Ok(fallback(
            "stored as-is: JPEG scan could not be reproduced exactly".into(),
        ));
    }
    let payload = match encode_coeffs_payload(&file, &coeffs) {
        Ok(p) => p,
        Err(e) => return Ok(fallback(format!("stored as-is: {e}"))),
    };
    let container = build_container(
        JpegMode::Coefficients,
        &file.frame,
        file.restart_interval,
        data,
        &file.prefix,
        &file.suffix,
        &payload,
    );
    let outcome = || TranscodeOutcome {
        bytes: container.clone(),
        mode: JpegMode::Coefficients,
        note: format!(
            "{}x{} {} component(s), {} MCUs{}",
            file.frame.width,
            file.frame.height,
            file.frame.comps.len(),
            file.mcux * file.mcuy,
            if file.restart_interval > 0 {
                format!(", restart interval {}", file.restart_interval)
            } else {
                String::new()
            }
        ),
    };
    #[cfg(feature = "decoder")]
    {
        match restore(&container) {
            Ok(back) if back == data && container.len() < data.len() => Ok(outcome()),
            Ok(back) if back == data => Ok(fallback(
                "stored as-is: coefficient coding did not make the file smaller".into(),
            )),
            _ => Ok(fallback(
                "stored as-is: coefficient round-trip verification failed".into(),
            )),
        }
    }
    #[cfg(not(feature = "decoder"))]
    {
        if container.len() < data.len() {
            Ok(outcome())
        } else {
            Ok(fallback(
                "stored as-is: coefficient coding did not make the file smaller".into(),
            ))
        }
    }
}

#[cfg(feature = "decoder")]
pub fn restore(data: &[u8]) -> Result<Vec<u8>, String> {
    let header = parse_container(data)?;
    if header.mode == JpegMode::Raw {
        let bytes = data[HEADER_LEN..HEADER_LEN + header.original_size].to_vec();
        if crc32_bytes(&bytes) != header.crc {
            return Err("checksum mismatch in JPEG passthrough".into());
        }
        return Ok(bytes);
    }
    let prefix = &data[HEADER_LEN..HEADER_LEN + header.prefix_len];
    let suffix =
        &data[HEADER_LEN + header.prefix_len..HEADER_LEN + header.prefix_len + header.suffix_len];
    let payload = &data[HEADER_LEN + header.prefix_len + header.suffix_len..];
    if payload.is_empty() {
        return Err("empty JPEG coefficient payload".into());
    }
    let file = parse_structure(prefix)?;
    if file.scan_offset != prefix.len() {
        return Err("unexpected bytes before JPEG scan".into());
    }
    if block_count(&file) > MAX_BLOCKS {
        return Err("JPEG is too large to decode".into());
    }
    let coeffs = decode_coeffs_payload(&file, payload)?;
    let scan = encode_jpeg_scan(&file, &coeffs)?;
    let mut out = Vec::with_capacity(prefix.len() + scan.len() + suffix.len());
    out.extend_from_slice(prefix);
    out.extend_from_slice(&scan);
    out.extend_from_slice(suffix);
    if out.len() != header.original_size || crc32_bytes(&out) != header.crc {
        return Err("checksum mismatch in JPEG reconstruction".into());
    }
    Ok(out)
}

/// Best-effort scan for frame dimensions, used for passthrough headers.
fn probe_frame(data: &[u8]) -> (Frame, u16) {
    let mut pos = 2usize;
    let mut restart = 0u16;
    while pos + 3 < data.len() {
        if data[pos] != 0xFF {
            break;
        }
        while pos < data.len() && data[pos] == 0xFF {
            pos += 1;
        }
        if pos >= data.len() {
            break;
        }
        let marker = data[pos];
        pos += 1;
        if marker == 0xD9 {
            break;
        }
        if marker == 0xD8 || (0xD0..=0xD7).contains(&marker) || marker == 0x01 {
            continue;
        }
        if pos + 2 > data.len() {
            break;
        }
        let len = be16(data, pos) as usize;
        if len < 2 || pos + len > data.len() {
            break;
        }
        let seg = &data[pos + 2..pos + len];
        if (marker == 0xC0 || marker == 0xC1 || marker == 0xC2) && seg.len() >= 6 {
            let precision = seg[0];
            let height = be16(seg, 1) as usize;
            let width = be16(seg, 3) as usize;
            let n = seg[5] as usize;
            let mut comps = Vec::new();
            for i in 0..n.min(4) {
                if 6 + 3 * i + 2 >= seg.len() {
                    break;
                }
                let hv = seg[7 + 3 * i];
                comps.push(Comp {
                    id: seg[6 + 3 * i],
                    h: (hv >> 4).max(1) as usize,
                    v: (hv & 15).max(1) as usize,
                    tq: seg[8 + 3 * i] as usize,
                });
            }
            return (
                Frame {
                    precision,
                    width,
                    height,
                    comps,
                },
                restart,
            );
        }
        if marker == 0xDD && seg.len() >= 2 {
            restart = be16(seg, 0);
        }
        pos += len;
    }
    (
        Frame {
            precision: 8,
            width: 0,
            height: 0,
            comps: Vec::new(),
        },
        restart,
    )
}

#[cfg(all(test, feature = "encoder"))]
mod tests {
    use super::*;

    #[test]
    fn quant_class_caps() {
        assert_eq!(quant_class(1), 0);
        assert_eq!(quant_class(2), 1);
        assert_eq!(quant_class(255), 7);
        assert_eq!(quant_class(65535), 7);
    }

    #[test]
    fn extend_matches_jpeg() {
        assert_eq!(extend(0, 0), 0);
        assert_eq!(extend(0, 1), -1);
        assert_eq!(extend(1, 1), 1);
        assert_eq!(extend(0b010, 3), -5);
        assert_eq!(extend(0b101, 3), 5);
    }
}
