//! The 2D context mixing model.
//!
//! Per sample byte the model builds a set of context hashes from the 2D
//! neighbourhood of the pixel (left, up, diagonals, gradients), from the
//! already decoded channels at the same pixel, and from the flat-top5
//! predictor/residual state. Each context feeds an adaptive probability
//! counter; the stretched probabilities are combined by a logistic mixer
//! whose weights are selected by channel, bit position, local activity and
//! tile state, then refined by eight-lane output mixers.

use crate::compact::Compact16;
use crate::counter::CounterTable;
use crate::image::ImageData;
use crate::mixer::Mixer;







pub const N_MODELS_V11: usize = 26;

/// Per-gate adaptive learning-rate schedule for the revision-6 flat-top5
/// mixer. Newly allocated fine gates learn quickly, then settle to the base
/// 2^-12 rate.
#[inline]
fn flat_top5_lr_m1_v24(uses: u16) -> u32 {
    if uses <= 2048 { 10 } else { 11 }
}

#[inline]
fn flat_top5_lr_m3_v24(uses: u16) -> u32 {
    if uses <= 1024 { 10 } else if uses <= 4096 { 11 } else { 12 }
}

/// Predictor-byte experts fed to the mixer alongside the context models.
///
/// Each expert proposes the byte that a simple spatial predictor expects. Its
/// own adaptive table learns how reliable the proposed bit is, conditioned on
/// the bit position and the proposed byte itself. Unlike a residual coder, the
/// pixel stream remains raw; the experts only steer the mixer.
pub const N_PRED_EXPERTS_V14: usize = 34;
pub const N_INPUTS_V14: usize = N_MODELS_V11 + 2 + N_PRED_EXPERTS_V14 + 1;

#[inline(always)]
fn small_pred_base_row(mix_gate: usize, med: u32) -> usize {
    ((mix_gate >> 7) << 12) | ((((med as usize) >> 20) & 15) << 8)
}

#[inline(always)]
fn small_main_row_base(mix_gate: usize, med: u32) -> usize {
    let st = mix_gate >> 3;
    let route = st >> 4;
    let gs = (st >> 2) & 3;
    let band = (((med >> 15) & 1) << 1) | ((med >> 23) & 1);
    (route * 16 + gs * 4 + band as usize) * 8
}

#[inline]
const fn mix2(a: u32, b: u32) -> u32 {
    let mut h = a.wrapping_mul(0x9E37_79B1) ^ b.wrapping_mul(0x85EB_CA77);
    h ^= h >> 15;
    h = h.wrapping_mul(0x2545_F491);
    h ^ (h >> 13)
}

#[inline(always)]
fn mix2_premul_first(a_mul: u32, b: u32) -> u32 {
    let mut h = a_mul ^ b.wrapping_mul(0x85EB_CA77);
    h ^= h >> 15;
    h = h.wrapping_mul(0x2545_F491);
    h ^ (h >> 13)
}

/// Precomputed flat-top5 byte salts for aux == 0 and channels 0..2
/// (`mix2((c + 1) * 0x9E37_79B1, 0x5EED_1234)`). Exact fallback remains for
/// other aux/channel combinations.
const FLAT_BYTE_SALTS: [u32; 3] = [0x9B07_4E84, 0xA8A9_C259, 0x1001_4C61];

/// Pre-multiplied salt hash constants for the hot flat-top5 start path.
/// Index 0..15 hold `(salt ^ label) * K1`.
const FLAT_SALT_LABEL_COUNT: usize = 16;
const FLAT_SALT_LABELS: [u32; 16] = [
    0,
    0xDDDD_EEEE,
    0x1111_0003,
    0x1111_0006,
    0x1000_005F,
    0x2222_0003,
    0x2222_0006,
    0x2222_0001,
    0x2222_0002,
    0x2222_0005,
    0x1000_0067,
    0x6D2B_79F5,
    0x8888_0002,
    0x5555_000A,
    0x3333_000C,
    0x3333_001E,
];
const fn build_flat_salt_premul() -> [u32; 3 * FLAT_SALT_LABEL_COUNT] {
    let mut out = [0u32; 3 * FLAT_SALT_LABEL_COUNT];
    let mut c = 0usize;
    while c < 3 {
        let salt = FLAT_BYTE_SALTS[c];
        let mut i = 0usize;
        while i < 16 {
            out[c * FLAT_SALT_LABEL_COUNT + i] =
                (salt ^ FLAT_SALT_LABELS[i]).wrapping_mul(0x9E37_79B1);
            i += 1;
        }
        c += 1;
    }
    out
}
const FLAT_SALT_PREMUL: [u32; 3 * FLAT_SALT_LABEL_COUNT] = build_flat_salt_premul();

const fn mix2_const_first_bytes(a: u32) -> [u32; 256] {
    let mut t = [0u32; 256];
    let mut i = 0usize;
    while i < 256 {
        t[i] = mix2(a, i as u32);
        i += 1;
    }
    t
}

const fn mix2_signed_or_const_second(or_mask: u32, b: u32) -> [u32; 256] {
    let mut t = [0u32; 256];
    let mut i = 0usize;
    while i < 256 {
        t[i] = mix2(((i as u8 as i8 as i32) as u32) | or_mask, b);
        i += 1;
    }
    t
}

const fn mix2_signed_first_const_second(b: u32) -> [u32; 256] {
    let mut t = [0u32; 256];
    let mut i = 0usize;
    while i < 256 {
        t[i] = mix2((i as u8 as i8 as i32) as u32, b);
        i += 1;
    }
    t
}

static T_A1_C1: [u32; 256] = mix2_const_first_bytes(FLAT_BYTE_SALTS[1] ^ 0x1111_0001);
static T_A1_C2: [u32; 256] = mix2_const_first_bytes(FLAT_BYTE_SALTS[2] ^ 0x1111_0001);
static T_A2_C1: [u32; 256] = mix2_const_first_bytes(FLAT_BYTE_SALTS[1] ^ 0x1111_0002);
static T_A2_C2: [u32; 256] = mix2_const_first_bytes(FLAT_BYTE_SALTS[2] ^ 0x1111_0002);
static T_A5_C1: [u32; 256] = mix2_const_first_bytes(FLAT_BYTE_SALTS[1] ^ 0x1111_0005);
static T_A5_C2: [u32; 256] = mix2_const_first_bytes(FLAT_BYTE_SALTS[2] ^ 0x1111_0005);
static T_SALT_L_C1: [u32; 256] = mix2_const_first_bytes(FLAT_BYTE_SALTS[1]);
static T_PDH_OR: [u32; 256] = mix2_signed_or_const_second(0x10000, 0x30000);
static T_PDUL_CONST: [u32; 256] = mix2_signed_first_const_second(0x3456 | 0x10000);

static T_H4_L_C2: [u32; 256] = mix2_const_first_bytes(FLAT_BYTE_SALTS[2] ^ 0x1111_0003);
static T_H7_UR_C1: [u32; 256] = mix2_const_first_bytes(FLAT_BYTE_SALTS[1] ^ 0x1111_0006);
static T_H7_UR_C2: [u32; 256] = mix2_const_first_bytes(FLAT_BYTE_SALTS[2] ^ 0x1111_0006);
static T_PDH_1234: [u32; 256] = mix2_signed_first_const_second(0x1234 | 0x10000);
static T_PDUR_4567: [u32; 256] = mix2_signed_first_const_second(0x4567 | 0x10000);

#[inline(always)]
fn mix_lut(table: &[u32; 256], x: u32) -> u32 {
    unsafe { *table.get_unchecked((x & 0xff) as usize) }
}

#[inline(always)]
fn mix_lut_ptr(table: *const u32, x: u32) -> u32 {
    unsafe { *table.add((x & 0xff) as usize) }
}

// Cached lookup-table bases for flat starts. Keeping them in one inline
// array lets Model construction copy a single pointer block; the byte-table
// entries are cast through *const u32 and cast back at their use sites.
const MIX_TBL_PDH_1234: usize = 0;
const MIX_TBL_PDUR_4567: usize = 1;
const MIX_TBL_H4_L_C2: usize = 2;
const MIX_TBL_H7_UR_C1: usize = 3;
const MIX_TBL_H7_UR_C2: usize = 4;
const MIX_TBL_PDH_OR: usize = 5;
const MIX_TBL_PDUL_CONST: usize = 6;
const MIX_TBL_SALT_L_C1: usize = 7;
const MIX_TBL_A1_C1: usize = 8;
const MIX_TBL_A2_C1: usize = 9;
const MIX_TBL_A5_C1: usize = 10;
const MIX_TBL_A5_C2: usize = 11;
const MIX_TBL_GRAD_SIGNED: usize = 12;
const MIX_TBL_RES_GREEN: usize = 13;
const MIX_TBL_RES_CHROMA: usize = 14;
const MIX_TBL_A1_C2: usize = 15;
const MIX_TBL_A2_C2: usize = 16;

const MIX_TABLE_PTRS: [*const u32; 17] = [
    T_PDH_1234.as_ptr(),
    T_PDUR_4567.as_ptr(),
    T_H4_L_C2.as_ptr(),
    T_H7_UR_C1.as_ptr(),
    T_H7_UR_C2.as_ptr(),
    T_PDH_OR.as_ptr(),
    T_PDUL_CONST.as_ptr(),
    T_SALT_L_C1.as_ptr(),
    T_A1_C1.as_ptr(),
    T_A2_C1.as_ptr(),
    T_A5_C1.as_ptr(),
    T_A5_C2.as_ptr(),
    crate::tables::GRAD_SIGNED.as_ptr() as *const u32,
    FLAT_RES_BIN_GREEN.as_ptr() as *const u32,
    FLAT_RES_BIN_CHROMA.as_ptr() as *const u32,
    T_A1_C2.as_ptr(),
    T_A2_C2.as_ptr(),
];


struct Frame<'a> {
    img: &'a ImageData,
    w: isize,
    h: isize,
    ch: usize,
    shift: u32,
}

/// The 8-bit neighbourhood of one sample, read once per coded byte.
#[derive(Debug, PartialEq, Eq)]
struct Neighbours {
    l: u32,
    ll: u32,
    lll: u32,
    llll: u32,
    u: u32,
    uu: u32,
    uuu: u32,
    ul: u32,
    ur: u32,
    lul: u32,
    uul: u32,
    nne: u32,
    uur: u32,
}

impl<'a> Frame<'a> {
    #[inline]
    fn new(img: &'a ImageData) -> Self {
        Self {
            img,
            w: img.width as isize,
            h: img.height as isize,
            ch: img.channels as usize,
            shift: if img.bits >= 8 {
                (img.bits - 8) as u32
            } else {
                0
            },
        }
    }

    /// Scaled (8 bit) sample value, 0 outside the image.
    #[inline]
    fn get(&self, x: isize, y: isize, c: usize) -> u32 {
        if x < 0 || y < 0 || x >= self.w || y >= self.h {
            return 0;
        }
        let i = ((y as usize * self.w as usize) + x as usize) * self.ch + c;
        (self.img.samples[i] >> self.shift) as u32
    }

    /// Scaled sample read for a caller that has already checked the pixel is
    /// inside the interior fast window.
    #[inline(always)]
    fn get_window(&self, x: isize, y: isize, c: usize, interior: bool) -> u32 {
        if interior {
            let idx = (y as usize * self.w as usize + x as usize) * self.ch + c;
            // SAFETY: interior callers satisfy x >= 4, y >= 4, x + 2 < w.
            unsafe { (*self.img.samples.get_unchecked(idx) & 0xff) as u32 }
        } else {
            self.get(x, y, c)
        }
    }

    /// Reconstructed source-domain sample of a decoded pixel, using direct
    /// interior reads when the fast window is active.
    #[inline(always)]
    fn raw_pixel_at(&self, x: isize, y: isize, interior: bool) -> [u32; 4] {
        let ch = self.ch;
        if ch >= 3 {
            if interior {
                let base = (y as usize * self.w as usize + x as usize) * ch;
                let ptr = self.img.samples.as_ptr();
                // SAFETY: interior callers keep all four neighbour pixels in
                // bounds (x >= 4, y >= 4, x + 2 < w) and 8-bit samples.
                let s0 = (unsafe { *ptr.add(base) } & 0xff) as u32;
                let s1 = (unsafe { *ptr.add(base + 1) } & 0xff) as u32;
                let s2 = (unsafe { *ptr.add(base + 2) } & 0xff) as u32;
                let a = if ch >= 4 {
                    (unsafe { *ptr.add(base + 3) } & 0xff) as u32
                } else {
                    0
                };
                [
                    s0.wrapping_add(s1) & 0xff,
                    s1,
                    s2.wrapping_add(s1) & 0xff,
                    a,
                ]
            } else {
                let s0 = self.get(x, y, 0);
                let s1 = self.get(x, y, 1);
                let s2 = self.get(x, y, 2);
                let a = if ch >= 4 { self.get(x, y, 3) } else { 0 };
                [
                    s0.wrapping_add(s1) & 0xff,
                    s1 & 0xff,
                    s2.wrapping_add(s1) & 0xff,
                    a & 0xff,
                ]
            }
        } else if ch == 2 {
            [
                self.get(x, y, 0) & 0xff,
                self.get(x, y, 1) & 0xff,
                0,
                0,
            ]
        } else if ch == 1 {
            [self.get(x, y, 0) & 0xff, 0, 0, 0]
        } else {
            [0; 4]
        }
    }

    /// Neighbourhood of an interior sample: every read is inside the image, so
    /// the four rows are sliced once and indexed directly. The compiler can
    /// then drop the per-read bounds branches of [`Frame::get`].
    #[inline(always)]
    fn neighbours_interior(&self, x: usize, y: usize, c: usize) -> Neighbours {
        let stride = self.w as usize * self.ch;
        let ch = self.ch;
        let i = y * stride + x * ch + c;
        let p = self.img.samples.as_ptr();
        // SAFETY: interior callers guarantee x >= 4, y >= 4, x + 2 < width,
        // and 8-bit samples, so every offset below stays inside the image.
        unsafe {
            Neighbours {
                l: *p.add(i - ch) as u32,
                ll: *p.add(i - 2 * ch) as u32,
                lll: *p.add(i - 3 * ch) as u32,
                llll: *p.add(i - 4 * ch) as u32,
                u: *p.add(i - stride) as u32,
                uu: *p.add(i - 2 * stride) as u32,
                uuu: *p.add(i - 3 * stride) as u32,
                ul: *p.add(i - stride - ch) as u32,
                ur: *p.add(i - stride + ch) as u32,
                lul: *p.add(i - stride - 2 * ch) as u32,
                uul: *p.add(i - 2 * stride - ch) as u32,
                nne: *p.add(i - 2 * stride + ch) as u32,
                uur: *p.add(i - 2 * stride + 2 * ch) as u32,
            }
        }
    }

    /// Generic reader with zero outside the image (borders, 16-bit aux).
    #[inline]
    fn neighbours_generic(&self, x: isize, y: isize, c: usize) -> Neighbours {
        Neighbours {
            l: self.get(x - 1, y, c),
            ll: self.get(x - 2, y, c),
            lll: self.get(x - 3, y, c),
            llll: self.get(x - 4, y, c),
            u: self.get(x, y - 1, c),
            uu: self.get(x, y - 2, c),
            uuu: self.get(x, y - 3, c),
            ul: self.get(x - 1, y - 1, c),
            ur: self.get(x + 1, y - 1, c),
            lul: self.get(x - 2, y - 1, c),
            uul: self.get(x - 1, y - 2, c),
            nne: self.get(x + 1, y - 2, c),
            uur: self.get(x + 2, y - 2, c),
        }
    }
}

#[inline]
pub(crate) fn med_predict(l: u32, u: u32, ul: u32) -> u32 {
    if ul >= l.max(u) {
        l.min(u)
    } else if ul <= l.min(u) {
        l.max(u)
    } else {
        (l + u).saturating_sub(ul)
    }
}

#[inline]
fn flat_b(v: i32) -> i32 {
    v & 255
}

#[inline(always)]
const fn flat_s(v: i32) -> i32 {
    v as i8 as i32
}

#[inline(always)]
fn src_ch0(p: u32) -> u32 {
    (p.wrapping_sub(p >> 8)) & 0xff
}

#[inline(always)]
fn src_ch1(p: u32) -> u32 {
    (p >> 8) & 0xff
}

const fn flat_res_mag_lut() -> [u8; 256] {
    let mut out = [0u8; 256];
    let mut a = 0usize;
    while a < 256 {
        out[a] = match a {
            0..=7 => a as u8,
            8..=15 => (8 + ((a - 8) >> 1)) as u8,
            16..=31 => 12,
            32..=63 => 13,
            64..=127 => 14,
            _ => 15,
        };
        a += 1;
    }
    out
}

const FLAT_RES_MAG: [u8; 256] = flat_res_mag_lut();

const fn context_bin9_lut() -> [u8; 256] {
    let thr = [0u8, 16, 32, 64, 96, 128, 160, 192, 224];
    let mut t = [0u8; 256];
    let mut i = 0usize;
    while i < 256 {
        let mut b = 0u8;
        let mut k = 1usize;
        while k < 9 {
            if i >= thr[k] as usize {
                b = k as u8;
            }
            k += 1;
        }
        t[i] = b;
        i += 1;
    }
    t
}
const fn build_resid_feat_tbl_scaled(amp: i32) -> [i16; 8 * 512] {
    let mut t = [0i16; 8 * 512];
    let mut bp = 0usize;
    while bp < 8 {
        let scale = 1i32 << bp;
        let mut d = -256i32;
        while d < 256 {
            let x = d * scale;
            let c = if x < -256 { -256 } else if x > 256 { 256 } else { x };
            t[bp * 512 + (d + 256) as usize] = ((c * amp) >> 8) as i16;
            d += 1;
        }
        bp += 1;
    }
    t
}
// Small-profile tile confidence uses a slightly stronger calibrated scale
// than the large-profile predictor confidence table.
static RESID_FEAT_TBL: [i16; 8 * 512] = build_resid_feat_tbl_scaled(256);
static RESID_FEAT_TBL_SMALL: [i16; 8 * 512] = build_resid_feat_tbl_scaled(384);

const LEFT_RED_BIN: [u8; 256] = context_bin9_lut();

const fn flat_res_bin_lut(chroma: bool) -> [u8; 512] {
    let mut out = [0u8; 512];
    let mut i = 0usize;
    while i < 512 {
        let delta = if i <= 510 { i as i32 - 255 } else { 255 };
        let d = if chroma {
            -flat_s(-delta)
        } else {
            delta
        };
        out[i] = FLAT_RES_MAG[d.unsigned_abs() as usize] | (((d < 0) as u8) << 4);
        i += 1;
    }
    out
}

static FLAT_RES_BIN_CHROMA: [u8; 512] = flat_res_bin_lut(true);
static FLAT_RES_BIN_GREEN: [u8; 512] = flat_res_bin_lut(false);

const TILE14_MAXF: usize = 36;
const TILE14_STRIDE: usize = 32;
/// Internal feature-staging layout per 32-sample tile column:
/// red rows use 32-byte strides (two rows per cache line), green rows use
/// 32-byte strides, and blue rows use 64-byte strides (one row per cache
/// line, enough for the 35-feature vector tail). All row offsets are
/// power-of-two shifts and each 4096-byte tile block is 64-byte aligned.
const TILE14_ROW_RED_STRIDE: usize = 32;
const TILE14_ROW_GREEN_STRIDE: usize = 32;
const TILE14_ROW_BLUE_STRIDE: usize = 64;
const TILE14_GREEN_FEAT_OFF: usize = TILE14_STRIDE * TILE14_ROW_RED_STRIDE;
const TILE14_BLUE_FEAT_OFF: usize = TILE14_GREEN_FEAT_OFF + TILE14_STRIDE * TILE14_ROW_GREEN_STRIDE;
const TILE14_TILE_FEAT_BYTES: usize = TILE14_BLUE_FEAT_OFF + TILE14_STRIDE * TILE14_ROW_BLUE_STRIDE;
#[repr(align(64))]
#[derive(Clone, Copy)]
struct Tile14TileFeat([i8; TILE14_TILE_FEAT_BYTES]);
const TILE14_CLAMP: i32 = 8192;
const TILE14_F0_V15: [u8; 18] = [
    0, 1, 2, 3, 4, 8, 9, 13, 14, 15, 16, 18, 19, 20, 17, 21, 22, 23,
];
const TILE14_F1_V15: [u8; 21] = [
    0, 1, 2, 3, 4, 8, 9, 13, 14, 15, 5, 6, 7, 26, 27, 28, 29, 17, 21, 22, 23,
];
const TILE14_F2: [u8; 26] = [
    0, 1, 2, 3, 4, 8, 9, 13, 14, 15, 5, 6, 7, 10, 11, 12,
    16, 18, 19, 20, 26, 27, 28, 29, 30, 31,
];
const TILE14_DEFAULT: [i32; 8] = [88, -48, 44, -4, 0, -40, 0, -18];
pub(crate) const TILE14_GA_LEN: usize = 684;
static TILE14_ZERO: [i32; TILE14_GA_LEN] = [0; TILE14_GA_LEN];
const TILE14_B_LEN: usize = 36;
const TILE14_CHOL_LEN: usize = 630;
pub(crate) const TILE14_GA_OFF: [usize; 35] = [
    0, 36, 72, 108, 140, 172, 204, 236, 264, 292, 320, 348, 372, 396, 420, 444,
    464, 484, 504, 524, 540, 556, 572, 588, 600, 612, 624, 636, 644, 652, 660,
    668, 672, 676, 680,
];
const TILE14_CHOL_OFF: [usize; 35] = [
    0, 1, 3, 6, 10, 15, 21, 28, 36, 45, 55, 66, 78, 91, 105, 120, 136, 153,
    171, 190, 210, 231, 253, 276, 300, 325, 351, 378, 406, 435, 465, 496, 528,
    561, 595,
];

/// Transpose four contiguous feature rows into the 4-sample interleaved
/// flush block layout `[feature][sample]` for one group of 36 features.
#[inline(always)]
unsafe fn tile14_store_feat_group(dst: *mut i8, rows: *const i8, row_stride: usize) {
    #[cfg(target_arch = "aarch64")]
    {
        use std::arch::aarch64::*;
        let r0 = rows;
        let r1 = rows.add(row_stride);
        let r2 = rows.add(2 * row_stride);
        let r3 = rows.add(3 * row_stride);
        for off in [0usize, 16] {
            let a = vld1q_s8(r0.add(off));
            let b = vld1q_s8(r1.add(off));
            let c = vld1q_s8(r2.add(off));
            let d = vld1q_s8(r3.add(off));
            vst4q_s8(dst.add(off * 4), int8x16x4_t(a, b, c, d));
        }
        let a = vreinterpretq_u8_s8(vld1q_s8(r0.add(32)));
        let b = vreinterpretq_u8_s8(vld1q_s8(r1.add(32)));
        let c = vreinterpretq_u8_s8(vld1q_s8(r2.add(32)));
        let d = vreinterpretq_u8_s8(vld1q_s8(r3.add(32)));
        let ab = vzip1q_u8(a, b);
        let cd = vzip1q_u8(c, d);
        let out = vzip1q_u16(vreinterpretq_u16_u8(ab), vreinterpretq_u16_u8(cd));
        vst1q_u8(dst.add(128) as *mut u8, vreinterpretq_u8_u16(out));
    }
    #[cfg(target_arch = "x86_64")]
    {
        use core::arch::x86_64::*;
        let r0 = rows;
        let r1 = rows.add(row_stride);
        let r2 = rows.add(2 * row_stride);
        let r3 = rows.add(3 * row_stride);
        for off in [0usize, 16] {
            let a = _mm_loadu_si128(r0.add(off) as *const __m128i);
            let b = _mm_loadu_si128(r1.add(off) as *const __m128i);
            let c = _mm_loadu_si128(r2.add(off) as *const __m128i);
            let d = _mm_loadu_si128(r3.add(off) as *const __m128i);
            let ab_lo = _mm_unpacklo_epi8(a, b);
            let cd_lo = _mm_unpacklo_epi8(c, d);
            let ab_hi = _mm_unpackhi_epi8(a, b);
            let cd_hi = _mm_unpackhi_epi8(c, d);
            _mm_storeu_si128(dst.add(off * 4) as *mut __m128i, _mm_unpacklo_epi16(ab_lo, cd_lo));
            _mm_storeu_si128(dst.add(off * 4 + 16) as *mut __m128i, _mm_unpackhi_epi16(ab_lo, cd_lo));
            _mm_storeu_si128(dst.add(off * 4 + 32) as *mut __m128i, _mm_unpacklo_epi16(ab_hi, cd_hi));
            _mm_storeu_si128(dst.add(off * 4 + 48) as *mut __m128i, _mm_unpackhi_epi16(ab_hi, cd_hi));
        }
        let a = _mm_loadu_si128(r0.add(32) as *const __m128i);
        let b = _mm_loadu_si128(r1.add(32) as *const __m128i);
        let c = _mm_loadu_si128(r2.add(32) as *const __m128i);
        let d = _mm_loadu_si128(r3.add(32) as *const __m128i);
        let ab = _mm_unpacklo_epi8(a, b);
        let cd = _mm_unpacklo_epi8(c, d);
        _mm_storeu_si128(dst.add(128) as *mut __m128i, _mm_unpacklo_epi16(ab, cd));
    }
    #[cfg(not(any(target_arch = "aarch64", target_arch = "x86_64")))]
    {
        for q in 0..4usize {
            let src = rows.add(q * row_stride);
            for j in 0..TILE14_B_LEN {
                *dst.add(j * 4 + q) = *src.add(j);
            }
        }
    }
}

/// Load 16 contiguous int8 features for one sample.
#[cfg(target_arch = "aarch64")]
#[inline(always)]
unsafe fn tile14_feat16(feat: *const i8) -> std::arch::aarch64::int8x16_t {
    use std::arch::aarch64::*;
    vld1q_s8(feat)
}

/// Copy packed feature bytes between completed channel feature rows.
///
/// The red and green rows for the current sample are complete before the next
/// channel starts, so repeated cross-channel difference features can reuse
/// earlier rows instead of recomputing them. Copies are only taken where the
/// source and target use the same neighbor state; features derived from the
/// cached upper-neighbor fields keep independent code so region-copy streams
/// preserve their exact stale-neighbor behavior.
#[inline(always)]
unsafe fn tile14_feat_copy_u16(dst: *mut i8, src: *const i8) {
    core::ptr::write_unaligned(
        dst as *mut u16,
        core::ptr::read_unaligned(src as *const u16),
    );
}

#[inline(always)]
unsafe fn tile14_feat_copy_u32(dst: *mut i8, src: *const i8) {
    core::ptr::write_unaligned(
        dst as *mut u32,
        core::ptr::read_unaligned(src as *const u32),
    );
}

/// Baseline large green-channel feature generation for partial RGB region
/// streams where skipped source channels leave the reusable feature row
/// counts and cached neighbours stale.
#[cold]
#[inline(never)]
unsafe fn tile14_large_green_partial<const INT: bool, const FEAT: bool>(
    fp: *mut i8,
    img: &ImageData,
    x: usize,
    y: usize,
    base_row: *const u16,
    stride: isize,
    chn: isize,
    l32: i32,
    uur: u32,
    uul: u32,
    pc_cur: u32,
    pc_left: u32,
    sc_l: u32,
    sc_u: u32,
    sc_ul: u32,
    sc_ur: u32,
) {
    let f = Frame::new(img);
    let xi = x as isize;
    let yi = y as isize;
    let get = |dx: isize, dy: isize, cc: usize| -> i32 {
        if FEAT {
            let off = dy * stride + dx * chn + cc as isize;
            unsafe { (*base_row.offset(off) & 0xff) as i32 }
        } else {
            f.get(xi + dx, yi + dy, cc) as i32
        }
    };
    let pc_up = if INT { src_ch0(sc_u) as i32 } else { get(0, -1, 0) };
    let pc_ul = if INT {
        src_ch0(sc_ul) as i32
    } else {
        get(-1, -1, 0)
    };
    let pc_uu = get(0, -2, 0);
    let pc_ur = if INT {
        src_ch0(sc_ur) as i32
    } else {
        get(1, -1, 0)
    };
    let pc_l = get(-1, 0, 0);
    { *fp.add(8) = flat_s(uur as i32 - l32) as i8; }
    { *fp.add(10) = flat_s(pc_cur as i32 - pc_left as i32) as i8; }
    { *fp.add(11) = flat_s(pc_left as i32 - l32) as i8; }
    { *fp.add(12) = flat_s(pc_cur as i32 - pc_up) as i8; }
    { *fp.add(13) = flat_s(pc_left as i32 - pc_ul) as i8; }
    { *fp.add(14) = flat_s(get(4, -1, 1) - l32) as i8; }
    { *fp.add(15) = flat_s(get(9, -1, 1) - l32) as i8; }
    { *fp.add(16) = flat_s(pc_up - pc_uu) as i8; }
    let c2l = ((sc_l >> 16).wrapping_sub(sc_l >> 8)) as i32;
    let c2u = ((sc_u >> 16).wrapping_sub(sc_u >> 8)) as i32;
    let c2ul = ((sc_ul >> 16).wrapping_sub(sc_ul >> 8)) as i32;
    let c2ur = ((sc_ur >> 16).wrapping_sub(sc_ur >> 8)) as i32;
    { *fp.add(17) = flat_s(c2l - c2u) as i8; }
    { *fp.add(18) = flat_s(c2ul - c2l) as i8; }
    { *fp.add(19) = flat_s(c2ur - c2l) as i8; }
    { *fp.add(20) = flat_s(get(2, -1, 1) - l32) as i8; }
    { *fp.add(21) = flat_s(uul as i32 - l32) as i8; }
    { *fp.add(22) = flat_s(pc_ur - pc_l) as i8; }
    { *fp.add(23) = flat_s(get(-2, -1, 0) - pc_l) as i8; }
    { *fp.add(24) = flat_s(get(-3, -1, 1) - l32) as i8; }
    { *fp.add(25) = flat_s(get(-3, 0, 0) - pc_l) as i8; }
}

/// Baseline large blue-channel feature generation for partial RGB region
/// streams. Mirrors the generic non-RGB large branch so streams stay exact
/// even when cached upper neighbours or source feature rows are stale.
#[cold]
#[inline(never)]
unsafe fn tile14_large_blue_partial<const INT: bool, const FEAT: bool>(
    fp: *mut i8,
    img: &ImageData,
    x: usize,
    y: usize,
    base_row: *const u16,
    stride: isize,
    chn: isize,
    l32: i32,
    uul: u32,
    uur: u32,
    pc_cur: u32,
    pc_left: u32,
    pc2_cur: u32,
    pc2_left: u32,
    sc_l: u32,
    sc_u: u32,
    sc_ul: u32,
    sc_ur: u32,
) {
    let f = Frame::new(img);
    let xi = x as isize;
    let yi = y as isize;
    let get = |dx: isize, dy: isize, cc: usize| -> i32 {
        if FEAT {
            let off = dy * stride + dx * chn + cc as isize;
            unsafe { (*base_row.offset(off) & 0xff) as i32 }
        } else {
            f.get(xi + dx, yi + dy, cc) as i32
        }
    };
    let up_prev = |pch: usize| -> i32 {
        if INT {
            if pch == 0 {
                src_ch0(sc_u) as i32
            } else if pch == 1 {
                src_ch1(sc_u) as i32
            } else {
                get(0, -1, pch)
            }
        } else {
            get(0, -1, pch)
        }
    };
    let pc_up = up_prev(1);
    let pc_ul = if INT {
        src_ch1(sc_ul) as i32
    } else {
        get(-1, -1, 1)
    };
    let pc_ll = get(-2, 0, 1);
    let raw_guu = get(0, -2, 1);
    let pc2_up = up_prev(0);
    let p2_ul = if INT {
        src_ch0(sc_ul) as i32
    } else {
        get(-1, -1, 0)
    };
    let p2_up = pc2_up;
    let raw_gu = (sc_u >> 8) as i32;
    let raw_gl = (sc_l >> 8) as i32;
    let raw_gul = (sc_ul >> 8) as i32;
    let raw_gur = (sc_ur >> 8) as i32;
    let p2_ll = get(-2, 0, 0);
    let p2_uu = get(0, -2, 0);
    let g_l = if INT {
        src_ch1(sc_l) as i32
    } else {
        get(-1, 0, 1)
    };
    let g_lll = get(-3, 0, 1);
    let rmin_g_l = if INT {
        src_ch0(sc_l) as i32
    } else {
        get(-1, 0, 0)
    };
    let rmin_g_lul = get(-2, -1, 0);
    let rmin_g_ur = if INT {
        src_ch0(sc_ur) as i32
    } else {
        get(1, -1, 0)
    };
    let g_lul = get(-2, -1, 1);
    let p2_lll = get(-3, 0, 0);
    { *fp.add(5) = flat_s((pc_cur as i32 - pc_left as i32) - (pc2_cur as i32 - pc2_left as i32)) as i8; }
    { *fp.add(8) = flat_s(uur as i32 - l32) as i8; }
    { *fp.add(10) = flat_s(pc_cur as i32 - pc_left as i32) as i8; }
    { *fp.add(11) = flat_s(pc_left as i32 - l32) as i8; }
    { *fp.add(12) = flat_s(pc_cur as i32 - pc_up) as i8; }
    { *fp.add(13) = flat_s(pc2_cur as i32 - pc2_left as i32) as i8; }
    { *fp.add(14) = flat_s(pc2_left as i32 - l32) as i8; }
    { *fp.add(15) = flat_s(pc2_cur as i32 - pc2_up) as i8; }
    { *fp.add(16) = flat_s(raw_gu - raw_gl) as i8; }
    { *fp.add(17) = flat_s(raw_gul - raw_gl) as i8; }
    { *fp.add(18) = flat_s(raw_gur - raw_gl) as i8; }
    { *fp.add(19) = flat_s(raw_guu - raw_gl) as i8; }
    { *fp.add(20) = flat_s(pc_left as i32 - pc_ul) as i8; }
    { *fp.add(21) = flat_s(pc_up - pc_ul) as i8; }
    { *fp.add(22) = flat_s(pc_left as i32 - pc_ll) as i8; }
    { *fp.add(23) = flat_s(pc_up - raw_guu) as i8; }
    { *fp.add(24) = flat_s(pc2_left as i32 - p2_ul) as i8; }
    { *fp.add(25) = flat_s(p2_up - p2_ul) as i8; }
    { *fp.add(26) = flat_s(pc2_left as i32 - p2_ll) as i8; }
    { *fp.add(27) = flat_s(pc2_up - p2_uu) as i8; }
    { *fp.add(28) = flat_s(g_lll - g_l) as i8; }
    { *fp.add(29) = flat_s(rmin_g_lul - rmin_g_l) as i8; }
    { *fp.add(30) = flat_s(rmin_g_ur - rmin_g_l) as i8; }
    { *fp.add(31) = flat_s(uul as i32 - l32) as i8; }
    { *fp.add(32) = flat_s(p2_uu - rmin_g_l) as i8; }
    { *fp.add(33) = flat_s(g_lul - g_l) as i8; }
    { *fp.add(34) = flat_s(p2_lll - rmin_g_l) as i8; }
}

// Keep feature widening and smlal explicit on the large-profile dot path:
// LLVM otherwise lowers half-vector widen results through zip/shift
// sequences and inserts an extra ext per 16-feature pair. The small profile
// keeps its intrinsic dot path, whose codegen is already clean and avoids
// perturbing register allocation in the small hot starts.

#[cfg(target_arch = "aarch64")]
#[inline(always)]
unsafe fn tile14_widen16(
    f: std::arch::aarch64::int8x16_t,
) -> (
    std::arch::aarch64::int16x8_t,
    std::arch::aarch64::int16x8_t,
) {
    use std::arch::aarch64::*;
    let fl: int16x8_t;
    let fh: int16x8_t;
    core::arch::asm!(
        "sshll {fl:v}.8h, {f:v}.8b, #0",
        "sshll2 {fh:v}.8h, {f:v}.16b, #0",
        fl = out(vreg) fl,
        fh = out(vreg) fh,
        f = in(vreg) f,
        options(pure, nomem, nostack, preserves_flags)
    );
    (fl, fh)
}

#[cfg(target_arch = "aarch64")]
#[inline(always)]
unsafe fn tile14_sshll(f: std::arch::aarch64::int8x16_t) -> std::arch::aarch64::int16x8_t {
    use std::arch::aarch64::*;
    let out: int16x8_t;
    core::arch::asm!(
        "sshll {out:v}.8h, {f:v}.8b, #0",
        out = out(vreg) out,
        f = in(vreg) f,
        options(pure, nomem, nostack, preserves_flags)
    );
    out
}

#[cfg(target_arch = "aarch64")]
#[inline(always)]
unsafe fn tile14_mul16(
    w: *const i16,
    fl: std::arch::aarch64::int16x8_t,
    fh: std::arch::aarch64::int16x8_t,
) -> std::arch::aarch64::int32x4_t {
    use std::arch::aarch64::*;
    let wl = vld1q_s16(w);
    let wh = vld1q_s16(w.add(8));
    let out: int32x4_t;
    core::arch::asm!(
        "smull {out:v}.4s, {wl:v}.4h, {fl:v}.4h",
        "smlal2 {out:v}.4s, {wl:v}.8h, {fl:v}.8h",
        "smlal {out:v}.4s, {wh:v}.4h, {fh:v}.4h",
        "smlal2 {out:v}.4s, {wh:v}.8h, {fh:v}.8h",
        out = out(vreg) out,
        wl = in(vreg) wl,
        wh = in(vreg) wh,
        fl = in(vreg) fl,
        fh = in(vreg) fh,
        options(pure, nomem, nostack, preserves_flags)
    );
    out
}

#[cfg(target_arch = "aarch64")]
#[inline(always)]
unsafe fn tile14_acc16_w(
    acc: std::arch::aarch64::int32x4_t,
    w: *const i16,
    fl: std::arch::aarch64::int16x8_t,
    fh: std::arch::aarch64::int16x8_t,
) -> std::arch::aarch64::int32x4_t {
    use std::arch::aarch64::*;
    let wl = vld1q_s16(w);
    let wh = vld1q_s16(w.add(8));
    let mut out = acc;
    core::arch::asm!(
        "smlal {acc:v}.4s, {wl:v}.4h, {fl:v}.4h",
        "smlal2 {acc:v}.4s, {wl:v}.8h, {fl:v}.8h",
        "smlal {acc:v}.4s, {wh:v}.4h, {fh:v}.4h",
        "smlal2 {acc:v}.4s, {wh:v}.8h, {fh:v}.8h",
        acc = inout(vreg) out,
        wl = in(vreg) wl,
        wh = in(vreg) wh,
        fl = in(vreg) fl,
        fh = in(vreg) fh,
        options(pure, nomem, nostack, preserves_flags)
    );
    out
}

#[cfg(target_arch = "aarch64")]
#[inline(always)]
unsafe fn tile14_acc10_w(
    acc: std::arch::aarch64::int32x4_t,
    w: *const i16,
    fl: std::arch::aarch64::int16x8_t,
    fh: std::arch::aarch64::int16x8_t,
) -> std::arch::aarch64::int32x4_t {
    use std::arch::aarch64::*;
    let wl = vld1q_s16(w);
    let wh = vld1q_s16(w.add(8));
    let mut out = acc;
    core::arch::asm!(
        "smlal {acc:v}.4s, {wl:v}.4h, {fl:v}.4h",
        "smlal2 {acc:v}.4s, {wl:v}.8h, {fl:v}.8h",
        "smlal {acc:v}.4s, {wh:v}.4h, {fh:v}.4h",
        acc = inout(vreg) out,
        wl = in(vreg) wl,
        wh = in(vreg) wh,
        fl = in(vreg) fl,
        fh = in(vreg) fh,
        options(pure, nomem, nostack, preserves_flags)
    );
    out
}

#[cfg(target_arch = "aarch64")]
#[inline(always)]
unsafe fn tile14_acc8_w(
    acc: std::arch::aarch64::int32x4_t,
    w: *const i16,
    fl: std::arch::aarch64::int16x8_t,
) -> std::arch::aarch64::int32x4_t {
    use std::arch::aarch64::*;
    let wl = vld1q_s16(w);
    let mut out = acc;
    core::arch::asm!(
        "smlal {acc:v}.4s, {wl:v}.4h, {fl:v}.4h",
        "smlal2 {acc:v}.4s, {wl:v}.8h, {fl:v}.8h",
        acc = inout(vreg) out,
        wl = in(vreg) wl,
        fl = in(vreg) fl,
        options(pure, nomem, nostack, preserves_flags)
    );
    out
}

#[cfg(target_arch = "aarch64")]
#[inline(always)]
unsafe fn tile14_acc4_w(
    acc: std::arch::aarch64::int32x4_t,
    w: *const i16,
    fl: std::arch::aarch64::int16x8_t,
) -> std::arch::aarch64::int32x4_t {
    use std::arch::aarch64::*;
    let wl = vld1_s16(w);
    let mut out = acc;
    core::arch::asm!(
        "smlal {acc:v}.4s, {w:v}.4h, {fl:v}.4h",
        acc = inout(vreg) out,
        w = in(vreg) wl,
        fl = in(vreg) fl,
        options(pure, nomem, nostack, preserves_flags)
    );
    out
}

/// Vector dot product against four neighboring tile weight rows
/// (left2, own, right, right2), sharing each feature load and reducing all
/// four predictions together.
#[inline(always)]
fn tile14_dot4<const NF: usize, const CHROMA: bool>(
    w0: *const i16,
    feat: *const i8,
    avx2: bool,
    l32: i32,
    sh: i32,
) -> [i32; 4] {
    #[cfg(target_arch = "x86_64")]
    if avx2 {
        let mut out = unsafe { crate::x86simd::tile14_dot4::<NF>(w0, feat) };
        let bias = 1 << (sh - 1);
        for v in out.iter_mut() {
            let p = l32 + ((*v + bias) >> sh);
            *v = if CHROMA { p } else { p.clamp(0, 255) };
        }
        return out;
    }
    #[cfg(target_arch = "aarch64")]
    unsafe {
        use std::arch::aarch64::*;
        let step = 3 * TILE14_B_LEN;
        let wl = w0.add(step);
        let w1 = w0.add(2 * step);
        let w2 = w1.add(step);
        let w3 = w2.add(step);
        let full = NF / 16;
        let rem = NF % 16;
        let (mut acc0, mut acc1, mut acc2, mut acc3);
        if full > 0 {
            let f = tile14_feat16(feat);
            let (fl, fh) = tile14_widen16(f);
            acc0 = tile14_mul16(wl, fl, fh);
            acc1 = tile14_mul16(w1, fl, fh);
            acc2 = tile14_mul16(w2, fl, fh);
            acc3 = tile14_mul16(w3, fl, fh);
            for c in 1..full {
                let off = c * 16;
                let f = tile14_feat16(feat.add(off));
                let (fl, fh) = tile14_widen16(f);
                acc0 = tile14_acc16_w(acc0, wl.add(off), fl, fh);
                acc1 = tile14_acc16_w(acc1, w1.add(off), fl, fh);
                acc2 = tile14_acc16_w(acc2, w2.add(off), fl, fh);
                acc3 = tile14_acc16_w(acc3, w3.add(off), fl, fh);
            }
        } else {
            acc0 = vdupq_n_s32(0);
            acc1 = vdupq_n_s32(0);
            acc2 = vdupq_n_s32(0);
            acc3 = vdupq_n_s32(0);
        }
        let off = full * 16;
        if rem > 12 {
            let f = tile14_feat16(feat.add(off));
            let (fl, fh) = tile14_widen16(f);
            acc0 = tile14_acc16_w(acc0, wl.add(off), fl, fh);
            acc1 = tile14_acc16_w(acc1, w1.add(off), fl, fh);
            acc2 = tile14_acc16_w(acc2, w2.add(off), fl, fh);
            acc3 = tile14_acc16_w(acc3, w3.add(off), fl, fh);
        } else if rem > 8 {
            let f = tile14_feat16(feat.add(off));
            let (fl, fh) = tile14_widen16(f);
            acc0 = tile14_acc10_w(acc0, wl.add(off), fl, fh);
            acc1 = tile14_acc10_w(acc1, w1.add(off), fl, fh);
            acc2 = tile14_acc10_w(acc2, w2.add(off), fl, fh);
            acc3 = tile14_acc10_w(acc3, w3.add(off), fl, fh);
        } else if rem > 4 {
            let f = tile14_feat16(feat.add(off));
            let fl = tile14_sshll(f);
            acc0 = tile14_acc8_w(acc0, wl.add(off), fl);
            acc1 = tile14_acc8_w(acc1, w1.add(off), fl);
            acc2 = tile14_acc8_w(acc2, w2.add(off), fl);
            acc3 = tile14_acc8_w(acc3, w3.add(off), fl);
        } else if rem > 0 {
            let f = tile14_feat16(feat.add(off));
            let fl = tile14_sshll(f);
            acc0 = tile14_acc4_w(acc0, wl.add(off), fl);
            acc1 = tile14_acc4_w(acc1, w1.add(off), fl);
            acc2 = tile14_acc4_w(acc2, w2.add(off), fl);
            acc3 = tile14_acc4_w(acc3, w3.add(off), fl);
        }
        let sums = vpaddq_s32(vpaddq_s32(acc0, acc1), vpaddq_s32(acc2, acc3));
        let bias = 1 << (sh - 1);
        let shifted = vshlq_s32(
            vaddq_s32(sums, vdupq_n_s32(bias)),
            vdupq_n_s32(-sh),
        );
        let pred = vaddq_s32(vdupq_n_s32(l32), shifted);
        let clamped = if CHROMA {
            pred
        } else {
            vminq_s32(vmaxq_s32(pred, vdupq_n_s32(0)), vdupq_n_s32(255))
        };
        [
            vgetq_lane_s32::<0>(clamped),
            vgetq_lane_s32::<1>(clamped),
            vgetq_lane_s32::<2>(clamped),
            vgetq_lane_s32::<3>(clamped),
        ]
    }
    #[cfg(not(target_arch = "aarch64"))]
    {
        unsafe {
            let step = 3 * TILE14_B_LEN;
            let rows = [1usize, 2, 3, 4];
            let mut out = [0i32; 4];
            let bias = 1 << (sh - 1);
            for (j, &mul) in rows.iter().enumerate() {
                let w = w0.add(mul * step);
                let mut d = 0i32;
                for k in 0..NF {
                    d += *w.add(k) as i32 * *feat.add(k) as i32;
                }
                let v = l32 + ((d + bias) >> sh);
                out[j] = if CHROMA { v } else { v.clamp(0, 255) };
            }
            out
        }
    }
}

#[cfg(target_arch = "aarch64")]
#[inline(always)]
unsafe fn tile14_acc16_legacy(
    acc: std::arch::aarch64::int32x4_t,
    w: *const i16,
    f: std::arch::aarch64::int8x16_t,
) -> std::arch::aarch64::int32x4_t {
    use std::arch::aarch64::*;
    let fl = vmovl_s8(vget_low_s8(f));
    let fh = vmovl_s8(vget_high_s8(f));
    let wl = vld1q_s16(w);
    let wh = vld1q_s16(w.add(8));
    let mut a = acc;
    a = vmlal_s16(a, vget_low_s16(wl), vget_low_s16(fl));
    a = vmlal_high_s16(a, wl, fl);
    a = vmlal_s16(a, vget_low_s16(wh), vget_low_s16(fh));
    a = vmlal_high_s16(a, wh, fh);
    a
}

#[cfg(target_arch = "aarch64")]
#[inline(always)]
unsafe fn tile14_acc8_legacy(
    acc: std::arch::aarch64::int32x4_t,
    w: *const i16,
    f: std::arch::aarch64::int8x16_t,
) -> std::arch::aarch64::int32x4_t {
    use std::arch::aarch64::*;
    let fl = vmovl_s8(vget_low_s8(f));
    let wl = vld1q_s16(w);
    let mut a = acc;
    a = vmlal_s16(a, vget_low_s16(wl), vget_low_s16(fl));
    a = vmlal_high_s16(a, wl, fl);
    a
}

#[cfg(target_arch = "aarch64")]
#[inline(always)]
unsafe fn tile14_acc4_legacy(
    acc: std::arch::aarch64::int32x4_t,
    w: *const i16,
    f: std::arch::aarch64::int8x16_t,
) -> std::arch::aarch64::int32x4_t {
    use std::arch::aarch64::*;
    let fl = vmovl_s8(vget_low_s8(f));
    let wl = vld1_s16(w);
    vaddq_s32(acc, vmull_s16(wl, vget_low_s16(fl)))
}

/// Vector integer dot product for the small profile path.
#[inline(always)]
fn tile14_dot_legacy<const NF: usize>(
    w: *const i16,
    feat: *const i8,
    avx2: bool,
) -> i32 {
    #[cfg(target_arch = "x86_64")]
    if avx2 {
        return unsafe { crate::x86simd::tile14_dot::<NF>(w, feat) };
    }
    #[cfg(target_arch = "aarch64")]
    unsafe {
        use std::arch::aarch64::*;
        let mut acc = vdupq_n_s32(0);
        let full = NF / 16;
        for c in 0..full {
            let off = c * 16;
            let f = tile14_feat16(feat.add(off));
            acc = tile14_acc16_legacy(acc, w.add(off), f);
        }
        let off = full * 16;
        let rem = NF % 16;
        if rem > 0 {
            let f = tile14_feat16(feat.add(off));
            if rem > 8 {
                acc = tile14_acc16_legacy(acc, w.add(off), f);
            } else if rem > 4 {
                acc = tile14_acc8_legacy(acc, w.add(off), f);
            } else {
                acc = tile14_acc4_legacy(acc, w.add(off), f);
            }
        }
        vaddvq_s32(acc)
    }
    #[cfg(not(target_arch = "aarch64"))]
    {
        let mut d = 0i32;
        unsafe {
            for k in 0..NF {
                d += *w.add(k) as i32 * *feat.add(k) as i32;
            }
        }
        d
    }
}

/// Vector integer dot product for a padded tile weight row.
#[inline(always)]
fn tile14_dot<const NF: usize>(
    w: *const i16,
    feat: *const i8,
    avx2: bool,
) -> i32 {
    #[cfg(target_arch = "x86_64")]
    if avx2 {
        return unsafe { crate::x86simd::tile14_dot::<NF>(w, feat) };
    }
    #[cfg(target_arch = "aarch64")]
    unsafe {
        use std::arch::aarch64::*;
        let full = NF / 16;
        let rem = NF % 16;
        let mut acc: int32x4_t;
        if full > 0 {
            let f = tile14_feat16(feat);
            let (fl, fh) = tile14_widen16(f);
            acc = tile14_mul16(w, fl, fh);
            for c in 1..full {
                let off = c * 16;
                let f = tile14_feat16(feat.add(off));
                let (fl, fh) = tile14_widen16(f);
                acc = tile14_acc16_w(acc, w.add(off), fl, fh);
            }
        } else {
            acc = vdupq_n_s32(0);
        }
        let off = full * 16;
        if rem > 12 {
            let f = tile14_feat16(feat.add(off));
            let (fl, fh) = tile14_widen16(f);
            acc = tile14_acc16_w(acc, w.add(off), fl, fh);
        } else if rem > 8 {
            let f = tile14_feat16(feat.add(off));
            let (fl, fh) = tile14_widen16(f);
            acc = tile14_acc10_w(acc, w.add(off), fl, fh);
        } else if rem > 4 {
            let f = tile14_feat16(feat.add(off));
            let fl = tile14_sshll(f);
            acc = tile14_acc8_w(acc, w.add(off), fl);
        } else if rem > 0 {
            let f = tile14_feat16(feat.add(off));
            let fl = tile14_sshll(f);
            acc = tile14_acc4_w(acc, w.add(off), fl);
        }
        vaddvq_s32(acc)
    }
    #[cfg(not(target_arch = "aarch64"))]
    {
        let mut d = 0i32;
        unsafe {
            for k in 0..NF {
                d += *w.add(k) as i32 * *feat.add(k) as i32;
            }
        }
        d
    }
}

#[inline(always)]
fn flat_tile14_add_24(row_a: &mut [i32; TILE14_GA_LEN], row_b: &mut [i32; TILE14_B_LEN], f: *const i32, t: i32) {
    #[cfg(target_arch = "aarch64")]
    unsafe {
        use std::arch::aarch64::*;
        let tv = vdupq_n_s32(t);
        let bp = row_b.as_mut_ptr();
        let gp = row_a.as_mut_ptr();
        macro_rules! badd {
            ($idx:expr) => {{
                let p = bp.add($idx);
                vst1q_s32(p, vmlaq_s32(vld1q_s32(p), vld1q_s32(f.add($idx)), tv));
            }};
        }
        macro_rules! aadd {
            ($dst:expr, $j:expr, $fi:expr) => {{
                let p = gp.add($dst);
                vst1q_s32(p, vmlaq_s32(vld1q_s32(p), vld1q_s32(f.add($j)), $fi));
            }};
        }
        badd!(0);
        badd!(4);
        badd!(8);
        badd!(12);
        badd!(16);
        badd!(20);
        {
            let fi = vdupq_n_s32(*f.add(0));
            aadd!(0, 0, fi);
            aadd!(4, 4, fi);
            aadd!(8, 8, fi);
            aadd!(12, 12, fi);
            aadd!(16, 16, fi);
            aadd!(20, 20, fi);
        }
        {
            let fi = vdupq_n_s32(*f.add(1));
            aadd!(36, 1, fi);
            aadd!(40, 5, fi);
            aadd!(44, 9, fi);
            aadd!(48, 13, fi);
            aadd!(52, 17, fi);
            aadd!(56, 21, fi);
        }
        {
            let fi = vdupq_n_s32(*f.add(2));
            aadd!(72, 2, fi);
            aadd!(76, 6, fi);
            aadd!(80, 10, fi);
            aadd!(84, 14, fi);
            aadd!(88, 18, fi);
            aadd!(92, 22, fi);
        }
        {
            let fi = vdupq_n_s32(*f.add(3));
            aadd!(108, 3, fi);
            aadd!(112, 7, fi);
            aadd!(116, 11, fi);
            aadd!(120, 15, fi);
            aadd!(124, 19, fi);
            aadd!(128, 23, fi);
        }
        {
            let fi = vdupq_n_s32(*f.add(4));
            aadd!(140, 4, fi);
            aadd!(144, 8, fi);
            aadd!(148, 12, fi);
            aadd!(152, 16, fi);
            aadd!(156, 20, fi);
        }
        {
            let fi = vdupq_n_s32(*f.add(5));
            aadd!(172, 5, fi);
            aadd!(176, 9, fi);
            aadd!(180, 13, fi);
            aadd!(184, 17, fi);
            aadd!(188, 21, fi);
        }
        {
            let fi = vdupq_n_s32(*f.add(6));
            aadd!(204, 6, fi);
            aadd!(208, 10, fi);
            aadd!(212, 14, fi);
            aadd!(216, 18, fi);
            aadd!(220, 22, fi);
        }
        {
            let fi = vdupq_n_s32(*f.add(7));
            aadd!(236, 7, fi);
            aadd!(240, 11, fi);
            aadd!(244, 15, fi);
            aadd!(248, 19, fi);
            aadd!(252, 23, fi);
        }
        {
            let fi = vdupq_n_s32(*f.add(8));
            aadd!(264, 8, fi);
            aadd!(268, 12, fi);
            aadd!(272, 16, fi);
            aadd!(276, 20, fi);
        }
        {
            let fi = vdupq_n_s32(*f.add(9));
            aadd!(292, 9, fi);
            aadd!(296, 13, fi);
            aadd!(300, 17, fi);
            aadd!(304, 21, fi);
        }
        {
            let fi = vdupq_n_s32(*f.add(10));
            aadd!(320, 10, fi);
            aadd!(324, 14, fi);
            aadd!(328, 18, fi);
            aadd!(332, 22, fi);
        }
        {
            let fi = vdupq_n_s32(*f.add(11));
            aadd!(348, 11, fi);
            aadd!(352, 15, fi);
            aadd!(356, 19, fi);
            aadd!(360, 23, fi);
        }
        {
            let fi = vdupq_n_s32(*f.add(12));
            aadd!(372, 12, fi);
            aadd!(376, 16, fi);
            aadd!(380, 20, fi);
        }
        {
            let fi = vdupq_n_s32(*f.add(13));
            aadd!(396, 13, fi);
            aadd!(400, 17, fi);
            aadd!(404, 21, fi);
        }
        {
            let fi = vdupq_n_s32(*f.add(14));
            aadd!(420, 14, fi);
            aadd!(424, 18, fi);
            aadd!(428, 22, fi);
        }
        {
            let fi = vdupq_n_s32(*f.add(15));
            aadd!(444, 15, fi);
            aadd!(448, 19, fi);
            aadd!(452, 23, fi);
        }
        {
            let fi = vdupq_n_s32(*f.add(16));
            aadd!(464, 16, fi);
            aadd!(468, 20, fi);
        }
        {
            let fi = vdupq_n_s32(*f.add(17));
            aadd!(484, 17, fi);
            aadd!(488, 21, fi);
        }
        {
            let fi = vdupq_n_s32(*f.add(18));
            aadd!(504, 18, fi);
            aadd!(508, 22, fi);
        }
        {
            let fi = vdupq_n_s32(*f.add(19));
            aadd!(524, 19, fi);
            aadd!(528, 23, fi);
        }
        {
            let fi = vdupq_n_s32(*f.add(20));
            aadd!(540, 20, fi);
        }
        {
            let fi = vdupq_n_s32(*f.add(21));
            aadd!(556, 21, fi);
        }
        {
            let fi = vdupq_n_s32(*f.add(22));
            aadd!(572, 22, fi);
        }
        {
            let fi = vdupq_n_s32(*f.add(23));
            aadd!(588, 23, fi);
        }
    }
    #[cfg(not(target_arch = "aarch64"))]
    unsafe {
        for i in 0..24 {
            let fi = *f.add(i);
            row_b[i] += fi * t;
            let off = TILE14_GA_OFF[i];
            for j in i..24 {
                row_a[off + j - i] += fi * *f.add(j);
            }
        }
    }
}
#[inline(always)]
fn flat_tile14_add_26(row_a: &mut [i32; TILE14_GA_LEN], row_b: &mut [i32; TILE14_B_LEN], f: *const i32, t: i32) {
    #[cfg(target_arch = "aarch64")]
    unsafe {
        use std::arch::aarch64::*;
        let tv = vdupq_n_s32(t);
        let bp = row_b.as_mut_ptr();
        let gp = row_a.as_mut_ptr();
        macro_rules! badd {
            ($idx:expr) => {{
                let p = bp.add($idx);
                vst1q_s32(p, vmlaq_s32(vld1q_s32(p), vld1q_s32(f.add($idx)), tv));
            }};
        }
        macro_rules! aadd {
            ($dst:expr, $j:expr, $fi:expr) => {{
                let p = gp.add($dst);
                vst1q_s32(p, vmlaq_s32(vld1q_s32(p), vld1q_s32(f.add($j)), $fi));
            }};
        }
        badd!(0);
        badd!(4);
        badd!(8);
        badd!(12);
        badd!(16);
        badd!(20);
        badd!(24);
        {
            let fi = vdupq_n_s32(*f.add(0));
            aadd!(0, 0, fi);
            aadd!(4, 4, fi);
            aadd!(8, 8, fi);
            aadd!(12, 12, fi);
            aadd!(16, 16, fi);
            aadd!(20, 20, fi);
            aadd!(24, 24, fi);
        }
        {
            let fi = vdupq_n_s32(*f.add(1));
            aadd!(36, 1, fi);
            aadd!(40, 5, fi);
            aadd!(44, 9, fi);
            aadd!(48, 13, fi);
            aadd!(52, 17, fi);
            aadd!(56, 21, fi);
            aadd!(60, 25, fi);
        }
        {
            let fi = vdupq_n_s32(*f.add(2));
            aadd!(72, 2, fi);
            aadd!(76, 6, fi);
            aadd!(80, 10, fi);
            aadd!(84, 14, fi);
            aadd!(88, 18, fi);
            aadd!(92, 22, fi);
        }
        {
            let fi = vdupq_n_s32(*f.add(3));
            aadd!(108, 3, fi);
            aadd!(112, 7, fi);
            aadd!(116, 11, fi);
            aadd!(120, 15, fi);
            aadd!(124, 19, fi);
            aadd!(128, 23, fi);
        }
        {
            let fi = vdupq_n_s32(*f.add(4));
            aadd!(140, 4, fi);
            aadd!(144, 8, fi);
            aadd!(148, 12, fi);
            aadd!(152, 16, fi);
            aadd!(156, 20, fi);
            aadd!(160, 24, fi);
        }
        {
            let fi = vdupq_n_s32(*f.add(5));
            aadd!(172, 5, fi);
            aadd!(176, 9, fi);
            aadd!(180, 13, fi);
            aadd!(184, 17, fi);
            aadd!(188, 21, fi);
            aadd!(192, 25, fi);
        }
        {
            let fi = vdupq_n_s32(*f.add(6));
            aadd!(204, 6, fi);
            aadd!(208, 10, fi);
            aadd!(212, 14, fi);
            aadd!(216, 18, fi);
            aadd!(220, 22, fi);
        }
        {
            let fi = vdupq_n_s32(*f.add(7));
            aadd!(236, 7, fi);
            aadd!(240, 11, fi);
            aadd!(244, 15, fi);
            aadd!(248, 19, fi);
            aadd!(252, 23, fi);
        }
        {
            let fi = vdupq_n_s32(*f.add(8));
            aadd!(264, 8, fi);
            aadd!(268, 12, fi);
            aadd!(272, 16, fi);
            aadd!(276, 20, fi);
            aadd!(280, 24, fi);
        }
        {
            let fi = vdupq_n_s32(*f.add(9));
            aadd!(292, 9, fi);
            aadd!(296, 13, fi);
            aadd!(300, 17, fi);
            aadd!(304, 21, fi);
            aadd!(308, 25, fi);
        }
        {
            let fi = vdupq_n_s32(*f.add(10));
            aadd!(320, 10, fi);
            aadd!(324, 14, fi);
            aadd!(328, 18, fi);
            aadd!(332, 22, fi);
        }
        {
            let fi = vdupq_n_s32(*f.add(11));
            aadd!(348, 11, fi);
            aadd!(352, 15, fi);
            aadd!(356, 19, fi);
            aadd!(360, 23, fi);
        }
        {
            let fi = vdupq_n_s32(*f.add(12));
            aadd!(372, 12, fi);
            aadd!(376, 16, fi);
            aadd!(380, 20, fi);
            aadd!(384, 24, fi);
        }
        {
            let fi = vdupq_n_s32(*f.add(13));
            aadd!(396, 13, fi);
            aadd!(400, 17, fi);
            aadd!(404, 21, fi);
            aadd!(408, 25, fi);
        }
        {
            let fi = vdupq_n_s32(*f.add(14));
            aadd!(420, 14, fi);
            aadd!(424, 18, fi);
            aadd!(428, 22, fi);
        }
        {
            let fi = vdupq_n_s32(*f.add(15));
            aadd!(444, 15, fi);
            aadd!(448, 19, fi);
            aadd!(452, 23, fi);
        }
        {
            let fi = vdupq_n_s32(*f.add(16));
            aadd!(464, 16, fi);
            aadd!(468, 20, fi);
            aadd!(472, 24, fi);
        }
        {
            let fi = vdupq_n_s32(*f.add(17));
            aadd!(484, 17, fi);
            aadd!(488, 21, fi);
            aadd!(492, 25, fi);
        }
        {
            let fi = vdupq_n_s32(*f.add(18));
            aadd!(504, 18, fi);
            aadd!(508, 22, fi);
        }
        {
            let fi = vdupq_n_s32(*f.add(19));
            aadd!(524, 19, fi);
            aadd!(528, 23, fi);
        }
        {
            let fi = vdupq_n_s32(*f.add(20));
            aadd!(540, 20, fi);
            aadd!(544, 24, fi);
        }
        {
            let fi = vdupq_n_s32(*f.add(21));
            aadd!(556, 21, fi);
            aadd!(560, 25, fi);
        }
        {
            let fi = vdupq_n_s32(*f.add(22));
            aadd!(572, 22, fi);
        }
        {
            let fi = vdupq_n_s32(*f.add(23));
            aadd!(588, 23, fi);
        }
        {
            let fi = vdupq_n_s32(*f.add(24));
            aadd!(600, 24, fi);
        }
        {
            let fi = vdupq_n_s32(*f.add(25));
            aadd!(612, 25, fi);
        }
    }
    #[cfg(not(target_arch = "aarch64"))]
    unsafe {
        for i in 0..26 {
            let fi = *f.add(i);
            row_b[i] += fi * t;
            let off = TILE14_GA_OFF[i];
            for j in i..26 {
                row_a[off + j - i] += fi * *f.add(j);
            }
        }
    }
}
#[inline(always)]
fn flat_tile14_add_34(row_a: &mut [i32; TILE14_GA_LEN], row_b: &mut [i32; TILE14_B_LEN], f: *const i32, t: i32) {
    #[cfg(target_arch = "aarch64")]
    unsafe {
        use std::arch::aarch64::*;
        let tv = vdupq_n_s32(t);
        let bp = row_b.as_mut_ptr();
        let gp = row_a.as_mut_ptr();
        macro_rules! badd {
            ($idx:expr) => {{
                let p = bp.add($idx);
                vst1q_s32(p, vmlaq_s32(vld1q_s32(p), vld1q_s32(f.add($idx)), tv));
            }};
        }
        macro_rules! aadd {
            ($dst:expr, $j:expr, $fi:expr) => {{
                let p = gp.add($dst);
                vst1q_s32(p, vmlaq_s32(vld1q_s32(p), vld1q_s32(f.add($j)), $fi));
            }};
        }
        badd!(0);
        badd!(4);
        badd!(8);
        badd!(12);
        badd!(16);
        badd!(20);
        badd!(24);
        badd!(28);
        badd!(32);
        {
            let fi = vdupq_n_s32(*f.add(0));
            aadd!(0, 0, fi);
            aadd!(4, 4, fi);
            aadd!(8, 8, fi);
            aadd!(12, 12, fi);
            aadd!(16, 16, fi);
            aadd!(20, 20, fi);
            aadd!(24, 24, fi);
            aadd!(28, 28, fi);
            aadd!(32, 32, fi);
        }
        {
            let fi = vdupq_n_s32(*f.add(1));
            aadd!(36, 1, fi);
            aadd!(40, 5, fi);
            aadd!(44, 9, fi);
            aadd!(48, 13, fi);
            aadd!(52, 17, fi);
            aadd!(56, 21, fi);
            aadd!(60, 25, fi);
            aadd!(64, 29, fi);
            aadd!(68, 33, fi);
        }
        {
            let fi = vdupq_n_s32(*f.add(2));
            aadd!(72, 2, fi);
            aadd!(76, 6, fi);
            aadd!(80, 10, fi);
            aadd!(84, 14, fi);
            aadd!(88, 18, fi);
            aadd!(92, 22, fi);
            aadd!(96, 26, fi);
            aadd!(100, 30, fi);
        }
        {
            let fi = vdupq_n_s32(*f.add(3));
            aadd!(108, 3, fi);
            aadd!(112, 7, fi);
            aadd!(116, 11, fi);
            aadd!(120, 15, fi);
            aadd!(124, 19, fi);
            aadd!(128, 23, fi);
            aadd!(132, 27, fi);
            aadd!(136, 31, fi);
        }
        {
            let fi = vdupq_n_s32(*f.add(4));
            aadd!(140, 4, fi);
            aadd!(144, 8, fi);
            aadd!(148, 12, fi);
            aadd!(152, 16, fi);
            aadd!(156, 20, fi);
            aadd!(160, 24, fi);
            aadd!(164, 28, fi);
            aadd!(168, 32, fi);
        }
        {
            let fi = vdupq_n_s32(*f.add(5));
            aadd!(172, 5, fi);
            aadd!(176, 9, fi);
            aadd!(180, 13, fi);
            aadd!(184, 17, fi);
            aadd!(188, 21, fi);
            aadd!(192, 25, fi);
            aadd!(196, 29, fi);
            aadd!(200, 33, fi);
        }
        {
            let fi = vdupq_n_s32(*f.add(6));
            aadd!(204, 6, fi);
            aadd!(208, 10, fi);
            aadd!(212, 14, fi);
            aadd!(216, 18, fi);
            aadd!(220, 22, fi);
            aadd!(224, 26, fi);
            aadd!(228, 30, fi);
        }
        {
            let fi = vdupq_n_s32(*f.add(7));
            aadd!(236, 7, fi);
            aadd!(240, 11, fi);
            aadd!(244, 15, fi);
            aadd!(248, 19, fi);
            aadd!(252, 23, fi);
            aadd!(256, 27, fi);
            aadd!(260, 31, fi);
        }
        {
            let fi = vdupq_n_s32(*f.add(8));
            aadd!(264, 8, fi);
            aadd!(268, 12, fi);
            aadd!(272, 16, fi);
            aadd!(276, 20, fi);
            aadd!(280, 24, fi);
            aadd!(284, 28, fi);
            aadd!(288, 32, fi);
        }
        {
            let fi = vdupq_n_s32(*f.add(9));
            aadd!(292, 9, fi);
            aadd!(296, 13, fi);
            aadd!(300, 17, fi);
            aadd!(304, 21, fi);
            aadd!(308, 25, fi);
            aadd!(312, 29, fi);
            aadd!(316, 33, fi);
        }
        {
            let fi = vdupq_n_s32(*f.add(10));
            aadd!(320, 10, fi);
            aadd!(324, 14, fi);
            aadd!(328, 18, fi);
            aadd!(332, 22, fi);
            aadd!(336, 26, fi);
            aadd!(340, 30, fi);
        }
        {
            let fi = vdupq_n_s32(*f.add(11));
            aadd!(348, 11, fi);
            aadd!(352, 15, fi);
            aadd!(356, 19, fi);
            aadd!(360, 23, fi);
            aadd!(364, 27, fi);
            aadd!(368, 31, fi);
        }
        {
            let fi = vdupq_n_s32(*f.add(12));
            aadd!(372, 12, fi);
            aadd!(376, 16, fi);
            aadd!(380, 20, fi);
            aadd!(384, 24, fi);
            aadd!(388, 28, fi);
            aadd!(392, 32, fi);
        }
        {
            let fi = vdupq_n_s32(*f.add(13));
            aadd!(396, 13, fi);
            aadd!(400, 17, fi);
            aadd!(404, 21, fi);
            aadd!(408, 25, fi);
            aadd!(412, 29, fi);
            aadd!(416, 33, fi);
        }
        {
            let fi = vdupq_n_s32(*f.add(14));
            aadd!(420, 14, fi);
            aadd!(424, 18, fi);
            aadd!(428, 22, fi);
            aadd!(432, 26, fi);
            aadd!(436, 30, fi);
        }
        {
            let fi = vdupq_n_s32(*f.add(15));
            aadd!(444, 15, fi);
            aadd!(448, 19, fi);
            aadd!(452, 23, fi);
            aadd!(456, 27, fi);
            aadd!(460, 31, fi);
        }
        {
            let fi = vdupq_n_s32(*f.add(16));
            aadd!(464, 16, fi);
            aadd!(468, 20, fi);
            aadd!(472, 24, fi);
            aadd!(476, 28, fi);
            aadd!(480, 32, fi);
        }
        {
            let fi = vdupq_n_s32(*f.add(17));
            aadd!(484, 17, fi);
            aadd!(488, 21, fi);
            aadd!(492, 25, fi);
            aadd!(496, 29, fi);
            aadd!(500, 33, fi);
        }
        {
            let fi = vdupq_n_s32(*f.add(18));
            aadd!(504, 18, fi);
            aadd!(508, 22, fi);
            aadd!(512, 26, fi);
            aadd!(516, 30, fi);
        }
        {
            let fi = vdupq_n_s32(*f.add(19));
            aadd!(524, 19, fi);
            aadd!(528, 23, fi);
            aadd!(532, 27, fi);
            aadd!(536, 31, fi);
        }
        {
            let fi = vdupq_n_s32(*f.add(20));
            aadd!(540, 20, fi);
            aadd!(544, 24, fi);
            aadd!(548, 28, fi);
            aadd!(552, 32, fi);
        }
        {
            let fi = vdupq_n_s32(*f.add(21));
            aadd!(556, 21, fi);
            aadd!(560, 25, fi);
            aadd!(564, 29, fi);
            aadd!(568, 33, fi);
        }
        {
            let fi = vdupq_n_s32(*f.add(22));
            aadd!(572, 22, fi);
            aadd!(576, 26, fi);
            aadd!(580, 30, fi);
        }
        {
            let fi = vdupq_n_s32(*f.add(23));
            aadd!(588, 23, fi);
            aadd!(592, 27, fi);
            aadd!(596, 31, fi);
        }
        {
            let fi = vdupq_n_s32(*f.add(24));
            aadd!(600, 24, fi);
            aadd!(604, 28, fi);
            aadd!(608, 32, fi);
        }
        {
            let fi = vdupq_n_s32(*f.add(25));
            aadd!(612, 25, fi);
            aadd!(616, 29, fi);
            aadd!(620, 33, fi);
        }
        {
            let fi = vdupq_n_s32(*f.add(26));
            aadd!(624, 26, fi);
            aadd!(628, 30, fi);
        }
        {
            let fi = vdupq_n_s32(*f.add(27));
            aadd!(636, 27, fi);
            aadd!(640, 31, fi);
        }
        {
            let fi = vdupq_n_s32(*f.add(28));
            aadd!(644, 28, fi);
            aadd!(648, 32, fi);
        }
        {
            let fi = vdupq_n_s32(*f.add(29));
            aadd!(652, 29, fi);
            aadd!(656, 33, fi);
        }
        {
            let fi = vdupq_n_s32(*f.add(30));
            aadd!(660, 30, fi);
        }
        {
            let fi = vdupq_n_s32(*f.add(31));
            aadd!(668, 31, fi);
        }
        {
            let fi = vdupq_n_s32(*f.add(32));
            aadd!(672, 32, fi);
        }
        {
            let fi = vdupq_n_s32(*f.add(33));
            aadd!(676, 33, fi);
        }
    }
    #[cfg(not(target_arch = "aarch64"))]
    unsafe {
        for i in 0..34 {
            let fi = *f.add(i);
            row_b[i] += fi * t;
            let off = TILE14_GA_OFF[i];
            for j in i..34 {
                row_a[off + j - i] += fi * *f.add(j);
            }
        }
    }
}
#[inline(always)]
fn flat_tile14_add_35(row_a: &mut [i32; TILE14_GA_LEN], row_b: &mut [i32; TILE14_B_LEN], f: *const i32, t: i32) {
    #[cfg(target_arch = "aarch64")]
    unsafe {
        use std::arch::aarch64::*;
        let tv = vdupq_n_s32(t);
        let bp = row_b.as_mut_ptr();
        let gp = row_a.as_mut_ptr();
        macro_rules! badd {
            ($idx:expr) => {{
                let p = bp.add($idx);
                vst1q_s32(p, vmlaq_s32(vld1q_s32(p), vld1q_s32(f.add($idx)), tv));
            }};
        }
        macro_rules! aadd {
            ($dst:expr, $j:expr, $fi:expr) => {{
                let p = gp.add($dst);
                vst1q_s32(p, vmlaq_s32(vld1q_s32(p), vld1q_s32(f.add($j)), $fi));
            }};
        }
        badd!(0);
        badd!(4);
        badd!(8);
        badd!(12);
        badd!(16);
        badd!(20);
        badd!(24);
        badd!(28);
        badd!(32);
        {
            let fi = vdupq_n_s32(*f.add(0));
            aadd!(0, 0, fi);
            aadd!(4, 4, fi);
            aadd!(8, 8, fi);
            aadd!(12, 12, fi);
            aadd!(16, 16, fi);
            aadd!(20, 20, fi);
            aadd!(24, 24, fi);
            aadd!(28, 28, fi);
            aadd!(32, 32, fi);
        }
        {
            let fi = vdupq_n_s32(*f.add(1));
            aadd!(36, 1, fi);
            aadd!(40, 5, fi);
            aadd!(44, 9, fi);
            aadd!(48, 13, fi);
            aadd!(52, 17, fi);
            aadd!(56, 21, fi);
            aadd!(60, 25, fi);
            aadd!(64, 29, fi);
            aadd!(68, 33, fi);
        }
        {
            let fi = vdupq_n_s32(*f.add(2));
            aadd!(72, 2, fi);
            aadd!(76, 6, fi);
            aadd!(80, 10, fi);
            aadd!(84, 14, fi);
            aadd!(88, 18, fi);
            aadd!(92, 22, fi);
            aadd!(96, 26, fi);
            aadd!(100, 30, fi);
            aadd!(104, 34, fi);
        }
        {
            let fi = vdupq_n_s32(*f.add(3));
            aadd!(108, 3, fi);
            aadd!(112, 7, fi);
            aadd!(116, 11, fi);
            aadd!(120, 15, fi);
            aadd!(124, 19, fi);
            aadd!(128, 23, fi);
            aadd!(132, 27, fi);
            aadd!(136, 31, fi);
        }
        {
            let fi = vdupq_n_s32(*f.add(4));
            aadd!(140, 4, fi);
            aadd!(144, 8, fi);
            aadd!(148, 12, fi);
            aadd!(152, 16, fi);
            aadd!(156, 20, fi);
            aadd!(160, 24, fi);
            aadd!(164, 28, fi);
            aadd!(168, 32, fi);
        }
        {
            let fi = vdupq_n_s32(*f.add(5));
            aadd!(172, 5, fi);
            aadd!(176, 9, fi);
            aadd!(180, 13, fi);
            aadd!(184, 17, fi);
            aadd!(188, 21, fi);
            aadd!(192, 25, fi);
            aadd!(196, 29, fi);
            aadd!(200, 33, fi);
        }
        {
            let fi = vdupq_n_s32(*f.add(6));
            aadd!(204, 6, fi);
            aadd!(208, 10, fi);
            aadd!(212, 14, fi);
            aadd!(216, 18, fi);
            aadd!(220, 22, fi);
            aadd!(224, 26, fi);
            aadd!(228, 30, fi);
            aadd!(232, 34, fi);
        }
        {
            let fi = vdupq_n_s32(*f.add(7));
            aadd!(236, 7, fi);
            aadd!(240, 11, fi);
            aadd!(244, 15, fi);
            aadd!(248, 19, fi);
            aadd!(252, 23, fi);
            aadd!(256, 27, fi);
            aadd!(260, 31, fi);
        }
        {
            let fi = vdupq_n_s32(*f.add(8));
            aadd!(264, 8, fi);
            aadd!(268, 12, fi);
            aadd!(272, 16, fi);
            aadd!(276, 20, fi);
            aadd!(280, 24, fi);
            aadd!(284, 28, fi);
            aadd!(288, 32, fi);
        }
        {
            let fi = vdupq_n_s32(*f.add(9));
            aadd!(292, 9, fi);
            aadd!(296, 13, fi);
            aadd!(300, 17, fi);
            aadd!(304, 21, fi);
            aadd!(308, 25, fi);
            aadd!(312, 29, fi);
            aadd!(316, 33, fi);
        }
        {
            let fi = vdupq_n_s32(*f.add(10));
            aadd!(320, 10, fi);
            aadd!(324, 14, fi);
            aadd!(328, 18, fi);
            aadd!(332, 22, fi);
            aadd!(336, 26, fi);
            aadd!(340, 30, fi);
            aadd!(344, 34, fi);
        }
        {
            let fi = vdupq_n_s32(*f.add(11));
            aadd!(348, 11, fi);
            aadd!(352, 15, fi);
            aadd!(356, 19, fi);
            aadd!(360, 23, fi);
            aadd!(364, 27, fi);
            aadd!(368, 31, fi);
        }
        {
            let fi = vdupq_n_s32(*f.add(12));
            aadd!(372, 12, fi);
            aadd!(376, 16, fi);
            aadd!(380, 20, fi);
            aadd!(384, 24, fi);
            aadd!(388, 28, fi);
            aadd!(392, 32, fi);
        }
        {
            let fi = vdupq_n_s32(*f.add(13));
            aadd!(396, 13, fi);
            aadd!(400, 17, fi);
            aadd!(404, 21, fi);
            aadd!(408, 25, fi);
            aadd!(412, 29, fi);
            aadd!(416, 33, fi);
        }
        {
            let fi = vdupq_n_s32(*f.add(14));
            aadd!(420, 14, fi);
            aadd!(424, 18, fi);
            aadd!(428, 22, fi);
            aadd!(432, 26, fi);
            aadd!(436, 30, fi);
            aadd!(440, 34, fi);
        }
        {
            let fi = vdupq_n_s32(*f.add(15));
            aadd!(444, 15, fi);
            aadd!(448, 19, fi);
            aadd!(452, 23, fi);
            aadd!(456, 27, fi);
            aadd!(460, 31, fi);
        }
        {
            let fi = vdupq_n_s32(*f.add(16));
            aadd!(464, 16, fi);
            aadd!(468, 20, fi);
            aadd!(472, 24, fi);
            aadd!(476, 28, fi);
            aadd!(480, 32, fi);
        }
        {
            let fi = vdupq_n_s32(*f.add(17));
            aadd!(484, 17, fi);
            aadd!(488, 21, fi);
            aadd!(492, 25, fi);
            aadd!(496, 29, fi);
            aadd!(500, 33, fi);
        }
        {
            let fi = vdupq_n_s32(*f.add(18));
            aadd!(504, 18, fi);
            aadd!(508, 22, fi);
            aadd!(512, 26, fi);
            aadd!(516, 30, fi);
            aadd!(520, 34, fi);
        }
        {
            let fi = vdupq_n_s32(*f.add(19));
            aadd!(524, 19, fi);
            aadd!(528, 23, fi);
            aadd!(532, 27, fi);
            aadd!(536, 31, fi);
        }
        {
            let fi = vdupq_n_s32(*f.add(20));
            aadd!(540, 20, fi);
            aadd!(544, 24, fi);
            aadd!(548, 28, fi);
            aadd!(552, 32, fi);
        }
        {
            let fi = vdupq_n_s32(*f.add(21));
            aadd!(556, 21, fi);
            aadd!(560, 25, fi);
            aadd!(564, 29, fi);
            aadd!(568, 33, fi);
        }
        {
            let fi = vdupq_n_s32(*f.add(22));
            aadd!(572, 22, fi);
            aadd!(576, 26, fi);
            aadd!(580, 30, fi);
            aadd!(584, 34, fi);
        }
        {
            let fi = vdupq_n_s32(*f.add(23));
            aadd!(588, 23, fi);
            aadd!(592, 27, fi);
            aadd!(596, 31, fi);
        }
        {
            let fi = vdupq_n_s32(*f.add(24));
            aadd!(600, 24, fi);
            aadd!(604, 28, fi);
            aadd!(608, 32, fi);
        }
        {
            let fi = vdupq_n_s32(*f.add(25));
            aadd!(612, 25, fi);
            aadd!(616, 29, fi);
            aadd!(620, 33, fi);
        }
        {
            let fi = vdupq_n_s32(*f.add(26));
            aadd!(624, 26, fi);
            aadd!(628, 30, fi);
            aadd!(632, 34, fi);
        }
        {
            let fi = vdupq_n_s32(*f.add(27));
            aadd!(636, 27, fi);
            aadd!(640, 31, fi);
        }
        {
            let fi = vdupq_n_s32(*f.add(28));
            aadd!(644, 28, fi);
            aadd!(648, 32, fi);
        }
        {
            let fi = vdupq_n_s32(*f.add(29));
            aadd!(652, 29, fi);
            aadd!(656, 33, fi);
        }
        {
            let fi = vdupq_n_s32(*f.add(30));
            aadd!(660, 30, fi);
            aadd!(664, 34, fi);
        }
        {
            let fi = vdupq_n_s32(*f.add(31));
            aadd!(668, 31, fi);
        }
        {
            let fi = vdupq_n_s32(*f.add(32));
            aadd!(672, 32, fi);
        }
        {
            let fi = vdupq_n_s32(*f.add(33));
            aadd!(676, 33, fi);
        }
        {
            let fi = vdupq_n_s32(*f.add(34));
            aadd!(680, 34, fi);
        }
    }
    #[cfg(not(target_arch = "aarch64"))]
    unsafe {
        for i in 0..35 {
            let fi = *f.add(i);
            row_b[i] += fi * t;
            let off = TILE14_GA_OFF[i];
            for j in i..35 {
                row_a[off + j - i] += fi * *f.add(j);
            }
        }
    }
}
#[cfg(target_arch = "aarch64")]
#[inline(always)]
unsafe fn tile14_sdot(
    acc: std::arch::aarch64::int32x4_t,
    a: std::arch::aarch64::int8x16_t,
    b: std::arch::aarch64::int8x16_t,
) -> std::arch::aarch64::int32x4_t {
    #[cfg(target_feature = "dotprod")]
    {
        let mut r = acc;
        std::arch::asm!(
            "sdot {0:v}.4s, {1:v}.16b, {2:v}.16b",
            inout(vreg) r,
            in(vreg) a,
            in(vreg) b,
            options(pure, nomem, nostack, preserves_flags)
        );
        return r;
    }
    #[cfg(not(target_feature = "dotprod"))]
    {
        use std::arch::aarch64::*;
        let lo = vmull_s8(vget_low_s8(a), vget_low_s8(b));
        let hi = vmull_high_s8(a, b);
        let p0 = vpaddlq_s16(lo);
        let p1 = vpaddlq_s16(hi);
        vaddq_s32(acc, vpaddq_s32(p0, p1))
    }
}

/// Integer floor square root for tile row energy (at most 32 * 128^2).
#[inline(always)]
fn tile14_energy_isqrt(e: i32) -> i32 {
    let mut op = e.max(0) as u32;
    let mut res = 0u32;
    let mut one = 1u32 << 20;
    while one > op {
        one >>= 2;
    }
    while one != 0 {
        if op >= res + one {
            op -= res + one;
            res = (res >> 1) + one;
        } else {
            res >>= 1;
        }
        one >>= 2;
    }
    res as i32
}

/// Per-row activity weight for tile normal-equation history.
///
/// Rows with low target-residual energy are upweighted and high-energy rows
/// are downweighted. The quantized weights are powers of two around unit
/// weight 4, matched by scaling the solver ridge by 4. On the small-profile
/// red/blue channels and on large default-schedule non-region tiles, a finer
/// inverse-square-root weighting is used instead.
#[inline(always)]
pub(crate) unsafe fn tile14_activity_weight(
    ts: *const i8,
    n: usize,
    small: bool,
    ci: usize,
    inv_sqrt: bool,
) -> i32 {
    let (t, step) = if small { (11i32, 2i32) } else { (14i32, 4i32) };
    let mut e = 0i32;
    let mut q = 0usize;
    while q < n {
        let v = *ts.add(q) as i32;
        e += v * v;
        q += 1;
    }
    if inv_sqrt {
        let s = if e <= 0 { 1 } else { tile14_energy_isqrt(e) };
        return ((640 + s / 2) / s).clamp(1, 16);
    }
    if small && ci != 1 {
        let s = if e <= 0 { 1 } else { tile14_energy_isqrt(e) };
        return ((256 + s / 2) / s).clamp(1, 16);
    }
    let bits = if e == 0 { 0 } else { 32 - e.leading_zeros() as i32 };
    let sh = ((t - bits).div_euclid(step)).clamp(-2, 1);
    if sh >= 0 { 4 << sh } else { 4 >> (-sh) }
}

/// Commit one 4-lane Gram vector into the rolling ring/total history.
#[cfg(target_arch = "aarch64")]
macro_rules! tile14_commit_vec {
    ($rp:expr, $tp:expr, $off:expr, $acc:expr, $vw:expr) => {{
        let v = vmulq_n_s32($acc, $vw);
        let o = vld1q_s32(($rp).add($off));
        let t = vld1q_s32(($tp).add($off));
        vst1q_s32(($tp).add($off), vsubq_s32(vaddq_s32(t, v), o));
        vst1q_s32(($rp).add($off), v);
    }};
}

/// Grouped upper-triangle Gram accumulation for 24 features on aarch64.
/// Rows aligned to the same 4-feature boundary share each 16-byte feature
/// vector load across groups of 3-4 rows, reducing flush load traffic while
/// preserving the exact per-row accumulation order and stream output.
#[cfg(target_arch = "aarch64")]
#[inline(never)]
unsafe fn tile14_flush_gram_24(
    row_a: *mut i32,
    tot_a: *mut i32,
    feats: *const i8,
    ng: usize,
    vw: i32,
) {
    use std::arch::aarch64::*;
    let gp = row_a;
    let tap = tot_a;
    {
        let mut a_0_0 = vdupq_n_s32(0);
        let mut a_0_1 = vdupq_n_s32(0);
        let mut a_0_2 = vdupq_n_s32(0);
        let mut a_0_3 = vdupq_n_s32(0);
        let mut a_0_4 = vdupq_n_s32(0);
        let mut a_0_5 = vdupq_n_s32(0);
        let mut a_4_0 = vdupq_n_s32(0);
        let mut a_4_1 = vdupq_n_s32(0);
        let mut a_4_2 = vdupq_n_s32(0);
        let mut a_4_3 = vdupq_n_s32(0);
        let mut a_4_4 = vdupq_n_s32(0);
        let mut a_8_0 = vdupq_n_s32(0);
        let mut a_8_1 = vdupq_n_s32(0);
        let mut a_8_2 = vdupq_n_s32(0);
        let mut a_8_3 = vdupq_n_s32(0);
        let mut a_12_0 = vdupq_n_s32(0);
        let mut a_12_1 = vdupq_n_s32(0);
        let mut a_12_2 = vdupq_n_s32(0);
        for g in 0..ng {
            let block = feats.add(g * (TILE14_B_LEN * 4));
            let v0 = vld1q_s32(block.add(0) as *const i32);
            let s0 = vreinterpretq_s8_s32(v0);
            let b0 = vreinterpretq_s8_s32(vdupq_laneq_s32(v0, 0));
            a_0_0 = tile14_sdot(a_0_0, b0, s0);
            let v1 = vld1q_s32(block.add(16) as *const i32);
            let s1 = vreinterpretq_s8_s32(v1);
            let b1 = vreinterpretq_s8_s32(vdupq_laneq_s32(v1, 0));
            a_0_1 = tile14_sdot(a_0_1, b0, s1);
            a_4_0 = tile14_sdot(a_4_0, b1, s1);
            let v2 = vld1q_s32(block.add(32) as *const i32);
            let s2 = vreinterpretq_s8_s32(v2);
            let b2 = vreinterpretq_s8_s32(vdupq_laneq_s32(v2, 0));
            a_0_2 = tile14_sdot(a_0_2, b0, s2);
            a_4_1 = tile14_sdot(a_4_1, b1, s2);
            a_8_0 = tile14_sdot(a_8_0, b2, s2);
            let v3 = vld1q_s32(block.add(48) as *const i32);
            let s3 = vreinterpretq_s8_s32(v3);
            let b3 = vreinterpretq_s8_s32(vdupq_laneq_s32(v3, 0));
            a_0_3 = tile14_sdot(a_0_3, b0, s3);
            a_4_2 = tile14_sdot(a_4_2, b1, s3);
            a_8_1 = tile14_sdot(a_8_1, b2, s3);
            a_12_0 = tile14_sdot(a_12_0, b3, s3);
            let v4 = vld1q_s32(block.add(64) as *const i32);
            let s4 = vreinterpretq_s8_s32(v4);
            a_0_4 = tile14_sdot(a_0_4, b0, s4);
            a_4_3 = tile14_sdot(a_4_3, b1, s4);
            a_8_2 = tile14_sdot(a_8_2, b2, s4);
            a_12_1 = tile14_sdot(a_12_1, b3, s4);
            let v5 = vld1q_s32(block.add(80) as *const i32);
            let s5 = vreinterpretq_s8_s32(v5);
            a_0_5 = tile14_sdot(a_0_5, b0, s5);
            a_4_4 = tile14_sdot(a_4_4, b1, s5);
            a_8_3 = tile14_sdot(a_8_3, b2, s5);
            a_12_2 = tile14_sdot(a_12_2, b3, s5);
        }
        let rp_0 = gp.add(TILE14_GA_OFF[0]);
        let tp_0 = tap.add(TILE14_GA_OFF[0]);
        tile14_commit_vec!(rp_0, tp_0, 0, a_0_0, vw);
        tile14_commit_vec!(rp_0, tp_0, 4, a_0_1, vw);
        tile14_commit_vec!(rp_0, tp_0, 8, a_0_2, vw);
        tile14_commit_vec!(rp_0, tp_0, 12, a_0_3, vw);
        tile14_commit_vec!(rp_0, tp_0, 16, a_0_4, vw);
        tile14_commit_vec!(rp_0, tp_0, 20, a_0_5, vw);
        let rp_4 = gp.add(TILE14_GA_OFF[4]);
        let tp_4 = tap.add(TILE14_GA_OFF[4]);
        tile14_commit_vec!(rp_4, tp_4, 0, a_4_0, vw);
        tile14_commit_vec!(rp_4, tp_4, 4, a_4_1, vw);
        tile14_commit_vec!(rp_4, tp_4, 8, a_4_2, vw);
        tile14_commit_vec!(rp_4, tp_4, 12, a_4_3, vw);
        tile14_commit_vec!(rp_4, tp_4, 16, a_4_4, vw);
        let rp_8 = gp.add(TILE14_GA_OFF[8]);
        let tp_8 = tap.add(TILE14_GA_OFF[8]);
        tile14_commit_vec!(rp_8, tp_8, 0, a_8_0, vw);
        tile14_commit_vec!(rp_8, tp_8, 4, a_8_1, vw);
        tile14_commit_vec!(rp_8, tp_8, 8, a_8_2, vw);
        tile14_commit_vec!(rp_8, tp_8, 12, a_8_3, vw);
        let rp_12 = gp.add(TILE14_GA_OFF[12]);
        let tp_12 = tap.add(TILE14_GA_OFF[12]);
        tile14_commit_vec!(rp_12, tp_12, 0, a_12_0, vw);
        tile14_commit_vec!(rp_12, tp_12, 4, a_12_1, vw);
        tile14_commit_vec!(rp_12, tp_12, 8, a_12_2, vw);
    }
    {
        let mut a_16_0 = vdupq_n_s32(0);
        let mut a_16_1 = vdupq_n_s32(0);
        let mut a_20_0 = vdupq_n_s32(0);
        for g in 0..ng {
            let block = feats.add(g * (TILE14_B_LEN * 4));
            let v4 = vld1q_s32(block.add(64) as *const i32);
            let s4 = vreinterpretq_s8_s32(v4);
            let b4 = vreinterpretq_s8_s32(vdupq_laneq_s32(v4, 0));
            a_16_0 = tile14_sdot(a_16_0, b4, s4);
            let v5 = vld1q_s32(block.add(80) as *const i32);
            let s5 = vreinterpretq_s8_s32(v5);
            let b5 = vreinterpretq_s8_s32(vdupq_laneq_s32(v5, 0));
            a_16_1 = tile14_sdot(a_16_1, b4, s5);
            a_20_0 = tile14_sdot(a_20_0, b5, s5);
        }
        let rp_16 = gp.add(TILE14_GA_OFF[16]);
        let tp_16 = tap.add(TILE14_GA_OFF[16]);
        tile14_commit_vec!(rp_16, tp_16, 0, a_16_0, vw);
        tile14_commit_vec!(rp_16, tp_16, 4, a_16_1, vw);
        let rp_20 = gp.add(TILE14_GA_OFF[20]);
        let tp_20 = tap.add(TILE14_GA_OFF[20]);
        tile14_commit_vec!(rp_20, tp_20, 0, a_20_0, vw);
    }
    {
        let mut a_1_0 = vdupq_n_s32(0);
        let mut a_1_1 = vdupq_n_s32(0);
        let mut a_1_2 = vdupq_n_s32(0);
        let mut a_1_3 = vdupq_n_s32(0);
        let mut a_1_4 = vdupq_n_s32(0);
        let mut a_1_5 = vdupq_n_s32(0);
        let mut a_5_0 = vdupq_n_s32(0);
        let mut a_5_1 = vdupq_n_s32(0);
        let mut a_5_2 = vdupq_n_s32(0);
        let mut a_5_3 = vdupq_n_s32(0);
        let mut a_5_4 = vdupq_n_s32(0);
        let mut a_9_0 = vdupq_n_s32(0);
        let mut a_9_1 = vdupq_n_s32(0);
        let mut a_9_2 = vdupq_n_s32(0);
        let mut a_9_3 = vdupq_n_s32(0);
        let mut a_13_0 = vdupq_n_s32(0);
        let mut a_13_1 = vdupq_n_s32(0);
        let mut a_13_2 = vdupq_n_s32(0);
        for g in 0..ng {
            let block = feats.add(g * (TILE14_B_LEN * 4));
            let v0 = vld1q_s32(block.add(4) as *const i32);
            let s0 = vreinterpretq_s8_s32(v0);
            let b0 = vreinterpretq_s8_s32(vdupq_laneq_s32(v0, 0));
            a_1_0 = tile14_sdot(a_1_0, b0, s0);
            let v1 = vld1q_s32(block.add(20) as *const i32);
            let s1 = vreinterpretq_s8_s32(v1);
            let b1 = vreinterpretq_s8_s32(vdupq_laneq_s32(v1, 0));
            a_1_1 = tile14_sdot(a_1_1, b0, s1);
            a_5_0 = tile14_sdot(a_5_0, b1, s1);
            let v2 = vld1q_s32(block.add(36) as *const i32);
            let s2 = vreinterpretq_s8_s32(v2);
            let b2 = vreinterpretq_s8_s32(vdupq_laneq_s32(v2, 0));
            a_1_2 = tile14_sdot(a_1_2, b0, s2);
            a_5_1 = tile14_sdot(a_5_1, b1, s2);
            a_9_0 = tile14_sdot(a_9_0, b2, s2);
            let v3 = vld1q_s32(block.add(52) as *const i32);
            let s3 = vreinterpretq_s8_s32(v3);
            let b3 = vreinterpretq_s8_s32(vdupq_laneq_s32(v3, 0));
            a_1_3 = tile14_sdot(a_1_3, b0, s3);
            a_5_2 = tile14_sdot(a_5_2, b1, s3);
            a_9_1 = tile14_sdot(a_9_1, b2, s3);
            a_13_0 = tile14_sdot(a_13_0, b3, s3);
            let v4 = vld1q_s32(block.add(68) as *const i32);
            let s4 = vreinterpretq_s8_s32(v4);
            a_1_4 = tile14_sdot(a_1_4, b0, s4);
            a_5_3 = tile14_sdot(a_5_3, b1, s4);
            a_9_2 = tile14_sdot(a_9_2, b2, s4);
            a_13_1 = tile14_sdot(a_13_1, b3, s4);
            let v5 = vld1q_s32(block.add(84) as *const i32);
            let s5 = vreinterpretq_s8_s32(v5);
            a_1_5 = tile14_sdot(a_1_5, b0, s5);
            a_5_4 = tile14_sdot(a_5_4, b1, s5);
            a_9_3 = tile14_sdot(a_9_3, b2, s5);
            a_13_2 = tile14_sdot(a_13_2, b3, s5);
        }
        let rp_1 = gp.add(TILE14_GA_OFF[1]);
        let tp_1 = tap.add(TILE14_GA_OFF[1]);
        tile14_commit_vec!(rp_1, tp_1, 0, a_1_0, vw);
        tile14_commit_vec!(rp_1, tp_1, 4, a_1_1, vw);
        tile14_commit_vec!(rp_1, tp_1, 8, a_1_2, vw);
        tile14_commit_vec!(rp_1, tp_1, 12, a_1_3, vw);
        tile14_commit_vec!(rp_1, tp_1, 16, a_1_4, vw);
        tile14_commit_vec!(rp_1, tp_1, 20, a_1_5, vw);
        let rp_5 = gp.add(TILE14_GA_OFF[5]);
        let tp_5 = tap.add(TILE14_GA_OFF[5]);
        tile14_commit_vec!(rp_5, tp_5, 0, a_5_0, vw);
        tile14_commit_vec!(rp_5, tp_5, 4, a_5_1, vw);
        tile14_commit_vec!(rp_5, tp_5, 8, a_5_2, vw);
        tile14_commit_vec!(rp_5, tp_5, 12, a_5_3, vw);
        tile14_commit_vec!(rp_5, tp_5, 16, a_5_4, vw);
        let rp_9 = gp.add(TILE14_GA_OFF[9]);
        let tp_9 = tap.add(TILE14_GA_OFF[9]);
        tile14_commit_vec!(rp_9, tp_9, 0, a_9_0, vw);
        tile14_commit_vec!(rp_9, tp_9, 4, a_9_1, vw);
        tile14_commit_vec!(rp_9, tp_9, 8, a_9_2, vw);
        tile14_commit_vec!(rp_9, tp_9, 12, a_9_3, vw);
        let rp_13 = gp.add(TILE14_GA_OFF[13]);
        let tp_13 = tap.add(TILE14_GA_OFF[13]);
        tile14_commit_vec!(rp_13, tp_13, 0, a_13_0, vw);
        tile14_commit_vec!(rp_13, tp_13, 4, a_13_1, vw);
        tile14_commit_vec!(rp_13, tp_13, 8, a_13_2, vw);
    }
    {
        let mut a_17_0 = vdupq_n_s32(0);
        let mut a_17_1 = vdupq_n_s32(0);
        let mut a_21_0 = vdupq_n_s32(0);
        for g in 0..ng {
            let block = feats.add(g * (TILE14_B_LEN * 4));
            let v4 = vld1q_s32(block.add(68) as *const i32);
            let s4 = vreinterpretq_s8_s32(v4);
            let b4 = vreinterpretq_s8_s32(vdupq_laneq_s32(v4, 0));
            a_17_0 = tile14_sdot(a_17_0, b4, s4);
            let v5 = vld1q_s32(block.add(84) as *const i32);
            let s5 = vreinterpretq_s8_s32(v5);
            let b5 = vreinterpretq_s8_s32(vdupq_laneq_s32(v5, 0));
            a_17_1 = tile14_sdot(a_17_1, b4, s5);
            a_21_0 = tile14_sdot(a_21_0, b5, s5);
        }
        let rp_17 = gp.add(TILE14_GA_OFF[17]);
        let tp_17 = tap.add(TILE14_GA_OFF[17]);
        tile14_commit_vec!(rp_17, tp_17, 0, a_17_0, vw);
        tile14_commit_vec!(rp_17, tp_17, 4, a_17_1, vw);
        let rp_21 = gp.add(TILE14_GA_OFF[21]);
        let tp_21 = tap.add(TILE14_GA_OFF[21]);
        tile14_commit_vec!(rp_21, tp_21, 0, a_21_0, vw);
    }
    {
        let mut a_2_0 = vdupq_n_s32(0);
        let mut a_2_1 = vdupq_n_s32(0);
        let mut a_2_2 = vdupq_n_s32(0);
        let mut a_2_3 = vdupq_n_s32(0);
        let mut a_2_4 = vdupq_n_s32(0);
        let mut a_2_5 = vdupq_n_s32(0);
        let mut a_6_0 = vdupq_n_s32(0);
        let mut a_6_1 = vdupq_n_s32(0);
        let mut a_6_2 = vdupq_n_s32(0);
        let mut a_6_3 = vdupq_n_s32(0);
        let mut a_6_4 = vdupq_n_s32(0);
        let mut a_10_0 = vdupq_n_s32(0);
        let mut a_10_1 = vdupq_n_s32(0);
        let mut a_10_2 = vdupq_n_s32(0);
        let mut a_10_3 = vdupq_n_s32(0);
        let mut a_14_0 = vdupq_n_s32(0);
        let mut a_14_1 = vdupq_n_s32(0);
        let mut a_14_2 = vdupq_n_s32(0);
        for g in 0..ng {
            let block = feats.add(g * (TILE14_B_LEN * 4));
            let v0 = vld1q_s32(block.add(8) as *const i32);
            let s0 = vreinterpretq_s8_s32(v0);
            let b0 = vreinterpretq_s8_s32(vdupq_laneq_s32(v0, 0));
            a_2_0 = tile14_sdot(a_2_0, b0, s0);
            let v1 = vld1q_s32(block.add(24) as *const i32);
            let s1 = vreinterpretq_s8_s32(v1);
            let b1 = vreinterpretq_s8_s32(vdupq_laneq_s32(v1, 0));
            a_2_1 = tile14_sdot(a_2_1, b0, s1);
            a_6_0 = tile14_sdot(a_6_0, b1, s1);
            let v2 = vld1q_s32(block.add(40) as *const i32);
            let s2 = vreinterpretq_s8_s32(v2);
            let b2 = vreinterpretq_s8_s32(vdupq_laneq_s32(v2, 0));
            a_2_2 = tile14_sdot(a_2_2, b0, s2);
            a_6_1 = tile14_sdot(a_6_1, b1, s2);
            a_10_0 = tile14_sdot(a_10_0, b2, s2);
            let v3 = vld1q_s32(block.add(56) as *const i32);
            let s3 = vreinterpretq_s8_s32(v3);
            let b3 = vreinterpretq_s8_s32(vdupq_laneq_s32(v3, 0));
            a_2_3 = tile14_sdot(a_2_3, b0, s3);
            a_6_2 = tile14_sdot(a_6_2, b1, s3);
            a_10_1 = tile14_sdot(a_10_1, b2, s3);
            a_14_0 = tile14_sdot(a_14_0, b3, s3);
            let v4 = vld1q_s32(block.add(72) as *const i32);
            let s4 = vreinterpretq_s8_s32(v4);
            a_2_4 = tile14_sdot(a_2_4, b0, s4);
            a_6_3 = tile14_sdot(a_6_3, b1, s4);
            a_10_2 = tile14_sdot(a_10_2, b2, s4);
            a_14_1 = tile14_sdot(a_14_1, b3, s4);
            let v5 = vld1q_s32(block.add(88) as *const i32);
            let s5 = vreinterpretq_s8_s32(v5);
            a_2_5 = tile14_sdot(a_2_5, b0, s5);
            a_6_4 = tile14_sdot(a_6_4, b1, s5);
            a_10_3 = tile14_sdot(a_10_3, b2, s5);
            a_14_2 = tile14_sdot(a_14_2, b3, s5);
        }
        let rp_2 = gp.add(TILE14_GA_OFF[2]);
        let tp_2 = tap.add(TILE14_GA_OFF[2]);
        tile14_commit_vec!(rp_2, tp_2, 0, a_2_0, vw);
        tile14_commit_vec!(rp_2, tp_2, 4, a_2_1, vw);
        tile14_commit_vec!(rp_2, tp_2, 8, a_2_2, vw);
        tile14_commit_vec!(rp_2, tp_2, 12, a_2_3, vw);
        tile14_commit_vec!(rp_2, tp_2, 16, a_2_4, vw);
        tile14_commit_vec!(rp_2, tp_2, 20, a_2_5, vw);
        let rp_6 = gp.add(TILE14_GA_OFF[6]);
        let tp_6 = tap.add(TILE14_GA_OFF[6]);
        tile14_commit_vec!(rp_6, tp_6, 0, a_6_0, vw);
        tile14_commit_vec!(rp_6, tp_6, 4, a_6_1, vw);
        tile14_commit_vec!(rp_6, tp_6, 8, a_6_2, vw);
        tile14_commit_vec!(rp_6, tp_6, 12, a_6_3, vw);
        tile14_commit_vec!(rp_6, tp_6, 16, a_6_4, vw);
        let rp_10 = gp.add(TILE14_GA_OFF[10]);
        let tp_10 = tap.add(TILE14_GA_OFF[10]);
        tile14_commit_vec!(rp_10, tp_10, 0, a_10_0, vw);
        tile14_commit_vec!(rp_10, tp_10, 4, a_10_1, vw);
        tile14_commit_vec!(rp_10, tp_10, 8, a_10_2, vw);
        tile14_commit_vec!(rp_10, tp_10, 12, a_10_3, vw);
        let rp_14 = gp.add(TILE14_GA_OFF[14]);
        let tp_14 = tap.add(TILE14_GA_OFF[14]);
        tile14_commit_vec!(rp_14, tp_14, 0, a_14_0, vw);
        tile14_commit_vec!(rp_14, tp_14, 4, a_14_1, vw);
        tile14_commit_vec!(rp_14, tp_14, 8, a_14_2, vw);
    }
    {
        let mut a_18_0 = vdupq_n_s32(0);
        let mut a_18_1 = vdupq_n_s32(0);
        let mut a_22_0 = vdupq_n_s32(0);
        for g in 0..ng {
            let block = feats.add(g * (TILE14_B_LEN * 4));
            let v4 = vld1q_s32(block.add(72) as *const i32);
            let s4 = vreinterpretq_s8_s32(v4);
            let b4 = vreinterpretq_s8_s32(vdupq_laneq_s32(v4, 0));
            a_18_0 = tile14_sdot(a_18_0, b4, s4);
            let v5 = vld1q_s32(block.add(88) as *const i32);
            let s5 = vreinterpretq_s8_s32(v5);
            let b5 = vreinterpretq_s8_s32(vdupq_laneq_s32(v5, 0));
            a_18_1 = tile14_sdot(a_18_1, b4, s5);
            a_22_0 = tile14_sdot(a_22_0, b5, s5);
        }
        let rp_18 = gp.add(TILE14_GA_OFF[18]);
        let tp_18 = tap.add(TILE14_GA_OFF[18]);
        tile14_commit_vec!(rp_18, tp_18, 0, a_18_0, vw);
        tile14_commit_vec!(rp_18, tp_18, 4, a_18_1, vw);
        let rp_22 = gp.add(TILE14_GA_OFF[22]);
        let tp_22 = tap.add(TILE14_GA_OFF[22]);
        tile14_commit_vec!(rp_22, tp_22, 0, a_22_0, vw);
    }
    {
        let mut a_3_0 = vdupq_n_s32(0);
        let mut a_3_1 = vdupq_n_s32(0);
        let mut a_3_2 = vdupq_n_s32(0);
        let mut a_3_3 = vdupq_n_s32(0);
        let mut a_3_4 = vdupq_n_s32(0);
        let mut a_3_5 = vdupq_n_s32(0);
        let mut a_7_0 = vdupq_n_s32(0);
        let mut a_7_1 = vdupq_n_s32(0);
        let mut a_7_2 = vdupq_n_s32(0);
        let mut a_7_3 = vdupq_n_s32(0);
        let mut a_7_4 = vdupq_n_s32(0);
        let mut a_11_0 = vdupq_n_s32(0);
        let mut a_11_1 = vdupq_n_s32(0);
        let mut a_11_2 = vdupq_n_s32(0);
        let mut a_11_3 = vdupq_n_s32(0);
        let mut a_15_0 = vdupq_n_s32(0);
        let mut a_15_1 = vdupq_n_s32(0);
        let mut a_15_2 = vdupq_n_s32(0);
        for g in 0..ng {
            let block = feats.add(g * (TILE14_B_LEN * 4));
            let v0 = vld1q_s32(block.add(12) as *const i32);
            let s0 = vreinterpretq_s8_s32(v0);
            let b0 = vreinterpretq_s8_s32(vdupq_laneq_s32(v0, 0));
            a_3_0 = tile14_sdot(a_3_0, b0, s0);
            let v1 = vld1q_s32(block.add(28) as *const i32);
            let s1 = vreinterpretq_s8_s32(v1);
            let b1 = vreinterpretq_s8_s32(vdupq_laneq_s32(v1, 0));
            a_3_1 = tile14_sdot(a_3_1, b0, s1);
            a_7_0 = tile14_sdot(a_7_0, b1, s1);
            let v2 = vld1q_s32(block.add(44) as *const i32);
            let s2 = vreinterpretq_s8_s32(v2);
            let b2 = vreinterpretq_s8_s32(vdupq_laneq_s32(v2, 0));
            a_3_2 = tile14_sdot(a_3_2, b0, s2);
            a_7_1 = tile14_sdot(a_7_1, b1, s2);
            a_11_0 = tile14_sdot(a_11_0, b2, s2);
            let v3 = vld1q_s32(block.add(60) as *const i32);
            let s3 = vreinterpretq_s8_s32(v3);
            let b3 = vreinterpretq_s8_s32(vdupq_laneq_s32(v3, 0));
            a_3_3 = tile14_sdot(a_3_3, b0, s3);
            a_7_2 = tile14_sdot(a_7_2, b1, s3);
            a_11_1 = tile14_sdot(a_11_1, b2, s3);
            a_15_0 = tile14_sdot(a_15_0, b3, s3);
            let v4 = vld1q_s32(block.add(76) as *const i32);
            let s4 = vreinterpretq_s8_s32(v4);
            a_3_4 = tile14_sdot(a_3_4, b0, s4);
            a_7_3 = tile14_sdot(a_7_3, b1, s4);
            a_11_2 = tile14_sdot(a_11_2, b2, s4);
            a_15_1 = tile14_sdot(a_15_1, b3, s4);
            let v5 = vld1q_s32(block.add(92) as *const i32);
            let s5 = vreinterpretq_s8_s32(v5);
            a_3_5 = tile14_sdot(a_3_5, b0, s5);
            a_7_4 = tile14_sdot(a_7_4, b1, s5);
            a_11_3 = tile14_sdot(a_11_3, b2, s5);
            a_15_2 = tile14_sdot(a_15_2, b3, s5);
        }
        let rp_3 = gp.add(TILE14_GA_OFF[3]);
        let tp_3 = tap.add(TILE14_GA_OFF[3]);
        tile14_commit_vec!(rp_3, tp_3, 0, a_3_0, vw);
        tile14_commit_vec!(rp_3, tp_3, 4, a_3_1, vw);
        tile14_commit_vec!(rp_3, tp_3, 8, a_3_2, vw);
        tile14_commit_vec!(rp_3, tp_3, 12, a_3_3, vw);
        tile14_commit_vec!(rp_3, tp_3, 16, a_3_4, vw);
        tile14_commit_vec!(rp_3, tp_3, 20, a_3_5, vw);
        let rp_7 = gp.add(TILE14_GA_OFF[7]);
        let tp_7 = tap.add(TILE14_GA_OFF[7]);
        tile14_commit_vec!(rp_7, tp_7, 0, a_7_0, vw);
        tile14_commit_vec!(rp_7, tp_7, 4, a_7_1, vw);
        tile14_commit_vec!(rp_7, tp_7, 8, a_7_2, vw);
        tile14_commit_vec!(rp_7, tp_7, 12, a_7_3, vw);
        tile14_commit_vec!(rp_7, tp_7, 16, a_7_4, vw);
        let rp_11 = gp.add(TILE14_GA_OFF[11]);
        let tp_11 = tap.add(TILE14_GA_OFF[11]);
        tile14_commit_vec!(rp_11, tp_11, 0, a_11_0, vw);
        tile14_commit_vec!(rp_11, tp_11, 4, a_11_1, vw);
        tile14_commit_vec!(rp_11, tp_11, 8, a_11_2, vw);
        tile14_commit_vec!(rp_11, tp_11, 12, a_11_3, vw);
        let rp_15 = gp.add(TILE14_GA_OFF[15]);
        let tp_15 = tap.add(TILE14_GA_OFF[15]);
        tile14_commit_vec!(rp_15, tp_15, 0, a_15_0, vw);
        tile14_commit_vec!(rp_15, tp_15, 4, a_15_1, vw);
        tile14_commit_vec!(rp_15, tp_15, 8, a_15_2, vw);
    }
    {
        let mut a_19_0 = vdupq_n_s32(0);
        let mut a_19_1 = vdupq_n_s32(0);
        let mut a_23_0 = vdupq_n_s32(0);
        for g in 0..ng {
            let block = feats.add(g * (TILE14_B_LEN * 4));
            let v4 = vld1q_s32(block.add(76) as *const i32);
            let s4 = vreinterpretq_s8_s32(v4);
            let b4 = vreinterpretq_s8_s32(vdupq_laneq_s32(v4, 0));
            a_19_0 = tile14_sdot(a_19_0, b4, s4);
            let v5 = vld1q_s32(block.add(92) as *const i32);
            let s5 = vreinterpretq_s8_s32(v5);
            let b5 = vreinterpretq_s8_s32(vdupq_laneq_s32(v5, 0));
            a_19_1 = tile14_sdot(a_19_1, b4, s5);
            a_23_0 = tile14_sdot(a_23_0, b5, s5);
        }
        let rp_19 = gp.add(TILE14_GA_OFF[19]);
        let tp_19 = tap.add(TILE14_GA_OFF[19]);
        tile14_commit_vec!(rp_19, tp_19, 0, a_19_0, vw);
        tile14_commit_vec!(rp_19, tp_19, 4, a_19_1, vw);
        let rp_23 = gp.add(TILE14_GA_OFF[23]);
        let tp_23 = tap.add(TILE14_GA_OFF[23]);
        tile14_commit_vec!(rp_23, tp_23, 0, a_23_0, vw);
    }
}

/// Grouped upper-triangle Gram accumulation for 26 features on aarch64.
/// Rows aligned to the same 4-feature boundary share each 16-byte feature
/// vector load across groups of 3-4 rows, reducing flush load traffic while
/// preserving the exact per-row accumulation order and stream output.
#[cfg(target_arch = "aarch64")]
#[inline(never)]
unsafe fn tile14_flush_gram_26(
    row_a: *mut i32,
    tot_a: *mut i32,
    feats: *const i8,
    ng: usize,
    vw: i32,
) {
    use std::arch::aarch64::*;
    let gp = row_a;
    let tap = tot_a;
    {
        let mut a_0_0 = vdupq_n_s32(0);
        let mut a_0_1 = vdupq_n_s32(0);
        let mut a_0_2 = vdupq_n_s32(0);
        let mut a_0_3 = vdupq_n_s32(0);
        let mut a_0_4 = vdupq_n_s32(0);
        let mut a_0_5 = vdupq_n_s32(0);
        let mut a_0_6 = vdupq_n_s32(0);
        let mut a_4_0 = vdupq_n_s32(0);
        let mut a_4_1 = vdupq_n_s32(0);
        let mut a_4_2 = vdupq_n_s32(0);
        let mut a_4_3 = vdupq_n_s32(0);
        let mut a_4_4 = vdupq_n_s32(0);
        let mut a_4_5 = vdupq_n_s32(0);
        let mut a_8_0 = vdupq_n_s32(0);
        let mut a_8_1 = vdupq_n_s32(0);
        let mut a_8_2 = vdupq_n_s32(0);
        let mut a_8_3 = vdupq_n_s32(0);
        let mut a_8_4 = vdupq_n_s32(0);
        let mut a_12_0 = vdupq_n_s32(0);
        let mut a_12_1 = vdupq_n_s32(0);
        let mut a_12_2 = vdupq_n_s32(0);
        let mut a_12_3 = vdupq_n_s32(0);
        for g in 0..ng {
            let block = feats.add(g * (TILE14_B_LEN * 4));
            let v0 = vld1q_s32(block.add(0) as *const i32);
            let s0 = vreinterpretq_s8_s32(v0);
            let b0 = vreinterpretq_s8_s32(vdupq_laneq_s32(v0, 0));
            a_0_0 = tile14_sdot(a_0_0, b0, s0);
            let v1 = vld1q_s32(block.add(16) as *const i32);
            let s1 = vreinterpretq_s8_s32(v1);
            let b1 = vreinterpretq_s8_s32(vdupq_laneq_s32(v1, 0));
            a_0_1 = tile14_sdot(a_0_1, b0, s1);
            a_4_0 = tile14_sdot(a_4_0, b1, s1);
            let v2 = vld1q_s32(block.add(32) as *const i32);
            let s2 = vreinterpretq_s8_s32(v2);
            let b2 = vreinterpretq_s8_s32(vdupq_laneq_s32(v2, 0));
            a_0_2 = tile14_sdot(a_0_2, b0, s2);
            a_4_1 = tile14_sdot(a_4_1, b1, s2);
            a_8_0 = tile14_sdot(a_8_0, b2, s2);
            let v3 = vld1q_s32(block.add(48) as *const i32);
            let s3 = vreinterpretq_s8_s32(v3);
            let b3 = vreinterpretq_s8_s32(vdupq_laneq_s32(v3, 0));
            a_0_3 = tile14_sdot(a_0_3, b0, s3);
            a_4_2 = tile14_sdot(a_4_2, b1, s3);
            a_8_1 = tile14_sdot(a_8_1, b2, s3);
            a_12_0 = tile14_sdot(a_12_0, b3, s3);
            let v4 = vld1q_s32(block.add(64) as *const i32);
            let s4 = vreinterpretq_s8_s32(v4);
            a_0_4 = tile14_sdot(a_0_4, b0, s4);
            a_4_3 = tile14_sdot(a_4_3, b1, s4);
            a_8_2 = tile14_sdot(a_8_2, b2, s4);
            a_12_1 = tile14_sdot(a_12_1, b3, s4);
            let v5 = vld1q_s32(block.add(80) as *const i32);
            let s5 = vreinterpretq_s8_s32(v5);
            a_0_5 = tile14_sdot(a_0_5, b0, s5);
            a_4_4 = tile14_sdot(a_4_4, b1, s5);
            a_8_3 = tile14_sdot(a_8_3, b2, s5);
            a_12_2 = tile14_sdot(a_12_2, b3, s5);
            let v6 = vld1q_s32(block.add(96) as *const i32);
            let s6 = vreinterpretq_s8_s32(v6);
            a_0_6 = tile14_sdot(a_0_6, b0, s6);
            a_4_5 = tile14_sdot(a_4_5, b1, s6);
            a_8_4 = tile14_sdot(a_8_4, b2, s6);
            a_12_3 = tile14_sdot(a_12_3, b3, s6);
        }
        let rp_0 = gp.add(TILE14_GA_OFF[0]);
        let tp_0 = tap.add(TILE14_GA_OFF[0]);
        tile14_commit_vec!(rp_0, tp_0, 0, a_0_0, vw);
        tile14_commit_vec!(rp_0, tp_0, 4, a_0_1, vw);
        tile14_commit_vec!(rp_0, tp_0, 8, a_0_2, vw);
        tile14_commit_vec!(rp_0, tp_0, 12, a_0_3, vw);
        tile14_commit_vec!(rp_0, tp_0, 16, a_0_4, vw);
        tile14_commit_vec!(rp_0, tp_0, 20, a_0_5, vw);
        tile14_commit_vec!(rp_0, tp_0, 24, a_0_6, vw);
        let rp_4 = gp.add(TILE14_GA_OFF[4]);
        let tp_4 = tap.add(TILE14_GA_OFF[4]);
        tile14_commit_vec!(rp_4, tp_4, 0, a_4_0, vw);
        tile14_commit_vec!(rp_4, tp_4, 4, a_4_1, vw);
        tile14_commit_vec!(rp_4, tp_4, 8, a_4_2, vw);
        tile14_commit_vec!(rp_4, tp_4, 12, a_4_3, vw);
        tile14_commit_vec!(rp_4, tp_4, 16, a_4_4, vw);
        tile14_commit_vec!(rp_4, tp_4, 20, a_4_5, vw);
        let rp_8 = gp.add(TILE14_GA_OFF[8]);
        let tp_8 = tap.add(TILE14_GA_OFF[8]);
        tile14_commit_vec!(rp_8, tp_8, 0, a_8_0, vw);
        tile14_commit_vec!(rp_8, tp_8, 4, a_8_1, vw);
        tile14_commit_vec!(rp_8, tp_8, 8, a_8_2, vw);
        tile14_commit_vec!(rp_8, tp_8, 12, a_8_3, vw);
        tile14_commit_vec!(rp_8, tp_8, 16, a_8_4, vw);
        let rp_12 = gp.add(TILE14_GA_OFF[12]);
        let tp_12 = tap.add(TILE14_GA_OFF[12]);
        tile14_commit_vec!(rp_12, tp_12, 0, a_12_0, vw);
        tile14_commit_vec!(rp_12, tp_12, 4, a_12_1, vw);
        tile14_commit_vec!(rp_12, tp_12, 8, a_12_2, vw);
        tile14_commit_vec!(rp_12, tp_12, 12, a_12_3, vw);
    }
    {
        let mut a_16_0 = vdupq_n_s32(0);
        let mut a_16_1 = vdupq_n_s32(0);
        let mut a_16_2 = vdupq_n_s32(0);
        let mut a_20_0 = vdupq_n_s32(0);
        let mut a_20_1 = vdupq_n_s32(0);
        let mut a_24_0 = vdupq_n_s32(0);
        for g in 0..ng {
            let block = feats.add(g * (TILE14_B_LEN * 4));
            let v4 = vld1q_s32(block.add(64) as *const i32);
            let s4 = vreinterpretq_s8_s32(v4);
            let b4 = vreinterpretq_s8_s32(vdupq_laneq_s32(v4, 0));
            a_16_0 = tile14_sdot(a_16_0, b4, s4);
            let v5 = vld1q_s32(block.add(80) as *const i32);
            let s5 = vreinterpretq_s8_s32(v5);
            let b5 = vreinterpretq_s8_s32(vdupq_laneq_s32(v5, 0));
            a_16_1 = tile14_sdot(a_16_1, b4, s5);
            a_20_0 = tile14_sdot(a_20_0, b5, s5);
            let v6 = vld1q_s32(block.add(96) as *const i32);
            let s6 = vreinterpretq_s8_s32(v6);
            let b6 = vreinterpretq_s8_s32(vdupq_laneq_s32(v6, 0));
            a_16_2 = tile14_sdot(a_16_2, b4, s6);
            a_20_1 = tile14_sdot(a_20_1, b5, s6);
            a_24_0 = tile14_sdot(a_24_0, b6, s6);
        }
        let rp_16 = gp.add(TILE14_GA_OFF[16]);
        let tp_16 = tap.add(TILE14_GA_OFF[16]);
        tile14_commit_vec!(rp_16, tp_16, 0, a_16_0, vw);
        tile14_commit_vec!(rp_16, tp_16, 4, a_16_1, vw);
        tile14_commit_vec!(rp_16, tp_16, 8, a_16_2, vw);
        let rp_20 = gp.add(TILE14_GA_OFF[20]);
        let tp_20 = tap.add(TILE14_GA_OFF[20]);
        tile14_commit_vec!(rp_20, tp_20, 0, a_20_0, vw);
        tile14_commit_vec!(rp_20, tp_20, 4, a_20_1, vw);
        let rp_24 = gp.add(TILE14_GA_OFF[24]);
        let tp_24 = tap.add(TILE14_GA_OFF[24]);
        tile14_commit_vec!(rp_24, tp_24, 0, a_24_0, vw);
    }
    {
        let mut a_1_0 = vdupq_n_s32(0);
        let mut a_1_1 = vdupq_n_s32(0);
        let mut a_1_2 = vdupq_n_s32(0);
        let mut a_1_3 = vdupq_n_s32(0);
        let mut a_1_4 = vdupq_n_s32(0);
        let mut a_1_5 = vdupq_n_s32(0);
        let mut a_1_6 = vdupq_n_s32(0);
        let mut a_5_0 = vdupq_n_s32(0);
        let mut a_5_1 = vdupq_n_s32(0);
        let mut a_5_2 = vdupq_n_s32(0);
        let mut a_5_3 = vdupq_n_s32(0);
        let mut a_5_4 = vdupq_n_s32(0);
        let mut a_5_5 = vdupq_n_s32(0);
        let mut a_9_0 = vdupq_n_s32(0);
        let mut a_9_1 = vdupq_n_s32(0);
        let mut a_9_2 = vdupq_n_s32(0);
        let mut a_9_3 = vdupq_n_s32(0);
        let mut a_9_4 = vdupq_n_s32(0);
        let mut a_13_0 = vdupq_n_s32(0);
        let mut a_13_1 = vdupq_n_s32(0);
        let mut a_13_2 = vdupq_n_s32(0);
        let mut a_13_3 = vdupq_n_s32(0);
        for g in 0..ng {
            let block = feats.add(g * (TILE14_B_LEN * 4));
            let v0 = vld1q_s32(block.add(4) as *const i32);
            let s0 = vreinterpretq_s8_s32(v0);
            let b0 = vreinterpretq_s8_s32(vdupq_laneq_s32(v0, 0));
            a_1_0 = tile14_sdot(a_1_0, b0, s0);
            let v1 = vld1q_s32(block.add(20) as *const i32);
            let s1 = vreinterpretq_s8_s32(v1);
            let b1 = vreinterpretq_s8_s32(vdupq_laneq_s32(v1, 0));
            a_1_1 = tile14_sdot(a_1_1, b0, s1);
            a_5_0 = tile14_sdot(a_5_0, b1, s1);
            let v2 = vld1q_s32(block.add(36) as *const i32);
            let s2 = vreinterpretq_s8_s32(v2);
            let b2 = vreinterpretq_s8_s32(vdupq_laneq_s32(v2, 0));
            a_1_2 = tile14_sdot(a_1_2, b0, s2);
            a_5_1 = tile14_sdot(a_5_1, b1, s2);
            a_9_0 = tile14_sdot(a_9_0, b2, s2);
            let v3 = vld1q_s32(block.add(52) as *const i32);
            let s3 = vreinterpretq_s8_s32(v3);
            let b3 = vreinterpretq_s8_s32(vdupq_laneq_s32(v3, 0));
            a_1_3 = tile14_sdot(a_1_3, b0, s3);
            a_5_2 = tile14_sdot(a_5_2, b1, s3);
            a_9_1 = tile14_sdot(a_9_1, b2, s3);
            a_13_0 = tile14_sdot(a_13_0, b3, s3);
            let v4 = vld1q_s32(block.add(68) as *const i32);
            let s4 = vreinterpretq_s8_s32(v4);
            a_1_4 = tile14_sdot(a_1_4, b0, s4);
            a_5_3 = tile14_sdot(a_5_3, b1, s4);
            a_9_2 = tile14_sdot(a_9_2, b2, s4);
            a_13_1 = tile14_sdot(a_13_1, b3, s4);
            let v5 = vld1q_s32(block.add(84) as *const i32);
            let s5 = vreinterpretq_s8_s32(v5);
            a_1_5 = tile14_sdot(a_1_5, b0, s5);
            a_5_4 = tile14_sdot(a_5_4, b1, s5);
            a_9_3 = tile14_sdot(a_9_3, b2, s5);
            a_13_2 = tile14_sdot(a_13_2, b3, s5);
            let v6 = vld1q_s32(block.add(100) as *const i32);
            let s6 = vreinterpretq_s8_s32(v6);
            a_1_6 = tile14_sdot(a_1_6, b0, s6);
            a_5_5 = tile14_sdot(a_5_5, b1, s6);
            a_9_4 = tile14_sdot(a_9_4, b2, s6);
            a_13_3 = tile14_sdot(a_13_3, b3, s6);
        }
        let rp_1 = gp.add(TILE14_GA_OFF[1]);
        let tp_1 = tap.add(TILE14_GA_OFF[1]);
        tile14_commit_vec!(rp_1, tp_1, 0, a_1_0, vw);
        tile14_commit_vec!(rp_1, tp_1, 4, a_1_1, vw);
        tile14_commit_vec!(rp_1, tp_1, 8, a_1_2, vw);
        tile14_commit_vec!(rp_1, tp_1, 12, a_1_3, vw);
        tile14_commit_vec!(rp_1, tp_1, 16, a_1_4, vw);
        tile14_commit_vec!(rp_1, tp_1, 20, a_1_5, vw);
        tile14_commit_vec!(rp_1, tp_1, 24, a_1_6, vw);
        let rp_5 = gp.add(TILE14_GA_OFF[5]);
        let tp_5 = tap.add(TILE14_GA_OFF[5]);
        tile14_commit_vec!(rp_5, tp_5, 0, a_5_0, vw);
        tile14_commit_vec!(rp_5, tp_5, 4, a_5_1, vw);
        tile14_commit_vec!(rp_5, tp_5, 8, a_5_2, vw);
        tile14_commit_vec!(rp_5, tp_5, 12, a_5_3, vw);
        tile14_commit_vec!(rp_5, tp_5, 16, a_5_4, vw);
        tile14_commit_vec!(rp_5, tp_5, 20, a_5_5, vw);
        let rp_9 = gp.add(TILE14_GA_OFF[9]);
        let tp_9 = tap.add(TILE14_GA_OFF[9]);
        tile14_commit_vec!(rp_9, tp_9, 0, a_9_0, vw);
        tile14_commit_vec!(rp_9, tp_9, 4, a_9_1, vw);
        tile14_commit_vec!(rp_9, tp_9, 8, a_9_2, vw);
        tile14_commit_vec!(rp_9, tp_9, 12, a_9_3, vw);
        tile14_commit_vec!(rp_9, tp_9, 16, a_9_4, vw);
        let rp_13 = gp.add(TILE14_GA_OFF[13]);
        let tp_13 = tap.add(TILE14_GA_OFF[13]);
        tile14_commit_vec!(rp_13, tp_13, 0, a_13_0, vw);
        tile14_commit_vec!(rp_13, tp_13, 4, a_13_1, vw);
        tile14_commit_vec!(rp_13, tp_13, 8, a_13_2, vw);
        tile14_commit_vec!(rp_13, tp_13, 12, a_13_3, vw);
    }
    {
        let mut a_17_0 = vdupq_n_s32(0);
        let mut a_17_1 = vdupq_n_s32(0);
        let mut a_17_2 = vdupq_n_s32(0);
        let mut a_21_0 = vdupq_n_s32(0);
        let mut a_21_1 = vdupq_n_s32(0);
        let mut a_25_0 = vdupq_n_s32(0);
        for g in 0..ng {
            let block = feats.add(g * (TILE14_B_LEN * 4));
            let v4 = vld1q_s32(block.add(68) as *const i32);
            let s4 = vreinterpretq_s8_s32(v4);
            let b4 = vreinterpretq_s8_s32(vdupq_laneq_s32(v4, 0));
            a_17_0 = tile14_sdot(a_17_0, b4, s4);
            let v5 = vld1q_s32(block.add(84) as *const i32);
            let s5 = vreinterpretq_s8_s32(v5);
            let b5 = vreinterpretq_s8_s32(vdupq_laneq_s32(v5, 0));
            a_17_1 = tile14_sdot(a_17_1, b4, s5);
            a_21_0 = tile14_sdot(a_21_0, b5, s5);
            let v6 = vld1q_s32(block.add(100) as *const i32);
            let s6 = vreinterpretq_s8_s32(v6);
            let b6 = vreinterpretq_s8_s32(vdupq_laneq_s32(v6, 0));
            a_17_2 = tile14_sdot(a_17_2, b4, s6);
            a_21_1 = tile14_sdot(a_21_1, b5, s6);
            a_25_0 = tile14_sdot(a_25_0, b6, s6);
        }
        let rp_17 = gp.add(TILE14_GA_OFF[17]);
        let tp_17 = tap.add(TILE14_GA_OFF[17]);
        tile14_commit_vec!(rp_17, tp_17, 0, a_17_0, vw);
        tile14_commit_vec!(rp_17, tp_17, 4, a_17_1, vw);
        tile14_commit_vec!(rp_17, tp_17, 8, a_17_2, vw);
        let rp_21 = gp.add(TILE14_GA_OFF[21]);
        let tp_21 = tap.add(TILE14_GA_OFF[21]);
        tile14_commit_vec!(rp_21, tp_21, 0, a_21_0, vw);
        tile14_commit_vec!(rp_21, tp_21, 4, a_21_1, vw);
        let rp_25 = gp.add(TILE14_GA_OFF[25]);
        let tp_25 = tap.add(TILE14_GA_OFF[25]);
        tile14_commit_vec!(rp_25, tp_25, 0, a_25_0, vw);
    }
    {
        let mut a_2_0 = vdupq_n_s32(0);
        let mut a_2_1 = vdupq_n_s32(0);
        let mut a_2_2 = vdupq_n_s32(0);
        let mut a_2_3 = vdupq_n_s32(0);
        let mut a_2_4 = vdupq_n_s32(0);
        let mut a_2_5 = vdupq_n_s32(0);
        let mut a_6_0 = vdupq_n_s32(0);
        let mut a_6_1 = vdupq_n_s32(0);
        let mut a_6_2 = vdupq_n_s32(0);
        let mut a_6_3 = vdupq_n_s32(0);
        let mut a_6_4 = vdupq_n_s32(0);
        let mut a_10_0 = vdupq_n_s32(0);
        let mut a_10_1 = vdupq_n_s32(0);
        let mut a_10_2 = vdupq_n_s32(0);
        let mut a_10_3 = vdupq_n_s32(0);
        let mut a_14_0 = vdupq_n_s32(0);
        let mut a_14_1 = vdupq_n_s32(0);
        let mut a_14_2 = vdupq_n_s32(0);
        for g in 0..ng {
            let block = feats.add(g * (TILE14_B_LEN * 4));
            let v0 = vld1q_s32(block.add(8) as *const i32);
            let s0 = vreinterpretq_s8_s32(v0);
            let b0 = vreinterpretq_s8_s32(vdupq_laneq_s32(v0, 0));
            a_2_0 = tile14_sdot(a_2_0, b0, s0);
            let v1 = vld1q_s32(block.add(24) as *const i32);
            let s1 = vreinterpretq_s8_s32(v1);
            let b1 = vreinterpretq_s8_s32(vdupq_laneq_s32(v1, 0));
            a_2_1 = tile14_sdot(a_2_1, b0, s1);
            a_6_0 = tile14_sdot(a_6_0, b1, s1);
            let v2 = vld1q_s32(block.add(40) as *const i32);
            let s2 = vreinterpretq_s8_s32(v2);
            let b2 = vreinterpretq_s8_s32(vdupq_laneq_s32(v2, 0));
            a_2_2 = tile14_sdot(a_2_2, b0, s2);
            a_6_1 = tile14_sdot(a_6_1, b1, s2);
            a_10_0 = tile14_sdot(a_10_0, b2, s2);
            let v3 = vld1q_s32(block.add(56) as *const i32);
            let s3 = vreinterpretq_s8_s32(v3);
            let b3 = vreinterpretq_s8_s32(vdupq_laneq_s32(v3, 0));
            a_2_3 = tile14_sdot(a_2_3, b0, s3);
            a_6_2 = tile14_sdot(a_6_2, b1, s3);
            a_10_1 = tile14_sdot(a_10_1, b2, s3);
            a_14_0 = tile14_sdot(a_14_0, b3, s3);
            let v4 = vld1q_s32(block.add(72) as *const i32);
            let s4 = vreinterpretq_s8_s32(v4);
            a_2_4 = tile14_sdot(a_2_4, b0, s4);
            a_6_3 = tile14_sdot(a_6_3, b1, s4);
            a_10_2 = tile14_sdot(a_10_2, b2, s4);
            a_14_1 = tile14_sdot(a_14_1, b3, s4);
            let v5 = vld1q_s32(block.add(88) as *const i32);
            let s5 = vreinterpretq_s8_s32(v5);
            a_2_5 = tile14_sdot(a_2_5, b0, s5);
            a_6_4 = tile14_sdot(a_6_4, b1, s5);
            a_10_3 = tile14_sdot(a_10_3, b2, s5);
            a_14_2 = tile14_sdot(a_14_2, b3, s5);
        }
        let rp_2 = gp.add(TILE14_GA_OFF[2]);
        let tp_2 = tap.add(TILE14_GA_OFF[2]);
        tile14_commit_vec!(rp_2, tp_2, 0, a_2_0, vw);
        tile14_commit_vec!(rp_2, tp_2, 4, a_2_1, vw);
        tile14_commit_vec!(rp_2, tp_2, 8, a_2_2, vw);
        tile14_commit_vec!(rp_2, tp_2, 12, a_2_3, vw);
        tile14_commit_vec!(rp_2, tp_2, 16, a_2_4, vw);
        tile14_commit_vec!(rp_2, tp_2, 20, a_2_5, vw);
        let rp_6 = gp.add(TILE14_GA_OFF[6]);
        let tp_6 = tap.add(TILE14_GA_OFF[6]);
        tile14_commit_vec!(rp_6, tp_6, 0, a_6_0, vw);
        tile14_commit_vec!(rp_6, tp_6, 4, a_6_1, vw);
        tile14_commit_vec!(rp_6, tp_6, 8, a_6_2, vw);
        tile14_commit_vec!(rp_6, tp_6, 12, a_6_3, vw);
        tile14_commit_vec!(rp_6, tp_6, 16, a_6_4, vw);
        let rp_10 = gp.add(TILE14_GA_OFF[10]);
        let tp_10 = tap.add(TILE14_GA_OFF[10]);
        tile14_commit_vec!(rp_10, tp_10, 0, a_10_0, vw);
        tile14_commit_vec!(rp_10, tp_10, 4, a_10_1, vw);
        tile14_commit_vec!(rp_10, tp_10, 8, a_10_2, vw);
        tile14_commit_vec!(rp_10, tp_10, 12, a_10_3, vw);
        let rp_14 = gp.add(TILE14_GA_OFF[14]);
        let tp_14 = tap.add(TILE14_GA_OFF[14]);
        tile14_commit_vec!(rp_14, tp_14, 0, a_14_0, vw);
        tile14_commit_vec!(rp_14, tp_14, 4, a_14_1, vw);
        tile14_commit_vec!(rp_14, tp_14, 8, a_14_2, vw);
    }
    {
        let mut a_18_0 = vdupq_n_s32(0);
        let mut a_18_1 = vdupq_n_s32(0);
        let mut a_22_0 = vdupq_n_s32(0);
        for g in 0..ng {
            let block = feats.add(g * (TILE14_B_LEN * 4));
            let v4 = vld1q_s32(block.add(72) as *const i32);
            let s4 = vreinterpretq_s8_s32(v4);
            let b4 = vreinterpretq_s8_s32(vdupq_laneq_s32(v4, 0));
            a_18_0 = tile14_sdot(a_18_0, b4, s4);
            let v5 = vld1q_s32(block.add(88) as *const i32);
            let s5 = vreinterpretq_s8_s32(v5);
            let b5 = vreinterpretq_s8_s32(vdupq_laneq_s32(v5, 0));
            a_18_1 = tile14_sdot(a_18_1, b4, s5);
            a_22_0 = tile14_sdot(a_22_0, b5, s5);
        }
        let rp_18 = gp.add(TILE14_GA_OFF[18]);
        let tp_18 = tap.add(TILE14_GA_OFF[18]);
        tile14_commit_vec!(rp_18, tp_18, 0, a_18_0, vw);
        tile14_commit_vec!(rp_18, tp_18, 4, a_18_1, vw);
        let rp_22 = gp.add(TILE14_GA_OFF[22]);
        let tp_22 = tap.add(TILE14_GA_OFF[22]);
        tile14_commit_vec!(rp_22, tp_22, 0, a_22_0, vw);
    }
    {
        let mut a_3_0 = vdupq_n_s32(0);
        let mut a_3_1 = vdupq_n_s32(0);
        let mut a_3_2 = vdupq_n_s32(0);
        let mut a_3_3 = vdupq_n_s32(0);
        let mut a_3_4 = vdupq_n_s32(0);
        let mut a_3_5 = vdupq_n_s32(0);
        let mut a_7_0 = vdupq_n_s32(0);
        let mut a_7_1 = vdupq_n_s32(0);
        let mut a_7_2 = vdupq_n_s32(0);
        let mut a_7_3 = vdupq_n_s32(0);
        let mut a_7_4 = vdupq_n_s32(0);
        let mut a_11_0 = vdupq_n_s32(0);
        let mut a_11_1 = vdupq_n_s32(0);
        let mut a_11_2 = vdupq_n_s32(0);
        let mut a_11_3 = vdupq_n_s32(0);
        let mut a_15_0 = vdupq_n_s32(0);
        let mut a_15_1 = vdupq_n_s32(0);
        let mut a_15_2 = vdupq_n_s32(0);
        for g in 0..ng {
            let block = feats.add(g * (TILE14_B_LEN * 4));
            let v0 = vld1q_s32(block.add(12) as *const i32);
            let s0 = vreinterpretq_s8_s32(v0);
            let b0 = vreinterpretq_s8_s32(vdupq_laneq_s32(v0, 0));
            a_3_0 = tile14_sdot(a_3_0, b0, s0);
            let v1 = vld1q_s32(block.add(28) as *const i32);
            let s1 = vreinterpretq_s8_s32(v1);
            let b1 = vreinterpretq_s8_s32(vdupq_laneq_s32(v1, 0));
            a_3_1 = tile14_sdot(a_3_1, b0, s1);
            a_7_0 = tile14_sdot(a_7_0, b1, s1);
            let v2 = vld1q_s32(block.add(44) as *const i32);
            let s2 = vreinterpretq_s8_s32(v2);
            let b2 = vreinterpretq_s8_s32(vdupq_laneq_s32(v2, 0));
            a_3_2 = tile14_sdot(a_3_2, b0, s2);
            a_7_1 = tile14_sdot(a_7_1, b1, s2);
            a_11_0 = tile14_sdot(a_11_0, b2, s2);
            let v3 = vld1q_s32(block.add(60) as *const i32);
            let s3 = vreinterpretq_s8_s32(v3);
            let b3 = vreinterpretq_s8_s32(vdupq_laneq_s32(v3, 0));
            a_3_3 = tile14_sdot(a_3_3, b0, s3);
            a_7_2 = tile14_sdot(a_7_2, b1, s3);
            a_11_1 = tile14_sdot(a_11_1, b2, s3);
            a_15_0 = tile14_sdot(a_15_0, b3, s3);
            let v4 = vld1q_s32(block.add(76) as *const i32);
            let s4 = vreinterpretq_s8_s32(v4);
            a_3_4 = tile14_sdot(a_3_4, b0, s4);
            a_7_3 = tile14_sdot(a_7_3, b1, s4);
            a_11_2 = tile14_sdot(a_11_2, b2, s4);
            a_15_1 = tile14_sdot(a_15_1, b3, s4);
            let v5 = vld1q_s32(block.add(92) as *const i32);
            let s5 = vreinterpretq_s8_s32(v5);
            a_3_5 = tile14_sdot(a_3_5, b0, s5);
            a_7_4 = tile14_sdot(a_7_4, b1, s5);
            a_11_3 = tile14_sdot(a_11_3, b2, s5);
            a_15_2 = tile14_sdot(a_15_2, b3, s5);
        }
        let rp_3 = gp.add(TILE14_GA_OFF[3]);
        let tp_3 = tap.add(TILE14_GA_OFF[3]);
        tile14_commit_vec!(rp_3, tp_3, 0, a_3_0, vw);
        tile14_commit_vec!(rp_3, tp_3, 4, a_3_1, vw);
        tile14_commit_vec!(rp_3, tp_3, 8, a_3_2, vw);
        tile14_commit_vec!(rp_3, tp_3, 12, a_3_3, vw);
        tile14_commit_vec!(rp_3, tp_3, 16, a_3_4, vw);
        tile14_commit_vec!(rp_3, tp_3, 20, a_3_5, vw);
        let rp_7 = gp.add(TILE14_GA_OFF[7]);
        let tp_7 = tap.add(TILE14_GA_OFF[7]);
        tile14_commit_vec!(rp_7, tp_7, 0, a_7_0, vw);
        tile14_commit_vec!(rp_7, tp_7, 4, a_7_1, vw);
        tile14_commit_vec!(rp_7, tp_7, 8, a_7_2, vw);
        tile14_commit_vec!(rp_7, tp_7, 12, a_7_3, vw);
        tile14_commit_vec!(rp_7, tp_7, 16, a_7_4, vw);
        let rp_11 = gp.add(TILE14_GA_OFF[11]);
        let tp_11 = tap.add(TILE14_GA_OFF[11]);
        tile14_commit_vec!(rp_11, tp_11, 0, a_11_0, vw);
        tile14_commit_vec!(rp_11, tp_11, 4, a_11_1, vw);
        tile14_commit_vec!(rp_11, tp_11, 8, a_11_2, vw);
        tile14_commit_vec!(rp_11, tp_11, 12, a_11_3, vw);
        let rp_15 = gp.add(TILE14_GA_OFF[15]);
        let tp_15 = tap.add(TILE14_GA_OFF[15]);
        tile14_commit_vec!(rp_15, tp_15, 0, a_15_0, vw);
        tile14_commit_vec!(rp_15, tp_15, 4, a_15_1, vw);
        tile14_commit_vec!(rp_15, tp_15, 8, a_15_2, vw);
    }
    {
        let mut a_19_0 = vdupq_n_s32(0);
        let mut a_19_1 = vdupq_n_s32(0);
        let mut a_23_0 = vdupq_n_s32(0);
        for g in 0..ng {
            let block = feats.add(g * (TILE14_B_LEN * 4));
            let v4 = vld1q_s32(block.add(76) as *const i32);
            let s4 = vreinterpretq_s8_s32(v4);
            let b4 = vreinterpretq_s8_s32(vdupq_laneq_s32(v4, 0));
            a_19_0 = tile14_sdot(a_19_0, b4, s4);
            let v5 = vld1q_s32(block.add(92) as *const i32);
            let s5 = vreinterpretq_s8_s32(v5);
            let b5 = vreinterpretq_s8_s32(vdupq_laneq_s32(v5, 0));
            a_19_1 = tile14_sdot(a_19_1, b4, s5);
            a_23_0 = tile14_sdot(a_23_0, b5, s5);
        }
        let rp_19 = gp.add(TILE14_GA_OFF[19]);
        let tp_19 = tap.add(TILE14_GA_OFF[19]);
        tile14_commit_vec!(rp_19, tp_19, 0, a_19_0, vw);
        tile14_commit_vec!(rp_19, tp_19, 4, a_19_1, vw);
        let rp_23 = gp.add(TILE14_GA_OFF[23]);
        let tp_23 = tap.add(TILE14_GA_OFF[23]);
        tile14_commit_vec!(rp_23, tp_23, 0, a_23_0, vw);
    }
}

/// Grouped upper-triangle Gram accumulation for 35 features on aarch64.
/// Rows aligned to the same 4-feature boundary share each 16-byte feature
/// vector load across groups of 3-4 rows, reducing flush load traffic while
/// preserving the exact per-row accumulation order and stream output.
#[cfg(target_arch = "aarch64")]
#[inline(never)]
unsafe fn tile14_flush_gram_35(
    row_a: *mut i32,
    tot_a: *mut i32,
    feats: *const i8,
    ng: usize,
    vw: i32,
) {
    use std::arch::aarch64::*;
    let gp = row_a;
    let tap = tot_a;
    {
        let mut a_0_0 = vdupq_n_s32(0);
        let mut a_0_1 = vdupq_n_s32(0);
        let mut a_0_2 = vdupq_n_s32(0);
        let mut a_0_3 = vdupq_n_s32(0);
        let mut a_0_4 = vdupq_n_s32(0);
        let mut a_0_5 = vdupq_n_s32(0);
        let mut a_0_6 = vdupq_n_s32(0);
        let mut a_0_7 = vdupq_n_s32(0);
        let mut a_0_8 = vdupq_n_s32(0);
        let mut a_4_0 = vdupq_n_s32(0);
        let mut a_4_1 = vdupq_n_s32(0);
        let mut a_4_2 = vdupq_n_s32(0);
        let mut a_4_3 = vdupq_n_s32(0);
        let mut a_4_4 = vdupq_n_s32(0);
        let mut a_4_5 = vdupq_n_s32(0);
        let mut a_4_6 = vdupq_n_s32(0);
        let mut a_4_7 = vdupq_n_s32(0);
        let mut a_8_0 = vdupq_n_s32(0);
        let mut a_8_1 = vdupq_n_s32(0);
        let mut a_8_2 = vdupq_n_s32(0);
        let mut a_8_3 = vdupq_n_s32(0);
        let mut a_8_4 = vdupq_n_s32(0);
        let mut a_8_5 = vdupq_n_s32(0);
        let mut a_8_6 = vdupq_n_s32(0);
        for g in 0..ng {
            let block = feats.add(g * (TILE14_B_LEN * 4));
            let v0 = vld1q_s32(block.add(0) as *const i32);
            let s0 = vreinterpretq_s8_s32(v0);
            let b0 = vreinterpretq_s8_s32(vdupq_laneq_s32(v0, 0));
            a_0_0 = tile14_sdot(a_0_0, b0, s0);
            let v1 = vld1q_s32(block.add(16) as *const i32);
            let s1 = vreinterpretq_s8_s32(v1);
            let b1 = vreinterpretq_s8_s32(vdupq_laneq_s32(v1, 0));
            a_0_1 = tile14_sdot(a_0_1, b0, s1);
            a_4_0 = tile14_sdot(a_4_0, b1, s1);
            let v2 = vld1q_s32(block.add(32) as *const i32);
            let s2 = vreinterpretq_s8_s32(v2);
            let b2 = vreinterpretq_s8_s32(vdupq_laneq_s32(v2, 0));
            a_0_2 = tile14_sdot(a_0_2, b0, s2);
            a_4_1 = tile14_sdot(a_4_1, b1, s2);
            a_8_0 = tile14_sdot(a_8_0, b2, s2);
            let v3 = vld1q_s32(block.add(48) as *const i32);
            let s3 = vreinterpretq_s8_s32(v3);
            a_0_3 = tile14_sdot(a_0_3, b0, s3);
            a_4_2 = tile14_sdot(a_4_2, b1, s3);
            a_8_1 = tile14_sdot(a_8_1, b2, s3);
            let v4 = vld1q_s32(block.add(64) as *const i32);
            let s4 = vreinterpretq_s8_s32(v4);
            a_0_4 = tile14_sdot(a_0_4, b0, s4);
            a_4_3 = tile14_sdot(a_4_3, b1, s4);
            a_8_2 = tile14_sdot(a_8_2, b2, s4);
            let v5 = vld1q_s32(block.add(80) as *const i32);
            let s5 = vreinterpretq_s8_s32(v5);
            a_0_5 = tile14_sdot(a_0_5, b0, s5);
            a_4_4 = tile14_sdot(a_4_4, b1, s5);
            a_8_3 = tile14_sdot(a_8_3, b2, s5);
            let v6 = vld1q_s32(block.add(96) as *const i32);
            let s6 = vreinterpretq_s8_s32(v6);
            a_0_6 = tile14_sdot(a_0_6, b0, s6);
            a_4_5 = tile14_sdot(a_4_5, b1, s6);
            a_8_4 = tile14_sdot(a_8_4, b2, s6);
            let v7 = vld1q_s32(block.add(112) as *const i32);
            let s7 = vreinterpretq_s8_s32(v7);
            a_0_7 = tile14_sdot(a_0_7, b0, s7);
            a_4_6 = tile14_sdot(a_4_6, b1, s7);
            a_8_5 = tile14_sdot(a_8_5, b2, s7);
            let v8 = vld1q_s32(block.add(128) as *const i32);
            let s8 = vreinterpretq_s8_s32(v8);
            a_0_8 = tile14_sdot(a_0_8, b0, s8);
            a_4_7 = tile14_sdot(a_4_7, b1, s8);
            a_8_6 = tile14_sdot(a_8_6, b2, s8);
        }
        let rp_0 = gp.add(TILE14_GA_OFF[0]);
        let tp_0 = tap.add(TILE14_GA_OFF[0]);
        tile14_commit_vec!(rp_0, tp_0, 0, a_0_0, vw);
        tile14_commit_vec!(rp_0, tp_0, 4, a_0_1, vw);
        tile14_commit_vec!(rp_0, tp_0, 8, a_0_2, vw);
        tile14_commit_vec!(rp_0, tp_0, 12, a_0_3, vw);
        tile14_commit_vec!(rp_0, tp_0, 16, a_0_4, vw);
        tile14_commit_vec!(rp_0, tp_0, 20, a_0_5, vw);
        tile14_commit_vec!(rp_0, tp_0, 24, a_0_6, vw);
        tile14_commit_vec!(rp_0, tp_0, 28, a_0_7, vw);
        tile14_commit_vec!(rp_0, tp_0, 32, a_0_8, vw);
        let rp_4 = gp.add(TILE14_GA_OFF[4]);
        let tp_4 = tap.add(TILE14_GA_OFF[4]);
        tile14_commit_vec!(rp_4, tp_4, 0, a_4_0, vw);
        tile14_commit_vec!(rp_4, tp_4, 4, a_4_1, vw);
        tile14_commit_vec!(rp_4, tp_4, 8, a_4_2, vw);
        tile14_commit_vec!(rp_4, tp_4, 12, a_4_3, vw);
        tile14_commit_vec!(rp_4, tp_4, 16, a_4_4, vw);
        tile14_commit_vec!(rp_4, tp_4, 20, a_4_5, vw);
        tile14_commit_vec!(rp_4, tp_4, 24, a_4_6, vw);
        tile14_commit_vec!(rp_4, tp_4, 28, a_4_7, vw);
        let rp_8 = gp.add(TILE14_GA_OFF[8]);
        let tp_8 = tap.add(TILE14_GA_OFF[8]);
        tile14_commit_vec!(rp_8, tp_8, 0, a_8_0, vw);
        tile14_commit_vec!(rp_8, tp_8, 4, a_8_1, vw);
        tile14_commit_vec!(rp_8, tp_8, 8, a_8_2, vw);
        tile14_commit_vec!(rp_8, tp_8, 12, a_8_3, vw);
        tile14_commit_vec!(rp_8, tp_8, 16, a_8_4, vw);
        tile14_commit_vec!(rp_8, tp_8, 20, a_8_5, vw);
        tile14_commit_vec!(rp_8, tp_8, 24, a_8_6, vw);
    }
    {
        let mut a_12_0 = vdupq_n_s32(0);
        let mut a_12_1 = vdupq_n_s32(0);
        let mut a_12_2 = vdupq_n_s32(0);
        let mut a_12_3 = vdupq_n_s32(0);
        let mut a_12_4 = vdupq_n_s32(0);
        let mut a_12_5 = vdupq_n_s32(0);
        let mut a_16_0 = vdupq_n_s32(0);
        let mut a_16_1 = vdupq_n_s32(0);
        let mut a_16_2 = vdupq_n_s32(0);
        let mut a_16_3 = vdupq_n_s32(0);
        let mut a_16_4 = vdupq_n_s32(0);
        let mut a_20_0 = vdupq_n_s32(0);
        let mut a_20_1 = vdupq_n_s32(0);
        let mut a_20_2 = vdupq_n_s32(0);
        let mut a_20_3 = vdupq_n_s32(0);
        for g in 0..ng {
            let block = feats.add(g * (TILE14_B_LEN * 4));
            let v3 = vld1q_s32(block.add(48) as *const i32);
            let s3 = vreinterpretq_s8_s32(v3);
            let b3 = vreinterpretq_s8_s32(vdupq_laneq_s32(v3, 0));
            a_12_0 = tile14_sdot(a_12_0, b3, s3);
            let v4 = vld1q_s32(block.add(64) as *const i32);
            let s4 = vreinterpretq_s8_s32(v4);
            let b4 = vreinterpretq_s8_s32(vdupq_laneq_s32(v4, 0));
            a_12_1 = tile14_sdot(a_12_1, b3, s4);
            a_16_0 = tile14_sdot(a_16_0, b4, s4);
            let v5 = vld1q_s32(block.add(80) as *const i32);
            let s5 = vreinterpretq_s8_s32(v5);
            let b5 = vreinterpretq_s8_s32(vdupq_laneq_s32(v5, 0));
            a_12_2 = tile14_sdot(a_12_2, b3, s5);
            a_16_1 = tile14_sdot(a_16_1, b4, s5);
            a_20_0 = tile14_sdot(a_20_0, b5, s5);
            let v6 = vld1q_s32(block.add(96) as *const i32);
            let s6 = vreinterpretq_s8_s32(v6);
            a_12_3 = tile14_sdot(a_12_3, b3, s6);
            a_16_2 = tile14_sdot(a_16_2, b4, s6);
            a_20_1 = tile14_sdot(a_20_1, b5, s6);
            let v7 = vld1q_s32(block.add(112) as *const i32);
            let s7 = vreinterpretq_s8_s32(v7);
            a_12_4 = tile14_sdot(a_12_4, b3, s7);
            a_16_3 = tile14_sdot(a_16_3, b4, s7);
            a_20_2 = tile14_sdot(a_20_2, b5, s7);
            let v8 = vld1q_s32(block.add(128) as *const i32);
            let s8 = vreinterpretq_s8_s32(v8);
            a_12_5 = tile14_sdot(a_12_5, b3, s8);
            a_16_4 = tile14_sdot(a_16_4, b4, s8);
            a_20_3 = tile14_sdot(a_20_3, b5, s8);
        }
        let rp_12 = gp.add(TILE14_GA_OFF[12]);
        let tp_12 = tap.add(TILE14_GA_OFF[12]);
        tile14_commit_vec!(rp_12, tp_12, 0, a_12_0, vw);
        tile14_commit_vec!(rp_12, tp_12, 4, a_12_1, vw);
        tile14_commit_vec!(rp_12, tp_12, 8, a_12_2, vw);
        tile14_commit_vec!(rp_12, tp_12, 12, a_12_3, vw);
        tile14_commit_vec!(rp_12, tp_12, 16, a_12_4, vw);
        tile14_commit_vec!(rp_12, tp_12, 20, a_12_5, vw);
        let rp_16 = gp.add(TILE14_GA_OFF[16]);
        let tp_16 = tap.add(TILE14_GA_OFF[16]);
        tile14_commit_vec!(rp_16, tp_16, 0, a_16_0, vw);
        tile14_commit_vec!(rp_16, tp_16, 4, a_16_1, vw);
        tile14_commit_vec!(rp_16, tp_16, 8, a_16_2, vw);
        tile14_commit_vec!(rp_16, tp_16, 12, a_16_3, vw);
        tile14_commit_vec!(rp_16, tp_16, 16, a_16_4, vw);
        let rp_20 = gp.add(TILE14_GA_OFF[20]);
        let tp_20 = tap.add(TILE14_GA_OFF[20]);
        tile14_commit_vec!(rp_20, tp_20, 0, a_20_0, vw);
        tile14_commit_vec!(rp_20, tp_20, 4, a_20_1, vw);
        tile14_commit_vec!(rp_20, tp_20, 8, a_20_2, vw);
        tile14_commit_vec!(rp_20, tp_20, 12, a_20_3, vw);
    }
    {
        let mut a_24_0 = vdupq_n_s32(0);
        let mut a_24_1 = vdupq_n_s32(0);
        let mut a_24_2 = vdupq_n_s32(0);
        let mut a_28_0 = vdupq_n_s32(0);
        let mut a_28_1 = vdupq_n_s32(0);
        let mut a_32_0 = vdupq_n_s32(0);
        for g in 0..ng {
            let block = feats.add(g * (TILE14_B_LEN * 4));
            let v6 = vld1q_s32(block.add(96) as *const i32);
            let s6 = vreinterpretq_s8_s32(v6);
            let b6 = vreinterpretq_s8_s32(vdupq_laneq_s32(v6, 0));
            a_24_0 = tile14_sdot(a_24_0, b6, s6);
            let v7 = vld1q_s32(block.add(112) as *const i32);
            let s7 = vreinterpretq_s8_s32(v7);
            let b7 = vreinterpretq_s8_s32(vdupq_laneq_s32(v7, 0));
            a_24_1 = tile14_sdot(a_24_1, b6, s7);
            a_28_0 = tile14_sdot(a_28_0, b7, s7);
            let v8 = vld1q_s32(block.add(128) as *const i32);
            let s8 = vreinterpretq_s8_s32(v8);
            let b8 = vreinterpretq_s8_s32(vdupq_laneq_s32(v8, 0));
            a_24_2 = tile14_sdot(a_24_2, b6, s8);
            a_28_1 = tile14_sdot(a_28_1, b7, s8);
            a_32_0 = tile14_sdot(a_32_0, b8, s8);
        }
        let rp_24 = gp.add(TILE14_GA_OFF[24]);
        let tp_24 = tap.add(TILE14_GA_OFF[24]);
        tile14_commit_vec!(rp_24, tp_24, 0, a_24_0, vw);
        tile14_commit_vec!(rp_24, tp_24, 4, a_24_1, vw);
        tile14_commit_vec!(rp_24, tp_24, 8, a_24_2, vw);
        let rp_28 = gp.add(TILE14_GA_OFF[28]);
        let tp_28 = tap.add(TILE14_GA_OFF[28]);
        tile14_commit_vec!(rp_28, tp_28, 0, a_28_0, vw);
        tile14_commit_vec!(rp_28, tp_28, 4, a_28_1, vw);
        let rp_32 = gp.add(TILE14_GA_OFF[32]);
        let tp_32 = tap.add(TILE14_GA_OFF[32]);
        tile14_commit_vec!(rp_32, tp_32, 0, a_32_0, vw);
    }
    {
        let mut a_1_0 = vdupq_n_s32(0);
        let mut a_1_1 = vdupq_n_s32(0);
        let mut a_1_2 = vdupq_n_s32(0);
        let mut a_1_3 = vdupq_n_s32(0);
        let mut a_1_4 = vdupq_n_s32(0);
        let mut a_1_5 = vdupq_n_s32(0);
        let mut a_1_6 = vdupq_n_s32(0);
        let mut a_1_7 = vdupq_n_s32(0);
        let mut a_1_8 = vdupq_n_s32(0);
        let mut a_5_0 = vdupq_n_s32(0);
        let mut a_5_1 = vdupq_n_s32(0);
        let mut a_5_2 = vdupq_n_s32(0);
        let mut a_5_3 = vdupq_n_s32(0);
        let mut a_5_4 = vdupq_n_s32(0);
        let mut a_5_5 = vdupq_n_s32(0);
        let mut a_5_6 = vdupq_n_s32(0);
        let mut a_5_7 = vdupq_n_s32(0);
        let mut a_9_0 = vdupq_n_s32(0);
        let mut a_9_1 = vdupq_n_s32(0);
        let mut a_9_2 = vdupq_n_s32(0);
        let mut a_9_3 = vdupq_n_s32(0);
        let mut a_9_4 = vdupq_n_s32(0);
        let mut a_9_5 = vdupq_n_s32(0);
        let mut a_9_6 = vdupq_n_s32(0);
        for g in 0..ng {
            let block = feats.add(g * (TILE14_B_LEN * 4));
            let v0 = vld1q_s32(block.add(4) as *const i32);
            let s0 = vreinterpretq_s8_s32(v0);
            let b0 = vreinterpretq_s8_s32(vdupq_laneq_s32(v0, 0));
            a_1_0 = tile14_sdot(a_1_0, b0, s0);
            let v1 = vld1q_s32(block.add(20) as *const i32);
            let s1 = vreinterpretq_s8_s32(v1);
            let b1 = vreinterpretq_s8_s32(vdupq_laneq_s32(v1, 0));
            a_1_1 = tile14_sdot(a_1_1, b0, s1);
            a_5_0 = tile14_sdot(a_5_0, b1, s1);
            let v2 = vld1q_s32(block.add(36) as *const i32);
            let s2 = vreinterpretq_s8_s32(v2);
            let b2 = vreinterpretq_s8_s32(vdupq_laneq_s32(v2, 0));
            a_1_2 = tile14_sdot(a_1_2, b0, s2);
            a_5_1 = tile14_sdot(a_5_1, b1, s2);
            a_9_0 = tile14_sdot(a_9_0, b2, s2);
            let v3 = vld1q_s32(block.add(52) as *const i32);
            let s3 = vreinterpretq_s8_s32(v3);
            a_1_3 = tile14_sdot(a_1_3, b0, s3);
            a_5_2 = tile14_sdot(a_5_2, b1, s3);
            a_9_1 = tile14_sdot(a_9_1, b2, s3);
            let v4 = vld1q_s32(block.add(68) as *const i32);
            let s4 = vreinterpretq_s8_s32(v4);
            a_1_4 = tile14_sdot(a_1_4, b0, s4);
            a_5_3 = tile14_sdot(a_5_3, b1, s4);
            a_9_2 = tile14_sdot(a_9_2, b2, s4);
            let v5 = vld1q_s32(block.add(84) as *const i32);
            let s5 = vreinterpretq_s8_s32(v5);
            a_1_5 = tile14_sdot(a_1_5, b0, s5);
            a_5_4 = tile14_sdot(a_5_4, b1, s5);
            a_9_3 = tile14_sdot(a_9_3, b2, s5);
            let v6 = vld1q_s32(block.add(100) as *const i32);
            let s6 = vreinterpretq_s8_s32(v6);
            a_1_6 = tile14_sdot(a_1_6, b0, s6);
            a_5_5 = tile14_sdot(a_5_5, b1, s6);
            a_9_4 = tile14_sdot(a_9_4, b2, s6);
            let v7 = vld1q_s32(block.add(116) as *const i32);
            let s7 = vreinterpretq_s8_s32(v7);
            a_1_7 = tile14_sdot(a_1_7, b0, s7);
            a_5_6 = tile14_sdot(a_5_6, b1, s7);
            a_9_5 = tile14_sdot(a_9_5, b2, s7);
            let v8 = vld1q_s32(block.add(132) as *const i32);
            let s8 = vreinterpretq_s8_s32(v8);
            a_1_8 = tile14_sdot(a_1_8, b0, s8);
            a_5_7 = tile14_sdot(a_5_7, b1, s8);
            a_9_6 = tile14_sdot(a_9_6, b2, s8);
        }
        let rp_1 = gp.add(TILE14_GA_OFF[1]);
        let tp_1 = tap.add(TILE14_GA_OFF[1]);
        tile14_commit_vec!(rp_1, tp_1, 0, a_1_0, vw);
        tile14_commit_vec!(rp_1, tp_1, 4, a_1_1, vw);
        tile14_commit_vec!(rp_1, tp_1, 8, a_1_2, vw);
        tile14_commit_vec!(rp_1, tp_1, 12, a_1_3, vw);
        tile14_commit_vec!(rp_1, tp_1, 16, a_1_4, vw);
        tile14_commit_vec!(rp_1, tp_1, 20, a_1_5, vw);
        tile14_commit_vec!(rp_1, tp_1, 24, a_1_6, vw);
        tile14_commit_vec!(rp_1, tp_1, 28, a_1_7, vw);
        tile14_commit_vec!(rp_1, tp_1, 32, a_1_8, vw);
        let rp_5 = gp.add(TILE14_GA_OFF[5]);
        let tp_5 = tap.add(TILE14_GA_OFF[5]);
        tile14_commit_vec!(rp_5, tp_5, 0, a_5_0, vw);
        tile14_commit_vec!(rp_5, tp_5, 4, a_5_1, vw);
        tile14_commit_vec!(rp_5, tp_5, 8, a_5_2, vw);
        tile14_commit_vec!(rp_5, tp_5, 12, a_5_3, vw);
        tile14_commit_vec!(rp_5, tp_5, 16, a_5_4, vw);
        tile14_commit_vec!(rp_5, tp_5, 20, a_5_5, vw);
        tile14_commit_vec!(rp_5, tp_5, 24, a_5_6, vw);
        tile14_commit_vec!(rp_5, tp_5, 28, a_5_7, vw);
        let rp_9 = gp.add(TILE14_GA_OFF[9]);
        let tp_9 = tap.add(TILE14_GA_OFF[9]);
        tile14_commit_vec!(rp_9, tp_9, 0, a_9_0, vw);
        tile14_commit_vec!(rp_9, tp_9, 4, a_9_1, vw);
        tile14_commit_vec!(rp_9, tp_9, 8, a_9_2, vw);
        tile14_commit_vec!(rp_9, tp_9, 12, a_9_3, vw);
        tile14_commit_vec!(rp_9, tp_9, 16, a_9_4, vw);
        tile14_commit_vec!(rp_9, tp_9, 20, a_9_5, vw);
        tile14_commit_vec!(rp_9, tp_9, 24, a_9_6, vw);
    }
    {
        let mut a_13_0 = vdupq_n_s32(0);
        let mut a_13_1 = vdupq_n_s32(0);
        let mut a_13_2 = vdupq_n_s32(0);
        let mut a_13_3 = vdupq_n_s32(0);
        let mut a_13_4 = vdupq_n_s32(0);
        let mut a_13_5 = vdupq_n_s32(0);
        let mut a_17_0 = vdupq_n_s32(0);
        let mut a_17_1 = vdupq_n_s32(0);
        let mut a_17_2 = vdupq_n_s32(0);
        let mut a_17_3 = vdupq_n_s32(0);
        let mut a_17_4 = vdupq_n_s32(0);
        let mut a_21_0 = vdupq_n_s32(0);
        let mut a_21_1 = vdupq_n_s32(0);
        let mut a_21_2 = vdupq_n_s32(0);
        let mut a_21_3 = vdupq_n_s32(0);
        for g in 0..ng {
            let block = feats.add(g * (TILE14_B_LEN * 4));
            let v3 = vld1q_s32(block.add(52) as *const i32);
            let s3 = vreinterpretq_s8_s32(v3);
            let b3 = vreinterpretq_s8_s32(vdupq_laneq_s32(v3, 0));
            a_13_0 = tile14_sdot(a_13_0, b3, s3);
            let v4 = vld1q_s32(block.add(68) as *const i32);
            let s4 = vreinterpretq_s8_s32(v4);
            let b4 = vreinterpretq_s8_s32(vdupq_laneq_s32(v4, 0));
            a_13_1 = tile14_sdot(a_13_1, b3, s4);
            a_17_0 = tile14_sdot(a_17_0, b4, s4);
            let v5 = vld1q_s32(block.add(84) as *const i32);
            let s5 = vreinterpretq_s8_s32(v5);
            let b5 = vreinterpretq_s8_s32(vdupq_laneq_s32(v5, 0));
            a_13_2 = tile14_sdot(a_13_2, b3, s5);
            a_17_1 = tile14_sdot(a_17_1, b4, s5);
            a_21_0 = tile14_sdot(a_21_0, b5, s5);
            let v6 = vld1q_s32(block.add(100) as *const i32);
            let s6 = vreinterpretq_s8_s32(v6);
            a_13_3 = tile14_sdot(a_13_3, b3, s6);
            a_17_2 = tile14_sdot(a_17_2, b4, s6);
            a_21_1 = tile14_sdot(a_21_1, b5, s6);
            let v7 = vld1q_s32(block.add(116) as *const i32);
            let s7 = vreinterpretq_s8_s32(v7);
            a_13_4 = tile14_sdot(a_13_4, b3, s7);
            a_17_3 = tile14_sdot(a_17_3, b4, s7);
            a_21_2 = tile14_sdot(a_21_2, b5, s7);
            let v8 = vld1q_s32(block.add(132) as *const i32);
            let s8 = vreinterpretq_s8_s32(v8);
            a_13_5 = tile14_sdot(a_13_5, b3, s8);
            a_17_4 = tile14_sdot(a_17_4, b4, s8);
            a_21_3 = tile14_sdot(a_21_3, b5, s8);
        }
        let rp_13 = gp.add(TILE14_GA_OFF[13]);
        let tp_13 = tap.add(TILE14_GA_OFF[13]);
        tile14_commit_vec!(rp_13, tp_13, 0, a_13_0, vw);
        tile14_commit_vec!(rp_13, tp_13, 4, a_13_1, vw);
        tile14_commit_vec!(rp_13, tp_13, 8, a_13_2, vw);
        tile14_commit_vec!(rp_13, tp_13, 12, a_13_3, vw);
        tile14_commit_vec!(rp_13, tp_13, 16, a_13_4, vw);
        tile14_commit_vec!(rp_13, tp_13, 20, a_13_5, vw);
        let rp_17 = gp.add(TILE14_GA_OFF[17]);
        let tp_17 = tap.add(TILE14_GA_OFF[17]);
        tile14_commit_vec!(rp_17, tp_17, 0, a_17_0, vw);
        tile14_commit_vec!(rp_17, tp_17, 4, a_17_1, vw);
        tile14_commit_vec!(rp_17, tp_17, 8, a_17_2, vw);
        tile14_commit_vec!(rp_17, tp_17, 12, a_17_3, vw);
        tile14_commit_vec!(rp_17, tp_17, 16, a_17_4, vw);
        let rp_21 = gp.add(TILE14_GA_OFF[21]);
        let tp_21 = tap.add(TILE14_GA_OFF[21]);
        tile14_commit_vec!(rp_21, tp_21, 0, a_21_0, vw);
        tile14_commit_vec!(rp_21, tp_21, 4, a_21_1, vw);
        tile14_commit_vec!(rp_21, tp_21, 8, a_21_2, vw);
        tile14_commit_vec!(rp_21, tp_21, 12, a_21_3, vw);
    }
    {
        let mut a_25_0 = vdupq_n_s32(0);
        let mut a_25_1 = vdupq_n_s32(0);
        let mut a_25_2 = vdupq_n_s32(0);
        let mut a_29_0 = vdupq_n_s32(0);
        let mut a_29_1 = vdupq_n_s32(0);
        let mut a_33_0 = vdupq_n_s32(0);
        for g in 0..ng {
            let block = feats.add(g * (TILE14_B_LEN * 4));
            let v6 = vld1q_s32(block.add(100) as *const i32);
            let s6 = vreinterpretq_s8_s32(v6);
            let b6 = vreinterpretq_s8_s32(vdupq_laneq_s32(v6, 0));
            a_25_0 = tile14_sdot(a_25_0, b6, s6);
            let v7 = vld1q_s32(block.add(116) as *const i32);
            let s7 = vreinterpretq_s8_s32(v7);
            let b7 = vreinterpretq_s8_s32(vdupq_laneq_s32(v7, 0));
            a_25_1 = tile14_sdot(a_25_1, b6, s7);
            a_29_0 = tile14_sdot(a_29_0, b7, s7);
            let v8 = vld1q_s32(block.add(132) as *const i32);
            let s8 = vreinterpretq_s8_s32(v8);
            let b8 = vreinterpretq_s8_s32(vdupq_laneq_s32(v8, 0));
            a_25_2 = tile14_sdot(a_25_2, b6, s8);
            a_29_1 = tile14_sdot(a_29_1, b7, s8);
            a_33_0 = tile14_sdot(a_33_0, b8, s8);
        }
        let rp_25 = gp.add(TILE14_GA_OFF[25]);
        let tp_25 = tap.add(TILE14_GA_OFF[25]);
        tile14_commit_vec!(rp_25, tp_25, 0, a_25_0, vw);
        tile14_commit_vec!(rp_25, tp_25, 4, a_25_1, vw);
        tile14_commit_vec!(rp_25, tp_25, 8, a_25_2, vw);
        let rp_29 = gp.add(TILE14_GA_OFF[29]);
        let tp_29 = tap.add(TILE14_GA_OFF[29]);
        tile14_commit_vec!(rp_29, tp_29, 0, a_29_0, vw);
        tile14_commit_vec!(rp_29, tp_29, 4, a_29_1, vw);
        let rp_33 = gp.add(TILE14_GA_OFF[33]);
        let tp_33 = tap.add(TILE14_GA_OFF[33]);
        tile14_commit_vec!(rp_33, tp_33, 0, a_33_0, vw);
    }
    {
        let mut a_2_0 = vdupq_n_s32(0);
        let mut a_2_1 = vdupq_n_s32(0);
        let mut a_2_2 = vdupq_n_s32(0);
        let mut a_2_3 = vdupq_n_s32(0);
        let mut a_2_4 = vdupq_n_s32(0);
        let mut a_2_5 = vdupq_n_s32(0);
        let mut a_2_6 = vdupq_n_s32(0);
        let mut a_2_7 = vdupq_n_s32(0);
        let mut a_2_8 = vdupq_n_s32(0);
        let mut a_6_0 = vdupq_n_s32(0);
        let mut a_6_1 = vdupq_n_s32(0);
        let mut a_6_2 = vdupq_n_s32(0);
        let mut a_6_3 = vdupq_n_s32(0);
        let mut a_6_4 = vdupq_n_s32(0);
        let mut a_6_5 = vdupq_n_s32(0);
        let mut a_6_6 = vdupq_n_s32(0);
        let mut a_6_7 = vdupq_n_s32(0);
        let mut a_10_0 = vdupq_n_s32(0);
        let mut a_10_1 = vdupq_n_s32(0);
        let mut a_10_2 = vdupq_n_s32(0);
        let mut a_10_3 = vdupq_n_s32(0);
        let mut a_10_4 = vdupq_n_s32(0);
        let mut a_10_5 = vdupq_n_s32(0);
        let mut a_10_6 = vdupq_n_s32(0);
        for g in 0..ng {
            let block = feats.add(g * (TILE14_B_LEN * 4));
            let v0 = vld1q_s32(block.add(8) as *const i32);
            let s0 = vreinterpretq_s8_s32(v0);
            let b0 = vreinterpretq_s8_s32(vdupq_laneq_s32(v0, 0));
            a_2_0 = tile14_sdot(a_2_0, b0, s0);
            let v1 = vld1q_s32(block.add(24) as *const i32);
            let s1 = vreinterpretq_s8_s32(v1);
            let b1 = vreinterpretq_s8_s32(vdupq_laneq_s32(v1, 0));
            a_2_1 = tile14_sdot(a_2_1, b0, s1);
            a_6_0 = tile14_sdot(a_6_0, b1, s1);
            let v2 = vld1q_s32(block.add(40) as *const i32);
            let s2 = vreinterpretq_s8_s32(v2);
            let b2 = vreinterpretq_s8_s32(vdupq_laneq_s32(v2, 0));
            a_2_2 = tile14_sdot(a_2_2, b0, s2);
            a_6_1 = tile14_sdot(a_6_1, b1, s2);
            a_10_0 = tile14_sdot(a_10_0, b2, s2);
            let v3 = vld1q_s32(block.add(56) as *const i32);
            let s3 = vreinterpretq_s8_s32(v3);
            a_2_3 = tile14_sdot(a_2_3, b0, s3);
            a_6_2 = tile14_sdot(a_6_2, b1, s3);
            a_10_1 = tile14_sdot(a_10_1, b2, s3);
            let v4 = vld1q_s32(block.add(72) as *const i32);
            let s4 = vreinterpretq_s8_s32(v4);
            a_2_4 = tile14_sdot(a_2_4, b0, s4);
            a_6_3 = tile14_sdot(a_6_3, b1, s4);
            a_10_2 = tile14_sdot(a_10_2, b2, s4);
            let v5 = vld1q_s32(block.add(88) as *const i32);
            let s5 = vreinterpretq_s8_s32(v5);
            a_2_5 = tile14_sdot(a_2_5, b0, s5);
            a_6_4 = tile14_sdot(a_6_4, b1, s5);
            a_10_3 = tile14_sdot(a_10_3, b2, s5);
            let v6 = vld1q_s32(block.add(104) as *const i32);
            let s6 = vreinterpretq_s8_s32(v6);
            a_2_6 = tile14_sdot(a_2_6, b0, s6);
            a_6_5 = tile14_sdot(a_6_5, b1, s6);
            a_10_4 = tile14_sdot(a_10_4, b2, s6);
            let v7 = vld1q_s32(block.add(120) as *const i32);
            let s7 = vreinterpretq_s8_s32(v7);
            a_2_7 = tile14_sdot(a_2_7, b0, s7);
            a_6_6 = tile14_sdot(a_6_6, b1, s7);
            a_10_5 = tile14_sdot(a_10_5, b2, s7);
            let v8 = vld1q_s32(block.add(136) as *const i32);
            let s8 = vreinterpretq_s8_s32(v8);
            a_2_8 = tile14_sdot(a_2_8, b0, s8);
            a_6_7 = tile14_sdot(a_6_7, b1, s8);
            a_10_6 = tile14_sdot(a_10_6, b2, s8);
        }
        let rp_2 = gp.add(TILE14_GA_OFF[2]);
        let tp_2 = tap.add(TILE14_GA_OFF[2]);
        tile14_commit_vec!(rp_2, tp_2, 0, a_2_0, vw);
        tile14_commit_vec!(rp_2, tp_2, 4, a_2_1, vw);
        tile14_commit_vec!(rp_2, tp_2, 8, a_2_2, vw);
        tile14_commit_vec!(rp_2, tp_2, 12, a_2_3, vw);
        tile14_commit_vec!(rp_2, tp_2, 16, a_2_4, vw);
        tile14_commit_vec!(rp_2, tp_2, 20, a_2_5, vw);
        tile14_commit_vec!(rp_2, tp_2, 24, a_2_6, vw);
        tile14_commit_vec!(rp_2, tp_2, 28, a_2_7, vw);
        tile14_commit_vec!(rp_2, tp_2, 32, a_2_8, vw);
        let rp_6 = gp.add(TILE14_GA_OFF[6]);
        let tp_6 = tap.add(TILE14_GA_OFF[6]);
        tile14_commit_vec!(rp_6, tp_6, 0, a_6_0, vw);
        tile14_commit_vec!(rp_6, tp_6, 4, a_6_1, vw);
        tile14_commit_vec!(rp_6, tp_6, 8, a_6_2, vw);
        tile14_commit_vec!(rp_6, tp_6, 12, a_6_3, vw);
        tile14_commit_vec!(rp_6, tp_6, 16, a_6_4, vw);
        tile14_commit_vec!(rp_6, tp_6, 20, a_6_5, vw);
        tile14_commit_vec!(rp_6, tp_6, 24, a_6_6, vw);
        tile14_commit_vec!(rp_6, tp_6, 28, a_6_7, vw);
        let rp_10 = gp.add(TILE14_GA_OFF[10]);
        let tp_10 = tap.add(TILE14_GA_OFF[10]);
        tile14_commit_vec!(rp_10, tp_10, 0, a_10_0, vw);
        tile14_commit_vec!(rp_10, tp_10, 4, a_10_1, vw);
        tile14_commit_vec!(rp_10, tp_10, 8, a_10_2, vw);
        tile14_commit_vec!(rp_10, tp_10, 12, a_10_3, vw);
        tile14_commit_vec!(rp_10, tp_10, 16, a_10_4, vw);
        tile14_commit_vec!(rp_10, tp_10, 20, a_10_5, vw);
        tile14_commit_vec!(rp_10, tp_10, 24, a_10_6, vw);
    }
    {
        let mut a_14_0 = vdupq_n_s32(0);
        let mut a_14_1 = vdupq_n_s32(0);
        let mut a_14_2 = vdupq_n_s32(0);
        let mut a_14_3 = vdupq_n_s32(0);
        let mut a_14_4 = vdupq_n_s32(0);
        let mut a_14_5 = vdupq_n_s32(0);
        let mut a_18_0 = vdupq_n_s32(0);
        let mut a_18_1 = vdupq_n_s32(0);
        let mut a_18_2 = vdupq_n_s32(0);
        let mut a_18_3 = vdupq_n_s32(0);
        let mut a_18_4 = vdupq_n_s32(0);
        let mut a_22_0 = vdupq_n_s32(0);
        let mut a_22_1 = vdupq_n_s32(0);
        let mut a_22_2 = vdupq_n_s32(0);
        let mut a_22_3 = vdupq_n_s32(0);
        for g in 0..ng {
            let block = feats.add(g * (TILE14_B_LEN * 4));
            let v3 = vld1q_s32(block.add(56) as *const i32);
            let s3 = vreinterpretq_s8_s32(v3);
            let b3 = vreinterpretq_s8_s32(vdupq_laneq_s32(v3, 0));
            a_14_0 = tile14_sdot(a_14_0, b3, s3);
            let v4 = vld1q_s32(block.add(72) as *const i32);
            let s4 = vreinterpretq_s8_s32(v4);
            let b4 = vreinterpretq_s8_s32(vdupq_laneq_s32(v4, 0));
            a_14_1 = tile14_sdot(a_14_1, b3, s4);
            a_18_0 = tile14_sdot(a_18_0, b4, s4);
            let v5 = vld1q_s32(block.add(88) as *const i32);
            let s5 = vreinterpretq_s8_s32(v5);
            let b5 = vreinterpretq_s8_s32(vdupq_laneq_s32(v5, 0));
            a_14_2 = tile14_sdot(a_14_2, b3, s5);
            a_18_1 = tile14_sdot(a_18_1, b4, s5);
            a_22_0 = tile14_sdot(a_22_0, b5, s5);
            let v6 = vld1q_s32(block.add(104) as *const i32);
            let s6 = vreinterpretq_s8_s32(v6);
            a_14_3 = tile14_sdot(a_14_3, b3, s6);
            a_18_2 = tile14_sdot(a_18_2, b4, s6);
            a_22_1 = tile14_sdot(a_22_1, b5, s6);
            let v7 = vld1q_s32(block.add(120) as *const i32);
            let s7 = vreinterpretq_s8_s32(v7);
            a_14_4 = tile14_sdot(a_14_4, b3, s7);
            a_18_3 = tile14_sdot(a_18_3, b4, s7);
            a_22_2 = tile14_sdot(a_22_2, b5, s7);
            let v8 = vld1q_s32(block.add(136) as *const i32);
            let s8 = vreinterpretq_s8_s32(v8);
            a_14_5 = tile14_sdot(a_14_5, b3, s8);
            a_18_4 = tile14_sdot(a_18_4, b4, s8);
            a_22_3 = tile14_sdot(a_22_3, b5, s8);
        }
        let rp_14 = gp.add(TILE14_GA_OFF[14]);
        let tp_14 = tap.add(TILE14_GA_OFF[14]);
        tile14_commit_vec!(rp_14, tp_14, 0, a_14_0, vw);
        tile14_commit_vec!(rp_14, tp_14, 4, a_14_1, vw);
        tile14_commit_vec!(rp_14, tp_14, 8, a_14_2, vw);
        tile14_commit_vec!(rp_14, tp_14, 12, a_14_3, vw);
        tile14_commit_vec!(rp_14, tp_14, 16, a_14_4, vw);
        tile14_commit_vec!(rp_14, tp_14, 20, a_14_5, vw);
        let rp_18 = gp.add(TILE14_GA_OFF[18]);
        let tp_18 = tap.add(TILE14_GA_OFF[18]);
        tile14_commit_vec!(rp_18, tp_18, 0, a_18_0, vw);
        tile14_commit_vec!(rp_18, tp_18, 4, a_18_1, vw);
        tile14_commit_vec!(rp_18, tp_18, 8, a_18_2, vw);
        tile14_commit_vec!(rp_18, tp_18, 12, a_18_3, vw);
        tile14_commit_vec!(rp_18, tp_18, 16, a_18_4, vw);
        let rp_22 = gp.add(TILE14_GA_OFF[22]);
        let tp_22 = tap.add(TILE14_GA_OFF[22]);
        tile14_commit_vec!(rp_22, tp_22, 0, a_22_0, vw);
        tile14_commit_vec!(rp_22, tp_22, 4, a_22_1, vw);
        tile14_commit_vec!(rp_22, tp_22, 8, a_22_2, vw);
        tile14_commit_vec!(rp_22, tp_22, 12, a_22_3, vw);
    }
    {
        let mut a_26_0 = vdupq_n_s32(0);
        let mut a_26_1 = vdupq_n_s32(0);
        let mut a_26_2 = vdupq_n_s32(0);
        let mut a_30_0 = vdupq_n_s32(0);
        let mut a_30_1 = vdupq_n_s32(0);
        let mut a_34_0 = vdupq_n_s32(0);
        for g in 0..ng {
            let block = feats.add(g * (TILE14_B_LEN * 4));
            let v6 = vld1q_s32(block.add(104) as *const i32);
            let s6 = vreinterpretq_s8_s32(v6);
            let b6 = vreinterpretq_s8_s32(vdupq_laneq_s32(v6, 0));
            a_26_0 = tile14_sdot(a_26_0, b6, s6);
            let v7 = vld1q_s32(block.add(120) as *const i32);
            let s7 = vreinterpretq_s8_s32(v7);
            let b7 = vreinterpretq_s8_s32(vdupq_laneq_s32(v7, 0));
            a_26_1 = tile14_sdot(a_26_1, b6, s7);
            a_30_0 = tile14_sdot(a_30_0, b7, s7);
            let v8 = vld1q_s32(block.add(136) as *const i32);
            let s8 = vreinterpretq_s8_s32(v8);
            let b8 = vreinterpretq_s8_s32(vdupq_laneq_s32(v8, 0));
            a_26_2 = tile14_sdot(a_26_2, b6, s8);
            a_30_1 = tile14_sdot(a_30_1, b7, s8);
            a_34_0 = tile14_sdot(a_34_0, b8, s8);
        }
        let rp_26 = gp.add(TILE14_GA_OFF[26]);
        let tp_26 = tap.add(TILE14_GA_OFF[26]);
        tile14_commit_vec!(rp_26, tp_26, 0, a_26_0, vw);
        tile14_commit_vec!(rp_26, tp_26, 4, a_26_1, vw);
        tile14_commit_vec!(rp_26, tp_26, 8, a_26_2, vw);
        let rp_30 = gp.add(TILE14_GA_OFF[30]);
        let tp_30 = tap.add(TILE14_GA_OFF[30]);
        tile14_commit_vec!(rp_30, tp_30, 0, a_30_0, vw);
        tile14_commit_vec!(rp_30, tp_30, 4, a_30_1, vw);
        let rp_34 = gp.add(TILE14_GA_OFF[34]);
        let tp_34 = tap.add(TILE14_GA_OFF[34]);
        tile14_commit_vec!(rp_34, tp_34, 0, a_34_0, vw);
    }
    {
        let mut a_3_0 = vdupq_n_s32(0);
        let mut a_3_1 = vdupq_n_s32(0);
        let mut a_3_2 = vdupq_n_s32(0);
        let mut a_3_3 = vdupq_n_s32(0);
        let mut a_3_4 = vdupq_n_s32(0);
        let mut a_3_5 = vdupq_n_s32(0);
        let mut a_3_6 = vdupq_n_s32(0);
        let mut a_3_7 = vdupq_n_s32(0);
        let mut a_7_0 = vdupq_n_s32(0);
        let mut a_7_1 = vdupq_n_s32(0);
        let mut a_7_2 = vdupq_n_s32(0);
        let mut a_7_3 = vdupq_n_s32(0);
        let mut a_7_4 = vdupq_n_s32(0);
        let mut a_7_5 = vdupq_n_s32(0);
        let mut a_7_6 = vdupq_n_s32(0);
        let mut a_11_0 = vdupq_n_s32(0);
        let mut a_11_1 = vdupq_n_s32(0);
        let mut a_11_2 = vdupq_n_s32(0);
        let mut a_11_3 = vdupq_n_s32(0);
        let mut a_11_4 = vdupq_n_s32(0);
        let mut a_11_5 = vdupq_n_s32(0);
        for g in 0..ng {
            let block = feats.add(g * (TILE14_B_LEN * 4));
            let v0 = vld1q_s32(block.add(12) as *const i32);
            let s0 = vreinterpretq_s8_s32(v0);
            let b0 = vreinterpretq_s8_s32(vdupq_laneq_s32(v0, 0));
            a_3_0 = tile14_sdot(a_3_0, b0, s0);
            let v1 = vld1q_s32(block.add(28) as *const i32);
            let s1 = vreinterpretq_s8_s32(v1);
            let b1 = vreinterpretq_s8_s32(vdupq_laneq_s32(v1, 0));
            a_3_1 = tile14_sdot(a_3_1, b0, s1);
            a_7_0 = tile14_sdot(a_7_0, b1, s1);
            let v2 = vld1q_s32(block.add(44) as *const i32);
            let s2 = vreinterpretq_s8_s32(v2);
            let b2 = vreinterpretq_s8_s32(vdupq_laneq_s32(v2, 0));
            a_3_2 = tile14_sdot(a_3_2, b0, s2);
            a_7_1 = tile14_sdot(a_7_1, b1, s2);
            a_11_0 = tile14_sdot(a_11_0, b2, s2);
            let v3 = vld1q_s32(block.add(60) as *const i32);
            let s3 = vreinterpretq_s8_s32(v3);
            a_3_3 = tile14_sdot(a_3_3, b0, s3);
            a_7_2 = tile14_sdot(a_7_2, b1, s3);
            a_11_1 = tile14_sdot(a_11_1, b2, s3);
            let v4 = vld1q_s32(block.add(76) as *const i32);
            let s4 = vreinterpretq_s8_s32(v4);
            a_3_4 = tile14_sdot(a_3_4, b0, s4);
            a_7_3 = tile14_sdot(a_7_3, b1, s4);
            a_11_2 = tile14_sdot(a_11_2, b2, s4);
            let v5 = vld1q_s32(block.add(92) as *const i32);
            let s5 = vreinterpretq_s8_s32(v5);
            a_3_5 = tile14_sdot(a_3_5, b0, s5);
            a_7_4 = tile14_sdot(a_7_4, b1, s5);
            a_11_3 = tile14_sdot(a_11_3, b2, s5);
            let v6 = vld1q_s32(block.add(108) as *const i32);
            let s6 = vreinterpretq_s8_s32(v6);
            a_3_6 = tile14_sdot(a_3_6, b0, s6);
            a_7_5 = tile14_sdot(a_7_5, b1, s6);
            a_11_4 = tile14_sdot(a_11_4, b2, s6);
            let v7 = vld1q_s32(block.add(124) as *const i32);
            let s7 = vreinterpretq_s8_s32(v7);
            a_3_7 = tile14_sdot(a_3_7, b0, s7);
            a_7_6 = tile14_sdot(a_7_6, b1, s7);
            a_11_5 = tile14_sdot(a_11_5, b2, s7);
        }
        let rp_3 = gp.add(TILE14_GA_OFF[3]);
        let tp_3 = tap.add(TILE14_GA_OFF[3]);
        tile14_commit_vec!(rp_3, tp_3, 0, a_3_0, vw);
        tile14_commit_vec!(rp_3, tp_3, 4, a_3_1, vw);
        tile14_commit_vec!(rp_3, tp_3, 8, a_3_2, vw);
        tile14_commit_vec!(rp_3, tp_3, 12, a_3_3, vw);
        tile14_commit_vec!(rp_3, tp_3, 16, a_3_4, vw);
        tile14_commit_vec!(rp_3, tp_3, 20, a_3_5, vw);
        tile14_commit_vec!(rp_3, tp_3, 24, a_3_6, vw);
        tile14_commit_vec!(rp_3, tp_3, 28, a_3_7, vw);
        let rp_7 = gp.add(TILE14_GA_OFF[7]);
        let tp_7 = tap.add(TILE14_GA_OFF[7]);
        tile14_commit_vec!(rp_7, tp_7, 0, a_7_0, vw);
        tile14_commit_vec!(rp_7, tp_7, 4, a_7_1, vw);
        tile14_commit_vec!(rp_7, tp_7, 8, a_7_2, vw);
        tile14_commit_vec!(rp_7, tp_7, 12, a_7_3, vw);
        tile14_commit_vec!(rp_7, tp_7, 16, a_7_4, vw);
        tile14_commit_vec!(rp_7, tp_7, 20, a_7_5, vw);
        tile14_commit_vec!(rp_7, tp_7, 24, a_7_6, vw);
        let rp_11 = gp.add(TILE14_GA_OFF[11]);
        let tp_11 = tap.add(TILE14_GA_OFF[11]);
        tile14_commit_vec!(rp_11, tp_11, 0, a_11_0, vw);
        tile14_commit_vec!(rp_11, tp_11, 4, a_11_1, vw);
        tile14_commit_vec!(rp_11, tp_11, 8, a_11_2, vw);
        tile14_commit_vec!(rp_11, tp_11, 12, a_11_3, vw);
        tile14_commit_vec!(rp_11, tp_11, 16, a_11_4, vw);
        tile14_commit_vec!(rp_11, tp_11, 20, a_11_5, vw);
    }
    {
        let mut a_15_0 = vdupq_n_s32(0);
        let mut a_15_1 = vdupq_n_s32(0);
        let mut a_15_2 = vdupq_n_s32(0);
        let mut a_15_3 = vdupq_n_s32(0);
        let mut a_15_4 = vdupq_n_s32(0);
        let mut a_19_0 = vdupq_n_s32(0);
        let mut a_19_1 = vdupq_n_s32(0);
        let mut a_19_2 = vdupq_n_s32(0);
        let mut a_19_3 = vdupq_n_s32(0);
        let mut a_23_0 = vdupq_n_s32(0);
        let mut a_23_1 = vdupq_n_s32(0);
        let mut a_23_2 = vdupq_n_s32(0);
        for g in 0..ng {
            let block = feats.add(g * (TILE14_B_LEN * 4));
            let v3 = vld1q_s32(block.add(60) as *const i32);
            let s3 = vreinterpretq_s8_s32(v3);
            let b3 = vreinterpretq_s8_s32(vdupq_laneq_s32(v3, 0));
            a_15_0 = tile14_sdot(a_15_0, b3, s3);
            let v4 = vld1q_s32(block.add(76) as *const i32);
            let s4 = vreinterpretq_s8_s32(v4);
            let b4 = vreinterpretq_s8_s32(vdupq_laneq_s32(v4, 0));
            a_15_1 = tile14_sdot(a_15_1, b3, s4);
            a_19_0 = tile14_sdot(a_19_0, b4, s4);
            let v5 = vld1q_s32(block.add(92) as *const i32);
            let s5 = vreinterpretq_s8_s32(v5);
            let b5 = vreinterpretq_s8_s32(vdupq_laneq_s32(v5, 0));
            a_15_2 = tile14_sdot(a_15_2, b3, s5);
            a_19_1 = tile14_sdot(a_19_1, b4, s5);
            a_23_0 = tile14_sdot(a_23_0, b5, s5);
            let v6 = vld1q_s32(block.add(108) as *const i32);
            let s6 = vreinterpretq_s8_s32(v6);
            a_15_3 = tile14_sdot(a_15_3, b3, s6);
            a_19_2 = tile14_sdot(a_19_2, b4, s6);
            a_23_1 = tile14_sdot(a_23_1, b5, s6);
            let v7 = vld1q_s32(block.add(124) as *const i32);
            let s7 = vreinterpretq_s8_s32(v7);
            a_15_4 = tile14_sdot(a_15_4, b3, s7);
            a_19_3 = tile14_sdot(a_19_3, b4, s7);
            a_23_2 = tile14_sdot(a_23_2, b5, s7);
        }
        let rp_15 = gp.add(TILE14_GA_OFF[15]);
        let tp_15 = tap.add(TILE14_GA_OFF[15]);
        tile14_commit_vec!(rp_15, tp_15, 0, a_15_0, vw);
        tile14_commit_vec!(rp_15, tp_15, 4, a_15_1, vw);
        tile14_commit_vec!(rp_15, tp_15, 8, a_15_2, vw);
        tile14_commit_vec!(rp_15, tp_15, 12, a_15_3, vw);
        tile14_commit_vec!(rp_15, tp_15, 16, a_15_4, vw);
        let rp_19 = gp.add(TILE14_GA_OFF[19]);
        let tp_19 = tap.add(TILE14_GA_OFF[19]);
        tile14_commit_vec!(rp_19, tp_19, 0, a_19_0, vw);
        tile14_commit_vec!(rp_19, tp_19, 4, a_19_1, vw);
        tile14_commit_vec!(rp_19, tp_19, 8, a_19_2, vw);
        tile14_commit_vec!(rp_19, tp_19, 12, a_19_3, vw);
        let rp_23 = gp.add(TILE14_GA_OFF[23]);
        let tp_23 = tap.add(TILE14_GA_OFF[23]);
        tile14_commit_vec!(rp_23, tp_23, 0, a_23_0, vw);
        tile14_commit_vec!(rp_23, tp_23, 4, a_23_1, vw);
        tile14_commit_vec!(rp_23, tp_23, 8, a_23_2, vw);
    }
    {
        let mut a_27_0 = vdupq_n_s32(0);
        let mut a_27_1 = vdupq_n_s32(0);
        let mut a_31_0 = vdupq_n_s32(0);
        for g in 0..ng {
            let block = feats.add(g * (TILE14_B_LEN * 4));
            let v6 = vld1q_s32(block.add(108) as *const i32);
            let s6 = vreinterpretq_s8_s32(v6);
            let b6 = vreinterpretq_s8_s32(vdupq_laneq_s32(v6, 0));
            a_27_0 = tile14_sdot(a_27_0, b6, s6);
            let v7 = vld1q_s32(block.add(124) as *const i32);
            let s7 = vreinterpretq_s8_s32(v7);
            let b7 = vreinterpretq_s8_s32(vdupq_laneq_s32(v7, 0));
            a_27_1 = tile14_sdot(a_27_1, b6, s7);
            a_31_0 = tile14_sdot(a_31_0, b7, s7);
        }
        let rp_27 = gp.add(TILE14_GA_OFF[27]);
        let tp_27 = tap.add(TILE14_GA_OFF[27]);
        tile14_commit_vec!(rp_27, tp_27, 0, a_27_0, vw);
        tile14_commit_vec!(rp_27, tp_27, 4, a_27_1, vw);
        let rp_31 = gp.add(TILE14_GA_OFF[31]);
        let tp_31 = tap.add(TILE14_GA_OFF[31]);
        tile14_commit_vec!(rp_31, tp_31, 0, a_31_0, vw);
    }
}

#[cfg(target_arch = "aarch64")]
#[inline(never)]
unsafe fn flat_tile14_flush<const NF: usize>(
    row_a: *mut i32,
    row_b: *mut i32,
    tot_a: *mut i32,
    tot_b: *mut i32,
    feats: *const i8,
    ts: *const i8,
    n: usize,
    vw: i32,
) {
    use std::arch::aarch64::*;
    let ng = (n + 3) >> 2;
    let bp = row_b;
    let tap = tot_a;
    let tbp = tot_b;
    let zrow = {
        let mut p = TILE14_ZERO.as_ptr();
        core::arch::asm!(
            "/* {p} */",
            p = inout(reg) p,
            options(nomem, nostack, preserves_flags)
        );
        p
    };
    macro_rules! commit_row {
        ($dst:expr, $tot:expr, $off:expr, $v:expr, $w:expr) => {{
            let v = vmulq_n_s32($v, $w);
            let o = vld1q_s32($dst.add($off));
            let t = vld1q_s32($tot.add($off));
            vst1q_s32($tot.add($off), vsubq_s32(vaddq_s32(t, v), o));
            vst1q_s32($dst.add($off), v);
        }};
    }
    macro_rules! commit_pair {
        ($dst:expr, $tot:expr, $off:expr, $v0:expr, $v1:expr, $w:expr) => {{
            let v0 = vmulq_n_s32($v0, $w);
            let v1 = vmulq_n_s32($v1, $w);
            let o0 = vld1q_s32($dst.add($off));
            let o1 = vld1q_s32($dst.add($off + 4));
            let t0 = vld1q_s32($tot.add($off));
            let t1 = vld1q_s32($tot.add($off + 4));
            vst1q_s32($tot.add($off), vsubq_s32(vaddq_s32(t0, v0), o0));
            vst1q_s32($tot.add($off + 4), vsubq_s32(vaddq_s32(t1, v1), o1));
            vst1q_s32($dst.add($off), v0);
            vst1q_s32($dst.add($off + 4), v1);
        }};
    }
    macro_rules! commit8 {
        ($dst:expr, $tot:expr, $vecs:expr,
         $v0:expr, $v1:expr, $v2:expr, $v3:expr,
         $v4:expr, $v5:expr, $v6:expr, $v7:expr, $w:expr) => {{
            if $vecs > 1 { commit_pair!($dst, $tot, 0, $v0, $v1, $w); }
            else { commit_row!($dst, $tot, 0, $v0, $w); }
            if $vecs > 2 {
                if $vecs > 3 { commit_pair!($dst, $tot, 8, $v2, $v3, $w); }
                else { commit_row!($dst, $tot, 8, $v2, $w); }
            }
            if $vecs > 4 {
                if $vecs > 5 { commit_pair!($dst, $tot, 16, $v4, $v5, $w); }
                else { commit_row!($dst, $tot, 16, $v4, $w); }
            }
            if $vecs > 6 {
                if $vecs > 7 { commit_pair!($dst, $tot, 24, $v6, $v7, $w); }
                else { commit_row!($dst, $tot, 24, $v6, $w); }
            }
        }};
    }
    macro_rules! commit9 {
        ($dst:expr, $tot:expr, $vecs:expr,
         $v0:expr, $v1:expr, $v2:expr, $v3:expr,
         $v4:expr, $v5:expr, $v6:expr, $v7:expr, $v8:expr, $w:expr) => {{
            commit8!($dst, $tot, $vecs, $v0, $v1, $v2, $v3, $v4, $v5, $v6, $v7, $w);
            if $vecs > 8 { commit_row!($dst, $tot, 32, $v8, $w); }
        }};
    }
    let bvecs = (NF + 3) / 4;
    let mut b0 = vld1q_s32(zrow);
    let mut b1 = if bvecs > 1 { vld1q_s32(zrow.add(4)) } else { vdupq_n_s32(0) };
    let mut b2 = if bvecs > 2 { vld1q_s32(zrow.add(8)) } else { vdupq_n_s32(0) };
    let mut b3 = if bvecs > 3 { vld1q_s32(zrow.add(12)) } else { vdupq_n_s32(0) };
    let mut b4 = if bvecs > 4 { vld1q_s32(zrow.add(16)) } else { vdupq_n_s32(0) };
    let mut b5 = if bvecs > 5 { vld1q_s32(zrow.add(20)) } else { vdupq_n_s32(0) };
    let mut b6 = if bvecs > 6 { vld1q_s32(zrow.add(24)) } else { vdupq_n_s32(0) };
    let mut b7 = if bvecs > 7 { vld1q_s32(zrow.add(28)) } else { vdupq_n_s32(0) };
    let mut b8 = if bvecs > 8 { vld1q_s32(zrow.add(32)) } else { vdupq_n_s32(0) };
    for g in 0..ng {
        let block = feats.add(g * (TILE14_B_LEN * 4));
        let tw = vld1q_dup_u32(ts.add(g * 4) as *const u32);
        let tv = vreinterpretq_s8_u32(tw);
        b0 = tile14_sdot(b0, tv, vreinterpretq_s8_s32(vld1q_s32(block as *const i32)));
        if bvecs > 1 { b1 = tile14_sdot(b1, tv, vreinterpretq_s8_s32(vld1q_s32(block.add(16) as *const i32))); }
        if bvecs > 2 { b2 = tile14_sdot(b2, tv, vreinterpretq_s8_s32(vld1q_s32(block.add(32) as *const i32))); }
        if bvecs > 3 { b3 = tile14_sdot(b3, tv, vreinterpretq_s8_s32(vld1q_s32(block.add(48) as *const i32))); }
        if bvecs > 4 { b4 = tile14_sdot(b4, tv, vreinterpretq_s8_s32(vld1q_s32(block.add(64) as *const i32))); }
        if bvecs > 5 { b5 = tile14_sdot(b5, tv, vreinterpretq_s8_s32(vld1q_s32(block.add(80) as *const i32))); }
        if bvecs > 6 { b6 = tile14_sdot(b6, tv, vreinterpretq_s8_s32(vld1q_s32(block.add(96) as *const i32))); }
        if bvecs > 7 { b7 = tile14_sdot(b7, tv, vreinterpretq_s8_s32(vld1q_s32(block.add(112) as *const i32))); }
        if bvecs > 8 { b8 = tile14_sdot(b8, tv, vreinterpretq_s8_s32(vld1q_s32(block.add(128) as *const i32))); }
    }
    commit9!(bp, tbp, bvecs, b0, b1, b2, b3, b4, b5, b6, b7, b8, vw);
    if NF == 24 {
        tile14_flush_gram_24(row_a, tot_a, feats, ng, vw);
        return;
    }
    if NF == 26 {
        tile14_flush_gram_26(row_a, tot_a, feats, ng, vw);
        return;
    }
    if NF == 35 {
        tile14_flush_gram_35(row_a, tot_a, feats, ng, vw);
        return;
    }
    let gp = row_a;
    macro_rules! flush_row {
        ($i:literal, $off:literal) => {{
            if NF > $i {
                let vecs = (NF - $i + 3) / 4;
                let rp = gp.add($off);
                let zp = zrow.add($off);
                let mut a0 = vld1q_s32(zp);
                let mut a1 = if vecs > 1 { vld1q_s32(zp.add(4)) } else { vdupq_n_s32(0) };
                let mut a2 = if vecs > 2 { vld1q_s32(zp.add(8)) } else { vdupq_n_s32(0) };
                let mut a3 = if vecs > 3 { vld1q_s32(zp.add(12)) } else { vdupq_n_s32(0) };
                let mut a4 = if vecs > 4 { vld1q_s32(zp.add(16)) } else { vdupq_n_s32(0) };
                let mut a5 = if vecs > 5 { vld1q_s32(zp.add(20)) } else { vdupq_n_s32(0) };
                let mut a6 = if vecs > 6 { vld1q_s32(zp.add(24)) } else { vdupq_n_s32(0) };
                let mut a7 = if vecs > 7 { vld1q_s32(zp.add(28)) } else { vdupq_n_s32(0) };
                let mut a8 = if vecs > 8 { vld1q_s32(zp.add(32)) } else { vdupq_n_s32(0) };
                for g in 0..ng {
                    let fi = feats
                        .add(g * (TILE14_B_LEN * 4))
                        .add($i * 4);
                    let w = vld1q_dup_u32(fi as *const u32);
                    let va = vreinterpretq_s8_u32(w);
                    a0 = tile14_sdot(a0, va, vreinterpretq_s8_s32(vld1q_s32(fi as *const i32)));
                    if vecs > 1 { a1 = tile14_sdot(a1, va, vreinterpretq_s8_s32(vld1q_s32(fi.add(16) as *const i32))); }
                    if vecs > 2 { a2 = tile14_sdot(a2, va, vreinterpretq_s8_s32(vld1q_s32(fi.add(32) as *const i32))); }
                    if vecs > 3 { a3 = tile14_sdot(a3, va, vreinterpretq_s8_s32(vld1q_s32(fi.add(48) as *const i32))); }
                    if vecs > 4 { a4 = tile14_sdot(a4, va, vreinterpretq_s8_s32(vld1q_s32(fi.add(64) as *const i32))); }
                    if vecs > 5 { a5 = tile14_sdot(a5, va, vreinterpretq_s8_s32(vld1q_s32(fi.add(80) as *const i32))); }
                    if vecs > 6 { a6 = tile14_sdot(a6, va, vreinterpretq_s8_s32(vld1q_s32(fi.add(96) as *const i32))); }
                    if vecs > 7 { a7 = tile14_sdot(a7, va, vreinterpretq_s8_s32(vld1q_s32(fi.add(112) as *const i32))); }
                    if vecs > 8 { a8 = tile14_sdot(a8, va, vreinterpretq_s8_s32(vld1q_s32(fi.add(128) as *const i32))); }
                }
                let tr = tap.add($off);
                commit9!(rp, tr, vecs, a0, a1, a2, a3, a4, a5, a6, a7, a8, vw);
            }
        }};
    }
    macro_rules! flush_pair {
        ($i:literal, $j:literal, $oi:literal, $oj:literal) => {{
            if NF > $j {
                let vi = (NF - $i + 3) / 4;
                let vj = (NF - $j + 3) / 4;
                let rpi = gp.add($oi);
                let zpi = zrow.add($oi);
                let mut a0 = vld1q_s32(zpi);
                let mut a1 = if vi > 1 { vld1q_s32(zpi.add(4)) } else { vdupq_n_s32(0) };
                let mut a2 = if vi > 2 { vld1q_s32(zpi.add(8)) } else { vdupq_n_s32(0) };
                let mut a3 = if vi > 3 { vld1q_s32(zpi.add(12)) } else { vdupq_n_s32(0) };
                let mut a4 = if vi > 4 { vld1q_s32(zpi.add(16)) } else { vdupq_n_s32(0) };
                let mut a5 = if vi > 5 { vld1q_s32(zpi.add(20)) } else { vdupq_n_s32(0) };
                let mut a6 = if vi > 6 { vld1q_s32(zpi.add(24)) } else { vdupq_n_s32(0) };
                let mut a7 = if vi > 7 { vld1q_s32(zpi.add(28)) } else { vdupq_n_s32(0) };
                let mut a8 = if vi > 8 { vld1q_s32(zpi.add(32)) } else { vdupq_n_s32(0) };
                let rpj = gp.add($oj);
                let zpj = zrow.add($oj);
                let mut b0 = vld1q_s32(zpj);
                let mut b1 = if vj > 1 { vld1q_s32(zpj.add(4)) } else { vdupq_n_s32(0) };
                let mut b2 = if vj > 2 { vld1q_s32(zpj.add(8)) } else { vdupq_n_s32(0) };
                let mut b3 = if vj > 3 { vld1q_s32(zpj.add(12)) } else { vdupq_n_s32(0) };
                let mut b4 = if vj > 4 { vld1q_s32(zpj.add(16)) } else { vdupq_n_s32(0) };
                let mut b5 = if vj > 5 { vld1q_s32(zpj.add(20)) } else { vdupq_n_s32(0) };
                let mut b6 = if vj > 6 { vld1q_s32(zpj.add(24)) } else { vdupq_n_s32(0) };
                let mut b7 = if vj > 7 { vld1q_s32(zpj.add(28)) } else { vdupq_n_s32(0) };
                for g in 0..ng {
                    let fi = feats
                        .add(g * (TILE14_B_LEN * 4))
                        .add($i * 4);
                    let wbi = vld1q_dup_u32(fi as *const u32);
                    let vai = vreinterpretq_s8_u32(wbi);
                    let wbj = vld1q_dup_u32(fi.add(16) as *const u32);
                    let vaj = vreinterpretq_s8_u32(wbj);
                    let w0 = vreinterpretq_s8_s32(vld1q_s32(fi as *const i32));
                    a0 = tile14_sdot(a0, vai, w0);
                    if vi > 1 {
                        let w = vreinterpretq_s8_s32(vld1q_s32(fi.add(16) as *const i32));
                        a1 = tile14_sdot(a1, vai, w);
                        b0 = tile14_sdot(b0, vaj, w);
                    }
                    if vi > 2 {
                        let w = vreinterpretq_s8_s32(vld1q_s32(fi.add(32) as *const i32));
                        a2 = tile14_sdot(a2, vai, w);
                        b1 = tile14_sdot(b1, vaj, w);
                    }
                    if vi > 3 {
                        let w = vreinterpretq_s8_s32(vld1q_s32(fi.add(48) as *const i32));
                        a3 = tile14_sdot(a3, vai, w);
                        b2 = tile14_sdot(b2, vaj, w);
                    }
                    if vi > 4 {
                        let w = vreinterpretq_s8_s32(vld1q_s32(fi.add(64) as *const i32));
                        a4 = tile14_sdot(a4, vai, w);
                        b3 = tile14_sdot(b3, vaj, w);
                    }
                    if vi > 5 {
                        let w = vreinterpretq_s8_s32(vld1q_s32(fi.add(80) as *const i32));
                        a5 = tile14_sdot(a5, vai, w);
                        b4 = tile14_sdot(b4, vaj, w);
                    }
                    if vi > 6 {
                        let w = vreinterpretq_s8_s32(vld1q_s32(fi.add(96) as *const i32));
                        a6 = tile14_sdot(a6, vai, w);
                        b5 = tile14_sdot(b5, vaj, w);
                    }
                    if vi > 7 {
                        let w = vreinterpretq_s8_s32(vld1q_s32(fi.add(112) as *const i32));
                        a7 = tile14_sdot(a7, vai, w);
                        b6 = tile14_sdot(b6, vaj, w);
                    }
                    if vi > 8 {
                        let w = vreinterpretq_s8_s32(vld1q_s32(fi.add(128) as *const i32));
                        a8 = tile14_sdot(a8, vai, w);
                        b7 = tile14_sdot(b7, vaj, w);
                    }
                }
                let ti = tap.add($oi);
                let tj = tap.add($oj);
                commit9!(rpi, ti, vi, a0, a1, a2, a3, a4, a5, a6, a7, a8, vw);
                commit8!(rpj, tj, vj, b0, b1, b2, b3, b4, b5, b6, b7, vw);
            } else if NF > $i {
                flush_row!($i, $oi);
            }
        }};
    }
    flush_pair!(0, 4, 0, 140);
    flush_pair!(8, 12, 264, 372);
    flush_pair!(16, 20, 464, 540);
    flush_pair!(24, 28, 600, 644);
    flush_pair!(1, 5, 36, 172);
    flush_pair!(9, 13, 292, 396);
    flush_pair!(17, 21, 484, 556);
    flush_pair!(25, 29, 612, 652);
    flush_pair!(2, 6, 72, 204);
    flush_pair!(10, 14, 320, 420);
    flush_pair!(18, 22, 504, 572);
    flush_pair!(26, 30, 624, 660);
    flush_pair!(3, 7, 108, 236);
    flush_pair!(11, 15, 348, 444);
    flush_pair!(19, 23, 524, 588);
    flush_pair!(27, 31, 636, 668);
    flush_row!(32, 672);
    flush_row!(33, 676);
    flush_row!(34, 680);
}

#[cfg(not(target_arch = "aarch64"))]
#[inline(never)]
unsafe fn flat_tile14_flush<const NF: usize>(
    row_a: *mut i32,
    row_b: *mut i32,
    tot_a: *mut i32,
    tot_b: *mut i32,
    feats: *const i8,
    ts: *const i8,
    n: usize,
    vw: i32,
) {
    #[cfg(target_arch = "x86_64")]
    if crate::x86simd::has_avx2() {
        crate::x86simd::tile14_flush::<NF>(
            row_a, row_b, tot_a, tot_b, feats, ts, n, vw,
        );
        return;
    }
    let ng = (n + 3) >> 2;
    for j in 0..NF {
        let mut acc = 0i32;
        for g in 0..ng {
            let base = g * (TILE14_B_LEN * 4);
            let tbase = g * 4;
            for q in 0..4 {
                let f = *feats.add(base + j * 4 + q) as i32;
                let t = *ts.add(tbase + q) as i32;
                acc = acc.wrapping_add(f.wrapping_mul(t));
            }
        }
        let acc = acc.wrapping_mul(vw);
        let old = *row_b.add(j);
        *row_b.add(j) = acc;
        *tot_b.add(j) = (*tot_b.add(j)).wrapping_add(acc).wrapping_sub(old);
    }
    for i in 0..NF {
        let off = TILE14_GA_OFF[i];
        for j in i..NF {
            let mut acc = 0i32;
            for g in 0..ng {
                let base = g * (TILE14_B_LEN * 4);
                for q in 0..4 {
                    let fi = *feats.add(base + i * 4 + q) as i32;
                    let fj = *feats.add(base + j * 4 + q) as i32;
                    acc = acc.wrapping_add(fi.wrapping_mul(fj));
                }
            }
            let idx = off + j - i;
            let acc = acc.wrapping_mul(vw);
            let old = *row_a.add(idx);
            *row_a.add(idx) = acc;
            *tot_a.add(idx) = (*tot_a.add(idx)).wrapping_add(acc).wrapping_sub(old);
        }
    }
}

/// Deterministic integer Cholesky for the causal tile predictor.
///
/// The factor L is held in Q49 (fits in i64 for the tile Gram range).
/// Product terms keep the top 64 bits of the signed 128-bit product, giving
/// a Q34 scale for the Gram matrix; this matches f64 accuracy while using
/// `smulh`-friendly integer arithmetic. Solved vectors use Q40 in i128.
const TILE14_CHOL_SHIFT: u32 = 49;
const TILE14_GRAM_SHIFT: u32 = TILE14_CHOL_SHIFT * 2 - 64;
const TILE14_VEC_SHIFT: u32 = 40;
const TILE14_RHS_SHIFT: u32 = TILE14_CHOL_SHIFT + TILE14_VEC_SHIFT;
/// Fixed-point equivalent of the old 1e-6 fallback pivot (Q49).
const TILE14_FP_PIVOT_MIN: i64 = 562_949_953;

#[inline(always)]
fn tile14_mulhi(a: i64, b: i64) -> i64 {
    (((a as i128) * (b as i128)) >> 64) as i64
}

#[inline(always)]
fn tile14_make_recip(den: i64) -> (u64, u32) {
    debug_assert!(den > 0);
    let d = den as u64;
    let lz = d.leading_zeros();
    let bits = 64 - lz;
    debug_assert!(bits >= 3);
    let norm = d << lz;
    if norm == 1u64 << 63 {
        return (u64::MAX, bits - 1);
    }
    let dh = norm >> 32;
    let mut q1 = (1u64 << 63) / dh;
    let target95 = 1u128 << 95;
    let nd = norm as u128;
    let mut p95 = (q1 as u128) * nd;
    while p95 > target95 {
        q1 -= 1;
        p95 -= nd;
    }
    let rem95 = target95 - p95;
    let r0 = q1 << 32;
    let e_hi = (rem95 >> 32) as u64;
    let e_lo = (rem95 as u64) << 32;
    let p_lo = (r0 as u128) * (e_lo as u128);
    let q = (r0 as u128) * (e_hi as u128);
    let mut r = r0 + (((q + (p_lo >> 64)) >> 63) as u64);
    let target127 = 1u128 << 127;
    let mut prod = (r as u128) * nd;
    while prod > target127 {
        r -= 1;
        prod -= nd;
    }
    let mut rem = target127 - prod;
    while rem >= nd {
        r += 1;
        rem -= nd;
    }
    (r, bits - 1)
}

/// Divide `abs_sum << 64` by a positive denominator and round to nearest
/// (ties away from zero) using the precomputed reciprocal.
#[inline(always)]
fn tile14_div_shift64(abs_sum: u64, rec: (u64, u32)) -> u64 {
    debug_assert!(rec.1 >= 1 && rec.1 < 64);
    let prod = (abs_sum as u128) * (rec.0 as u128);
    let mut lo = prod as u64;
    let mut hi = (prod >> 64) as u64;
    let s = rec.1;
    let half = 1u64 << (s - 1);
    let (l2, carry) = lo.overflowing_add(half);
    lo = l2;
    hi = hi.wrapping_add(carry as u64);
    (lo >> s) | (hi << (64 - s))
}

/// Divide an arbitrary signed i128 by a positive denominator and round to
/// nearest (ties away from zero), using the same reciprocal representation.
#[inline(always)]
fn tile14_div_round(num: i128, rec: (u64, u32)) -> i64 {
    debug_assert!(rec.1 >= 1 && rec.1 < 64);
    let neg = num < 0;
    let n = num.unsigned_abs();
    let r = rec.0 as u128;
    let lowp = (n as u64 as u128) * r;
    let p = ((n >> 64) as u64 as u128) * r + (lowp >> 64);
    let s = rec.1;
    let lo = p as u64;
    let hi = (p >> 64) as u64;
    let half = 1u64 << (s - 1);
    let (l2, carry) = lo.overflowing_add(half);
    let hi = hi.wrapping_add(carry as u64);
    let q = ((l2 >> s) | (hi << (64 - s))) as i64;
    if neg { -q } else { q }
}

#[inline(always)]
fn tile14_isqrt_u64(s: u64) -> u64 {
    debug_assert!(s <= i64::MAX as u64);
    let mut x = (s as f64).sqrt() as u64;
    if x.wrapping_mul(x) > s {
        x -= 1;
    } else {
        let n = x + 1;
        if n.wrapping_mul(n) <= s {
            x = n;
        }
    }
    x
}

#[inline(always)]
fn tile14_isqrt_round_shift64(s: u64) -> u64 {
    debug_assert!(s > 0);
    let t = tile14_isqrt_u64(s);
    let rem = s - t * t;
    let mut r = (t << 32) + (rem << 31) / t;
    let n = (s as u128) << 64;
    let mut rr = (r as u128) * (r as u128);
    if rr > n {
        let d = rr - n;
        let den = ((r as u128) << 1) >> 32;
        let c = ((d >> 32) as u64) / (den as u64);
        if c < r {
            r -= c;
            rr = (r as u128) * (r as u128);
        }
        while rr > n {
            rr -= ((r as u128) << 1) - 1;
            r -= 1;
        }
    }
    loop {
        let next = rr + ((r as u128) << 1) + 1;
        if next > n {
            break;
        }
        rr = next;
        r += 1;
    }
    let lo = n - rr;
    let up = rr + (r as u128) * 2 + 1 - n;
    if up < lo { r + 1 } else { r }
}


#[inline(always)]
fn tile14_chol_solve<const NF: usize>(
    aug: *const i32,
    rhs: *const i32,
    w_out: &mut [i16],
    shift: i32,
) {
    let mut chol = std::mem::MaybeUninit::<[i64; TILE14_CHOL_LEN]>::uninit();
    let mut inv = std::mem::MaybeUninit::<[(u64, u32); TILE14_MAXF]>::uninit();
    let mut y = std::mem::MaybeUninit::<[i64; TILE14_MAXF]>::uninit();
    let mut wv = std::mem::MaybeUninit::<[i64; TILE14_MAXF]>::uninit();
    unsafe {
        let augp = aug;
        let rhsp = rhs;
        let cp = chol.as_mut_ptr() as *mut i64;
        let invp = inv.as_mut_ptr() as *mut (u64, u32);
        for j in 0..NF {
            let ljoff = *TILE14_CHOL_OFF.get_unchecked(j);
            let lj = cp.add(ljoff);
            let mut sum =
                (*augp.add(*TILE14_GA_OFF.get_unchecked(j)) as i64) << TILE14_GRAM_SHIFT;
            let mut k = 0usize;
            while k + 4 <= j {
                let l0 = *lj.add(k);
                let l1 = *lj.add(k + 1);
                let l2 = *lj.add(k + 2);
                let l3 = *lj.add(k + 3);
                sum -= tile14_mulhi(l0, l0);
                sum -= tile14_mulhi(l1, l1);
                sum -= tile14_mulhi(l2, l2);
                sum -= tile14_mulhi(l3, l3);
                k += 4;
            }
            while k < j {
                let l = *lj.add(k);
                sum -= tile14_mulhi(l, l);
                k += 1;
            }
            let diag = if sum > 0 {
                tile14_isqrt_round_shift64(sum as u64) as i64
            } else {
                TILE14_FP_PIVOT_MIN
            };
            *lj.add(j) = diag;
            let invj = tile14_make_recip(diag);
            *invp.add(j) = invj;
            let gaj = *TILE14_GA_OFF.get_unchecked(j);
            let mut i = j + 1;
            while i + 1 < NF {
                let li = cp.add(*TILE14_CHOL_OFF.get_unchecked(i));
                let li2 = cp.add(*TILE14_CHOL_OFF.get_unchecked(i + 1));
                let mut s0 =
                    (*augp.add(gaj + (i - j)) as i64) << TILE14_GRAM_SHIFT;
                let mut s1 =
                    (*augp.add(gaj + (i + 1 - j)) as i64) << TILE14_GRAM_SHIFT;
                let mut k = 0usize;
                while k + 4 <= j {
                    let b0 = *lj.add(k);
                    let b1 = *lj.add(k + 1);
                    let b2 = *lj.add(k + 2);
                    let b3 = *lj.add(k + 3);
                    s0 -= tile14_mulhi(*li.add(k), b0);
                    s1 -= tile14_mulhi(*li2.add(k), b0);
                    s0 -= tile14_mulhi(*li.add(k + 1), b1);
                    s1 -= tile14_mulhi(*li2.add(k + 1), b1);
                    s0 -= tile14_mulhi(*li.add(k + 2), b2);
                    s1 -= tile14_mulhi(*li2.add(k + 2), b2);
                    s0 -= tile14_mulhi(*li.add(k + 3), b3);
                    s1 -= tile14_mulhi(*li2.add(k + 3), b3);
                    k += 4;
                }
                while k < j {
                    let b = *lj.add(k);
                    s0 -= tile14_mulhi(*li.add(k), b);
                    s1 -= tile14_mulhi(*li2.add(k), b);
                    k += 1;
                }
                let q0 = tile14_div_shift64(s0.unsigned_abs(), invj) as i64;
                let n0 = s0 >> 63;
                *li.add(j) = (q0 ^ n0).wrapping_sub(n0);
                let q1 = tile14_div_shift64(s1.unsigned_abs(), invj) as i64;
                let n1 = s1 >> 63;
                *li2.add(j) = (q1 ^ n1).wrapping_sub(n1);
                i += 2;
            }
            while i < NF {
                let li = cp.add(*TILE14_CHOL_OFF.get_unchecked(i));
                let mut sum =
                    (*augp.add(gaj + (i - j)) as i64) << TILE14_GRAM_SHIFT;
                let mut k = 0usize;
                while k < j {
                    sum -= tile14_mulhi(*li.add(k), *lj.add(k));
                    k += 1;
                }
                let q = tile14_div_shift64(sum.unsigned_abs(), invj) as i64;
                let neg = sum >> 63;
                *li.add(j) = (q ^ neg).wrapping_sub(neg);
                i += 1;
            }
        }
        let yp = y.as_mut_ptr() as *mut i64;
        for i in 0..NF {
            let mut sum = (*rhsp.add(i) as i128) << TILE14_RHS_SHIFT;
            let lioff = *TILE14_CHOL_OFF.get_unchecked(i);
            let mut k = 0;
            while k + 4 <= i {
                sum -= (*cp.add(lioff + k) as i128) * (*yp.add(k) as i128);
                sum -= (*cp.add(lioff + k + 1) as i128) * (*yp.add(k + 1) as i128);
                sum -= (*cp.add(lioff + k + 2) as i128) * (*yp.add(k + 2) as i128);
                sum -= (*cp.add(lioff + k + 3) as i128) * (*yp.add(k + 3) as i128);
                k += 4;
            }
            while k < i {
                sum -= (*cp.add(lioff + k) as i128) * (*yp.add(k) as i128);
                k += 1;
            }
            *yp.add(i) = tile14_div_round(sum, *invp.add(i));
        }
        let wvp = wv.as_mut_ptr() as *mut i64;
        let mut i = NF;
        while i > 0 {
            i -= 1;
            let mut sum = (*yp.add(i) as i128) << TILE14_CHOL_SHIFT;
            let mut k = i + 1;
            let mut idx = (k * (k + 1)) / 2 + i;
            while k + 4 <= NF {
                let a0 = *cp.add(idx);
                let idx1 = idx + k + 1;
                let a1 = *cp.add(idx1);
                let idx2 = idx1 + k + 2;
                let a2 = *cp.add(idx2);
                let idx3 = idx2 + k + 3;
                let a3 = *cp.add(idx3);
                idx = idx3 + k + 4;
                sum -= (a0 as i128) * (*wvp.add(k) as i128);
                sum -= (a1 as i128) * (*wvp.add(k + 1) as i128);
                sum -= (a2 as i128) * (*wvp.add(k + 2) as i128);
                sum -= (a3 as i128) * (*wvp.add(k + 3) as i128);
                k += 4;
            }
            while k < NF {
                sum -= (*cp.add(idx) as i128) * (*wvp.add(k) as i128);
                idx += k + 1;
                k += 1;
            }
            *wvp.add(i) = tile14_div_round(sum, *invp.add(i));
        }
        let rshift = (TILE14_VEC_SHIFT as i32 - shift) as u32;
        let lim = (TILE14_CLAMP as i64) << rshift;
        let half = 1i64 << (rshift - 1);
        let wp = w_out.as_mut_ptr();
        for k in 0..NF {
            let w = (*wvp.add(k)).clamp(-lim, lim);
            let rounded = if w >= 0 {
                (w + half) >> rshift
            } else {
                -(((-w) + half) >> rshift)
            };
            *wp.add(k) = rounded
                .clamp(-(TILE14_CLAMP as i64), TILE14_CLAMP as i64)
                as i16;
        }
    }
}
/// NEON column-blocked matrix-vector product for the PCG tile solver.
///
/// The matrix is symmetric, so output lane `i` accumulates
/// `A[k][i] * x[k]` in increasing `k` order -- bit-identical to the scalar
/// row dot `sum_k A[i][k] * x[k]`, with separate multiply and add rounding.
/// Four output rows advance together in each vector lane, and the rank-1
/// products are stored for the sequential `pap`/`rz_new` reductions.
#[cfg(target_arch = "aarch64")]
#[inline(always)]
unsafe fn tile14_pcg_matvec_neon<const NF: usize>(
    ap: *const f32,
    x: *const f32,
    out: *mut f32,
    prod: *mut f32,
) {
    use std::arch::aarch64::*;
    const S: usize = 36;
    let nv = (NF + 3) / 4;
    let mut a0 = vdupq_n_f32(0.0);
    let mut a1 = vdupq_n_f32(0.0);
    let mut a2 = vdupq_n_f32(0.0);
    let mut a3 = vdupq_n_f32(0.0);
    let mut a4 = vdupq_n_f32(0.0);
    let mut a5 = vdupq_n_f32(0.0);
    let mut a6 = vdupq_n_f32(0.0);
    let mut a7 = vdupq_n_f32(0.0);
    let mut a8 = vdupq_n_f32(0.0);
    macro_rules! mv_step {
        ($k:expr) => {{
            let k = $k;
            let xk = vdupq_n_f32(*x.add(k));
            let row = ap.add(k * S);
            a0 = vaddq_f32(a0, vmulq_f32(vld1q_f32(row), xk));
            if nv > 1 {
                a1 = vaddq_f32(a1, vmulq_f32(vld1q_f32(row.add(4)), xk));
            }
            if nv > 2 {
                a2 = vaddq_f32(a2, vmulq_f32(vld1q_f32(row.add(8)), xk));
            }
            if nv > 3 {
                a3 = vaddq_f32(a3, vmulq_f32(vld1q_f32(row.add(12)), xk));
            }
            if nv > 4 {
                a4 = vaddq_f32(a4, vmulq_f32(vld1q_f32(row.add(16)), xk));
            }
            if nv > 5 {
                a5 = vaddq_f32(a5, vmulq_f32(vld1q_f32(row.add(20)), xk));
            }
            if nv > 6 {
                a6 = vaddq_f32(a6, vmulq_f32(vld1q_f32(row.add(24)), xk));
            }
            if nv > 7 {
                a7 = vaddq_f32(a7, vmulq_f32(vld1q_f32(row.add(28)), xk));
            }
            if nv > 8 {
                a8 = vaddq_f32(a8, vmulq_f32(vld1q_f32(row.add(32)), xk));
            }
        }};
    }
    let mut k = 0usize;
    while k + 4 <= NF {
        mv_step!(k);
        mv_step!(k + 1);
        mv_step!(k + 2);
        mv_step!(k + 3);
        k += 4;
    }
    while k < NF {
        mv_step!(k);
        k += 1;
    }
    macro_rules! store_pair {
        ($off:literal, $acc:ident) => {{
            vst1q_f32(out.add($off), $acc);
            vst1q_f32(
                prod.add($off),
                vmulq_f32(vld1q_f32(x.add($off)), $acc),
            );
        }};
    }
    store_pair!(0, a0);
    if nv > 1 {
        store_pair!(4, a1);
    }
    if nv > 2 {
        store_pair!(8, a2);
    }
    if nv > 3 {
        store_pair!(12, a3);
    }
    if nv > 4 {
        store_pair!(16, a4);
    }
    if nv > 5 {
        store_pair!(20, a5);
    }
    if nv > 6 {
        store_pair!(24, a6);
    }
    if nv > 7 {
        store_pair!(28, a7);
    }
    if nv > 8 {
        store_pair!(32, a8);
    }
}

/// NEON PCG x/r/z update with lane-wise rounding identical to the scalar
/// loop, also producing the rank-1 products for the sequential `rz_new` sum.
#[cfg(target_arch = "aarch64")]
#[inline(always)]
unsafe fn tile14_pcg_update_neon<const NF: usize>(
    xp: *mut f32,
    rp: *mut f32,
    zp: *mut f32,
    pp: *const f32,
    app: *const f32,
    dp: *const f32,
    alpha: f32,
    prod: *mut f32,
) {
    use std::arch::aarch64::*;
    let va = vdupq_n_f32(alpha);
    let mut i = 0usize;
    while i + 4 <= NF {
        let x = vld1q_f32(xp.add(i));
        let p = vld1q_f32(pp.add(i));
        let r = vld1q_f32(rp.add(i));
        let a = vld1q_f32(app.add(i));
        let d = vld1q_f32(dp.add(i));
        let nx = vaddq_f32(x, vmulq_f32(va, p));
        let nr = vsubq_f32(r, vmulq_f32(va, a));
        let nz = vmulq_f32(nr, d);
        vst1q_f32(xp.add(i), nx);
        vst1q_f32(rp.add(i), nr);
        vst1q_f32(zp.add(i), nz);
        vst1q_f32(prod.add(i), vmulq_f32(nr, nz));
        i += 4;
    }
    while i < NF {
        *xp.add(i) += alpha * *pp.add(i);
        *rp.add(i) -= alpha * *app.add(i);
        let nr = *rp.add(i);
        let nz = nr * *dp.add(i);
        *zp.add(i) = nz;
        *prod.add(i) = nr * nz;
        i += 1;
    }
}

/// NEON PCG search-direction update `p = z + beta * p`.
#[cfg(target_arch = "aarch64")]
#[inline(always)]
unsafe fn tile14_pcg_update_p_neon<const NF: usize>(
    pp: *mut f32,
    zp: *const f32,
    beta: f32,
) {
    use std::arch::aarch64::*;
    let vb = vdupq_n_f32(beta);
    let mut i = 0usize;
    while i + 4 <= NF {
        let p = vld1q_f32(pp.add(i));
        let z = vld1q_f32(zp.add(i));
        vst1q_f32(pp.add(i), vaddq_f32(z, vmulq_f32(vb, p)));
        i += 4;
    }
    while i < NF {
        *pp.add(i) = *zp.add(i) + beta * *pp.add(i);
        i += 1;
    }
}

/// Vectorized preconditioned conjugate-gradient solver for the causal tile
/// predictor's normal equations. Warm-starts from the previous weights and
/// falls back to the integer Cholesky solver if a CG step becomes invalid.
#[inline(always)]
fn tile14_pcg_solve<const NF: usize>(
    aug: *const i32,
    rhs: *const i32,
    w_out: &mut [i16],
    shift: i32,
    iters: usize,
    use_avx2: bool,
) -> bool {
    #[cfg(not(target_arch = "x86_64"))]
    let _ = use_avx2;
    const S: usize = 36;
    let np: usize = NF;
    let scale = (1i32 << shift) as f32;
    let mut am = std::mem::MaybeUninit::<[f32; S * S]>::uninit();
    let mut x = [0f32; S];
    let mut r = [0f32; S];
    let mut z = [0f32; S];
    let mut p = [0f32; S];
    let mut apv = [0f32; S];
    let mut invd = [0f32; S];
    unsafe {
        let mut prod_buf = std::mem::MaybeUninit::<[f32; S]>::uninit();
        let prodp = prod_buf.as_mut_ptr() as *mut f32;
        let augp = aug;
        let rhsp = rhs;
        let ap = am.as_mut_ptr() as *mut f32;
        let xp = x.as_mut_ptr();
        let rp = r.as_mut_ptr();
        let zp = z.as_mut_ptr();
        let pp = p.as_mut_ptr();
        let app = apv.as_mut_ptr();
        let dp = invd.as_mut_ptr();
        #[cfg(target_arch = "x86_64")]
        let did_avx_init = if use_avx2 {
            crate::x86simd::tile14_pcg_init::<NF>(
                augp,
                w_out.as_ptr(),
                scale,
                ap,
                xp,
                zp,
                dp,
            );
            true
        } else {
            false
        };
        #[cfg(not(target_arch = "x86_64"))]
        let did_avx_init = false;
        if !did_avx_init {
            // Convert the packed upper triangle contiguously first, then mirror
            // it into the lower triangle. This avoids interleaved scatter stores
            // in the conversion loop without changing any stored f32 value.
            for i in 0..NF {
                let src = augp.add(*TILE14_GA_OFF.get_unchecked(i));
                let dst = ap.add(i * S + i);
                let len = NF - i;
                let mut t = 0usize;
                while t < len {
                    *dst.add(t) = *src.add(t) as f32;
                    t += 1;
                }
                *xp.add(i) = w_out[i] as f32 / scale;
            }
            for i in 1..NF {
                let row = ap.add(i * S);
                let mut j = 0usize;
                while j < i {
                    *row.add(j) = *ap.add(j * S + i);
                    j += 1;
                }
            }
            let np_pad = (NF + 3) & !3;
            if np_pad > NF {
                for i in 0..NF {
                    let row = ap.add(i * S);
                    let mut j = NF;
                    while j < np_pad {
                        *row.add(j) = 0.0;
                        j += 1;
                    }
                }
            }
            for i in 0..np {
                let d = if i < NF { *ap.add(i * S + i) } else { 1.0 };
                *zp.add(i) = if d > 1.0 { d } else { 1.0 };
                *dp.add(i) = 1.0 / *zp.add(i);
            }
        }
        #[inline(always)]
        unsafe fn rowdot(row: *const f32, x: *const f32, n: usize) -> f32 {
            let mut sum = 0.0f32;
            for k in 0..n {
                sum += *row.add(k) * *x.add(k);
            }
            sum
        }
        #[cfg(any(target_arch = "x86_64", target_arch = "aarch64"))]
        #[inline(always)]
        unsafe fn rowsum(row: *const f32, n: usize) -> f32 {
            let mut sum = 0.0f32;
            for k in 0..n {
                sum += *row.add(k);
            }
            sum
        }
        #[inline(always)]
        unsafe fn rowdot2(
            row0: *const f32,
            row1: *const f32,
            x: *const f32,
            n: usize,
            o0: *mut f32,
            o1: *mut f32,
        ) {
            let mut s0 = 0.0f32;
            let mut s1 = 0.0f32;
            for k in 0..n {
                let xk = *x.add(k);
                s0 += *row0.add(k) * xk;
                s1 += *row1.add(k) * xk;
            }
            *o0 = s0;
            *o1 = s1;
        }
        // Each row keeps its original sequential-k f32 accumulation order so
        // grouped rows share x loads without changing quantized weights.
        #[inline(always)]
        unsafe fn rowdot4(
            row0: *const f32,
            row1: *const f32,
            row2: *const f32,
            row3: *const f32,
            x: *const f32,
            n: usize,
            o0: *mut f32,
            o1: *mut f32,
            o2: *mut f32,
            o3: *mut f32,
        ) {
            let mut s0 = 0.0f32;
            let mut s1 = 0.0f32;
            let mut s2 = 0.0f32;
            let mut s3 = 0.0f32;
            for k in 0..n {
                let xk = *x.add(k);
                s0 += *row0.add(k) * xk;
                s1 += *row1.add(k) * xk;
                s2 += *row2.add(k) * xk;
                s3 += *row3.add(k) * xk;
            }
            *o0 = s0;
            *o1 = s1;
            *o2 = s2;
            *o3 = s3;
        }
        #[inline(always)]
        unsafe fn rowdot8(
            row0: *const f32,
            row1: *const f32,
            row2: *const f32,
            row3: *const f32,
            row4: *const f32,
            row5: *const f32,
            row6: *const f32,
            row7: *const f32,
            x: *const f32,
            n: usize,
            o: *mut f32,
        ) {
            let mut s0 = 0.0f32;
            let mut s1 = 0.0f32;
            let mut s2 = 0.0f32;
            let mut s3 = 0.0f32;
            let mut s4 = 0.0f32;
            let mut s5 = 0.0f32;
            let mut s6 = 0.0f32;
            let mut s7 = 0.0f32;
            for k in 0..n {
                let xk = *x.add(k);
                s0 += *row0.add(k) * xk;
                s1 += *row1.add(k) * xk;
                s2 += *row2.add(k) * xk;
                s3 += *row3.add(k) * xk;
                s4 += *row4.add(k) * xk;
                s5 += *row5.add(k) * xk;
                s6 += *row6.add(k) * xk;
                s7 += *row7.add(k) * xk;
            }
            *o.add(0) = s0;
            *o.add(1) = s1;
            *o.add(2) = s2;
            *o.add(3) = s3;
            *o.add(4) = s4;
            *o.add(5) = s5;
            *o.add(6) = s6;
            *o.add(7) = s7;
        }
        let matvec = |x: *const f32, out: *mut f32| unsafe {
            #[cfg(target_arch = "aarch64")]
            {
                tile14_pcg_matvec_neon::<NF>(ap, x, out, prodp);
            }
            #[cfg(not(target_arch = "aarch64"))]
            {
            #[cfg(target_arch = "x86_64")]
            if use_avx2 {
                crate::x86simd::tile14_pcg_matvec::<NF>(ap, x, out, prodp);
                return;
            }
            let mut i = 0usize;
            while i + 8 <= NF {
                rowdot8(
                    ap.add(i * S),
                    ap.add((i + 1) * S),
                    ap.add((i + 2) * S),
                    ap.add((i + 3) * S),
                    ap.add((i + 4) * S),
                    ap.add((i + 5) * S),
                    ap.add((i + 6) * S),
                    ap.add((i + 7) * S),
                    x,
                    np,
                    out.add(i),
                );
                i += 8;
            }
            while i + 4 <= NF {
                rowdot4(
                    ap.add(i * S),
                    ap.add((i + 1) * S),
                    ap.add((i + 2) * S),
                    ap.add((i + 3) * S),
                    x,
                    np,
                    out.add(i),
                    out.add(i + 1),
                    out.add(i + 2),
                    out.add(i + 3),
                );
                i += 4;
            }
            while i + 2 <= NF {
                rowdot2(
                    ap.add(i * S),
                    ap.add((i + 1) * S),
                    x,
                    np,
                    out.add(i),
                    out.add(i + 1),
                );
                i += 2;
            }
            if i < NF {
                *out.add(i) = rowdot(ap.add(i * S), x, np);
            }
            }
        };
        matvec(xp, app);
        for i in 0..np {
            let b = if i < NF { *rhsp.add(i) as f32 } else { 0.0 };
            let rr = b - *app.add(i);
            *rp.add(i) = rr;
            let zz = rr * *dp.add(i);
            *zp.add(i) = zz;
            *pp.add(i) = zz;
        }
        let mut rz = rowdot(rp, zp, np);
        if !rz.is_finite() { return false; }
        if rz > 0.0 {
        for _ in 0..iters {
            matvec(pp, app);
            let pap = {
                #[cfg(target_arch = "x86_64")]
                {
                    if use_avx2 {
                        rowsum(prodp, np)
                    } else {
                        rowdot(pp, app, np)
                    }
                }
                #[cfg(target_arch = "aarch64")]
                {
                    rowsum(prodp, np)
                }
                #[cfg(all(
                    not(target_arch = "x86_64"),
                    not(target_arch = "aarch64")
                ))]
                {
                    rowdot(pp, app, np)
                }
            };
            if !pap.is_finite() { return false; }
            if pap <= 0.0 { break; }
            let alpha = rz / pap;
            #[cfg(target_arch = "x86_64")]
            if use_avx2 {
                crate::x86simd::tile14_pcg_update::<NF>(
                    xp, rp, zp, pp as *const f32, app, dp, alpha, prodp,
                );
            } else {
                for i in 0..np {
                    *xp.add(i) += alpha * *pp.add(i);
                    *rp.add(i) -= alpha * *app.add(i);
                    *zp.add(i) = *rp.add(i) * *dp.add(i);
                }
            }
            #[cfg(target_arch = "aarch64")]
            tile14_pcg_update_neon::<NF>(
                xp, rp, zp, pp as *const f32, app, dp, alpha, prodp,
            );
            #[cfg(all(
                not(target_arch = "x86_64"),
                not(target_arch = "aarch64")
            ))]
            for i in 0..np {
                *xp.add(i) += alpha * *pp.add(i);
                *rp.add(i) -= alpha * *app.add(i);
                *zp.add(i) = *rp.add(i) * *dp.add(i);
            }
            let rz_new = {
                #[cfg(target_arch = "x86_64")]
                {
                    if use_avx2 {
                        rowsum(prodp, np)
                    } else {
                        rowdot(rp, zp, np)
                    }
                }
                #[cfg(target_arch = "aarch64")]
                {
                    rowsum(prodp, np)
                }
                #[cfg(all(
                    not(target_arch = "x86_64"),
                    not(target_arch = "aarch64")
                ))]
                {
                    rowdot(rp, zp, np)
                }
            };
            if !rz_new.is_finite() { return false; }
            if rz_new <= 0.0 { break; }
            let beta = rz_new / rz;
            #[cfg(target_arch = "x86_64")]
            if use_avx2 {
                crate::x86simd::tile14_pcg_update_p::<NF>(pp, zp, beta);
            } else {
                for i in 0..np {
                    *pp.add(i) = *zp.add(i) + beta * *pp.add(i);
                }
            }
            #[cfg(target_arch = "aarch64")]
            tile14_pcg_update_p_neon::<NF>(pp, zp, beta);
            #[cfg(all(
                not(target_arch = "x86_64"),
                not(target_arch = "aarch64")
            ))]
            for i in 0..np {
                *pp.add(i) = *zp.add(i) + beta * *pp.add(i);
            }
            rz = rz_new;
        }
        }
        let wp = w_out.as_mut_ptr();
        #[cfg(target_arch = "x86_64")]
        if use_avx2 {
            crate::x86simd::tile14_round_weights::<NF>(xp, wp, scale);
        } else {
            for i in 0..NF {
                let v = (*xp.add(i) * scale)
                    .round()
                    .clamp(-(TILE14_CLAMP as f32), TILE14_CLAMP as f32);
                *wp.add(i) = v as i16;
            }
        }
        #[cfg(not(target_arch = "x86_64"))]
        for i in 0..NF {
            let v = (*xp.add(i) * scale)
                .round()
                .clamp(-(TILE14_CLAMP as f32), TILE14_CLAMP as f32);
            *wp.add(i) = v as i16;
        }
    }
    true
}

const FLAT_RM_ROW: usize = 264;
const FLAT_RM_BASE_OFF: usize = 256;
const FLAT_RM_R0_OFF: usize = 257;
const FLAT_RM_TAIL_MASK: [u16; 72] = [
    0, 0, 0, 0, 0, 0, 0, 0,
    1, 0, 0, 0, 0, 0, 0, 0,
    1, 1, 0, 0, 0, 0, 0, 0,
    1, 1, 1, 0, 0, 0, 0, 0,
    1, 1, 1, 1, 0, 0, 0, 0,
    1, 1, 1, 1, 1, 0, 0, 0,
    1, 1, 1, 1, 1, 1, 0, 0,
    1, 1, 1, 1, 1, 1, 1, 0,
    1, 1, 1, 1, 1, 1, 1, 1,
];
const FLAT_RM_SUFFIX_MASK: [u16; 72] = [
    0, 0, 0, 0, 0, 0, 0, 0,
    0, 0, 0, 0, 0, 0, 0, 1,
    0, 0, 0, 0, 0, 0, 1, 1,
    0, 0, 0, 0, 0, 1, 1, 1,
    0, 0, 0, 0, 1, 1, 1, 1,
    0, 0, 0, 1, 1, 1, 1, 1,
    0, 0, 1, 1, 1, 1, 1, 1,
    0, 1, 1, 1, 1, 1, 1, 1,
    1, 1, 1, 1, 1, 1, 1, 1,
];

#[cfg(target_arch = "aarch64")]
const fn build_cdf_delta_mask17() -> [[u16; 8]; 18] {
    let mut out = [[0u16; 8]; 18];
    let mut n = 0usize;
    while n <= 8 {
        let mut i = 0usize;
        while i < 8 {
            out[n][i] = if i < n { 1 } else { 0 };
            out[9 + n][i] = if i >= n { u16::MAX } else { 0 };
            i += 1;
        }
        n += 1;
    }
    out
}
#[cfg(target_arch = "aarch64")]
static CDF_DELTA_MASK17: [[u16; 8]; 18] = build_cdf_delta_mask17();
/// Companded local-error quantisation for the V21 residual map context.
const FLAT_RM_Q: [u8; 256] = [0, 1, 2, 3, 4, 4, 5, 5, 6, 6, 6, 7, 7, 7, 7, 8, 8, 8, 8, 8, 9, 9, 9, 9, 9, 9, 9, 10, 10, 10, 10, 10, 10, 10, 10, 10, 11, 11, 11, 11, 11, 11, 11, 11, 11, 11, 11, 11, 12, 12, 12, 12, 12, 12, 12, 12, 12, 12, 12, 12, 12, 12, 12, 12, 13, 13, 13, 13, 13, 13, 13, 13, 13, 13, 13, 13, 13, 13, 13, 13, 13, 13, 13, 13, 13, 13, 13, 13, 14, 14, 14, 14, 14, 14, 14, 14, 14, 14, 14, 14, 14, 14, 14, 14, 14, 14, 14, 14, 14, 14, 14, 14, 14, 14, 14, 14, 14, 14, 14, 14, 14, 14, 14, 14, 14, 14, 14, 14, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15, 15];
const fn build_flat_rm_q_pair() -> [u8; 512] {
    let mut t = [0u8; 512];
    let mut i = 0usize;
    while i < 256 {
        let q = FLAT_RM_Q[i];
        t[i] = q << 1;
        t[256 + i] = (q << 1) | 1;
        i += 1;
    }
    t
}
const fn build_flat_rm_q7() -> [u16; 256] {
    let mut t = [0u16; 256];
    let mut i = 0usize;
    while i < 256 {
        t[i] = (FLAT_RM_Q[i] as u16) << 6;
        i += 1;
    }
    t
}
#[repr(C)]
struct FlatRmQTables {
    pair: [u8; 512],
    q7: [u16; 256],
}
static FLAT_RM_Q_TABLES: FlatRmQTables = FlatRmQTables {
    pair: build_flat_rm_q_pair(),
    q7: build_flat_rm_q7(),
};

const fn build_rm_tail_masks() -> [[u16; 8]; 9] {
    let mut out = [[0u16; 8]; 9];
    let mut rem = 0usize;
    while rem < 9 {
        let mut k = 0usize;
        while k < rem {
            out[rem][8 - rem + k] = 1;
            k += 1;
        }
        rem += 1;
    }
    out
}
static RM_TAIL_MASKS: [[u16; 8]; 9] = build_rm_tail_masks();

#[cfg(target_arch = "aarch64")]
#[inline(always)]
unsafe fn rm_ones_u16() -> std::arch::aarch64::uint16x8_t {
    let v: std::arch::aarch64::uint16x8_t;
    core::arch::asm!(
        "movi {v:v}.8h, #1",
        v = out(vreg) v,
        options(nomem, nostack, preserves_flags)
    );
    v
}

#[inline(always)]
fn flat_rm_cdf_add<const SMALL: bool>(row: &mut [u16], len: usize) {
    #[cfg(target_arch = "aarch64")]
    unsafe {
        use std::arch::aarch64::*;
        let ptr = row.as_mut_ptr();
        if SMALL {
            let r0p = ptr.add(FLAT_RM_R0_OFF);
            *r0p = (*r0p).wrapping_add(1);
        }
        if len <= 8 || len >= 248 {
            let is_suf = (len > 128) as usize;
            let m = 0usize.wrapping_sub(is_suf);
            let offset = 248 & m;
            let idx = (len & !m) | (len.wrapping_sub(248).wrapping_add(9) & m);
            let mask = vld1q_u16(CDF_DELTA_MASK17.get_unchecked(idx).as_ptr());
            let p = ptr.add(offset);
            let v = vld1q_u16(p);
            vst1q_u16(p, vaddq_u16(v, mask));
            let basep = ptr.add(FLAT_RM_BASE_OFF);
            *basep = (*basep).wrapping_add(is_suf as u16);
            return;
        }
        if len <= 128 {
            macro_rules! add_prefix {
                ($count:expr, $sign:expr) => {{
                    let mut left = $count;
                    let sign = if SMALL {
                        vdupq_n_u16($sign)
                    } else {
                        rm_ones_u16()
                    };
                    let mut p = ptr;
                    while left >= 32 {
                        let v0: uint16x8_t;
                        let v1: uint16x8_t;
                        let v2: uint16x8_t;
                        let v3: uint16x8_t;
                        core::arch::asm!(
                            "ld1 {{v0.8h, v1.8h, v2.8h, v3.8h}}, [{p}]",
                            out("v0") v0,
                            out("v1") v1,
                            out("v2") v2,
                            out("v3") v3,
                            p = in(reg) p,
                            options(readonly, nostack, preserves_flags)
                        );
                        vst1q_u16_x4(
                            p as *mut u16,
                            uint16x8x4_t(
                                vaddq_u16(v0, sign),
                                vaddq_u16(v1, sign),
                                vaddq_u16(v2, sign),
                                vaddq_u16(v3, sign),
                            ),
                        );
                        p = p.add(32);
                        left -= 32;
                    }
                    if left >= 16 {
                        let p0 = p;
                        let p1 = p.add(8);
                        let v0 = vld1q_u16(p0);
                        let v1 = vld1q_u16(p1);
                        vst1q_u16(p0, vaddq_u16(v0, sign));
                        vst1q_u16(p1, vaddq_u16(v1, sign));
                        p = p.add(16);
                        left -= 16;
                    }
                    if left >= 8 {
                        let v = vld1q_u16(p);
                        vst1q_u16(p, vaddq_u16(v, sign));
                        p = p.add(8);
                        left -= 8;
                    }
                    if left > 0 {
                        let mask =
                            vld1q_u16(FLAT_RM_TAIL_MASK.as_ptr().add(left * 8));
                        let v = vld1q_u16(p);
                        vst1q_u16(p, vaddq_u16(v, mask));
                    }
                }};
            }
            add_prefix!(len, 1u16);
        } else {
            let base = ptr.add(FLAT_RM_BASE_OFF);
            *base = (*base).wrapping_add(1);
            if len < 256 {
                let mut left = 256 - len;
                let mut p = ptr.add(len);
                if left > 8 {
                    let sign = if SMALL {
                        vdupq_n_u16(u16::MAX)
                    } else {
                        rm_ones_u16()
                    };
                    macro_rules! rem_sign {
                        ($v:expr) => {{
                            let v = $v;
                            if SMALL {
                                vaddq_u16(v, sign)
                            } else {
                                vsubq_u16(v, sign)
                            }
                        }};
                    }
                    while left >= 32 {
                        let v0: uint16x8_t;
                        let v1: uint16x8_t;
                        let v2: uint16x8_t;
                        let v3: uint16x8_t;
                        core::arch::asm!(
                            "ld1 {{v0.8h, v1.8h, v2.8h, v3.8h}}, [{p}]",
                            out("v0") v0,
                            out("v1") v1,
                            out("v2") v2,
                            out("v3") v3,
                            p = in(reg) p,
                            options(readonly, nostack, preserves_flags)
                        );
                        vst1q_u16_x4(
                            p as *mut u16,
                            uint16x8x4_t(
                                rem_sign!(v0),
                                rem_sign!(v1),
                                rem_sign!(v2),
                                rem_sign!(v3),
                            ),
                        );
                        p = p.add(32);
                        left -= 32;
                    }
                    if left >= 16 {
                        let p0 = p;
                        let p1 = p.add(8);
                        let v0 = vld1q_u16(p0);
                        let v1 = vld1q_u16(p1);
                        vst1q_u16(p0, rem_sign!(v0));
                        vst1q_u16(p1, rem_sign!(v1));
                        p = p.add(16);
                        left -= 16;
                    }
                    if left >= 8 {
                        let v = vld1q_u16(p);
                        vst1q_u16(p, rem_sign!(v));
                        p = p.add(8);
                        left -= 8;
                    }
                }
                if left > 0 {
                    let mask =
                        vld1q_u16(FLAT_RM_SUFFIX_MASK.as_ptr().add(left * 8));
                    let pend = ptr.add(248);
                    let v = vld1q_u16(pend);
                    vst1q_u16(pend, vsubq_u16(v, mask));
                }
                let _ = p;
            }
        }
    }
    #[cfg(not(target_arch = "aarch64"))]
    {
        if SMALL {
            row[FLAT_RM_R0_OFF] = row[FLAT_RM_R0_OFF].wrapping_add(1);
        }
        if len <= 128 {
            for v in row[..len].iter_mut() {
                *v = v.wrapping_add(1);
            }
        } else {
            row[FLAT_RM_BASE_OFF] = row[FLAT_RM_BASE_OFF].wrapping_add(1);
            for v in row[len..256].iter_mut() {
                *v = v.wrapping_sub(1);
            }
        }
    }
}

#[cfg(target_arch = "aarch64")]
#[inline(never)]
unsafe fn flat_rm_halve_large(cdf: *mut u16) {
    use std::arch::aarch64::*;
    macro_rules! norm_row {
        ($row:expr) => {{
            let row = $row;
            let base = *row.add(FLAT_RM_BASE_OFF);
            let vb = vdupq_n_u16(base);
            let mut p = row;
            let end = row.add(256);
            while p.add(32) <= end {
                let v0: uint16x8_t;
                let v1: uint16x8_t;
                let v2: uint16x8_t;
                let v3: uint16x8_t;
                core::arch::asm!(
                    "ld1 {{v0.8h, v1.8h, v2.8h, v3.8h}}, [{p}]",
                    out("v0") v0,
                    out("v1") v1,
                    out("v2") v2,
                    out("v3") v3,
                    p = in(reg) p,
                    options(readonly, nostack, preserves_flags)
                );
                vst1q_u16_x4(
                    p,
                    uint16x8x4_t(
                        vshrq_n_u16::<1>(vaddq_u16(v0, vb)),
                        vshrq_n_u16::<1>(vaddq_u16(v1, vb)),
                        vshrq_n_u16::<1>(vaddq_u16(v2, vb)),
                        vshrq_n_u16::<1>(vaddq_u16(v3, vb)),
                    ),
                );
                p = p.add(32);
            }
            while p < end {
                *p = (*p).wrapping_add(base) >> 1;
                p = p.add(1);
            }
            *row.add(FLAT_RM_BASE_OFF) = 0;
        }};
    }
    const REG_OFF: [usize; 9] = [
        0, 2048, 4096, 6144, 8192, 10240, 15360, 17408, 19456,
    ];
    for &off in REG_OFF.iter() {
        let base = cdf.add(off * FLAT_RM_ROW);
        for k in 0..128usize {
            for cq in 0..3usize {
                norm_row!(base.add((4 * k + cq) * FLAT_RM_ROW));
                norm_row!(base.add((1024 + 4 * k + cq) * FLAT_RM_ROW));
            }
        }
    }
    let base = cdf.add(14336 * FLAT_RM_ROW);
    for k in 0..256usize {
        for cq in 0..3usize {
            norm_row!(base.add((4 * k + cq) * FLAT_RM_ROW));
        }
    }
}

#[inline]
fn flat_c(v: i32) -> i32 {
    v.clamp(0, 255)
}

#[inline]
fn flat_m(a: i32, b: i32, k: i32) -> i32 {
    (a + b - k).clamp(a.min(b), a.max(b))
}

fn build_prefix_salts() -> [u32; 256] {
    // Unique per-prefix labels packed into the low byte of the context index.
    // Keeping all bit-tree prefixes of a byte inside one 512-byte window of a
    // table (one page, a few cache lines) avoids scattering every bit lookup
    // across the full 8-32 MiB table. Top tree levels share cache-line group
    // 0; depth-5 subtrees are packed four per group in groups 1..7. This
    // preserves the exact context key mapping while cutting TLB/cache misses.
    let mut t = [0u32; 256];
    for pb in 1..32usize {
        t[pb] = (pb - 1) as u32;
    }
    for r in 0..28usize {
        let pb = 32 + r;
        let base = (1 + r / 4) as u32 * 32 + (r % 4) as u32 * 7;
        let nodes = [
            pb,
            pb * 2,
            pb * 2 + 1,
            pb * 4,
            pb * 4 + 1,
            pb * 4 + 2,
            pb * 4 + 3,
        ];
        for (j, &n) in nodes.iter().enumerate() {
            t[n] = base + j as u32;
        }
    }
    let mut spare = [0u32; 28];
    let mut si = 0usize;
    for g in 1..8u32 {
        for off in 28..32u32 {
            spare[si] = g * 32 + off;
            si += 1;
        }
    }
    let mut pi = 0usize;
    for r in 28..32usize {
        let pb = 32 + r;
        let nodes = [
            pb,
            pb * 2,
            pb * 2 + 1,
            pb * 4,
            pb * 4 + 1,
            pb * 4 + 2,
            pb * 4 + 3,
        ];
        for &n in nodes.iter() {
            t[n] = spare[pi];
            pi += 1;
        }
    }
    t
}

const fn build_pred_update_row_cap(limit: u32, cap: u32) -> [u32; 256] {
    let lim = if limit < 4 {
        4
    } else if limit > 255 {
        255
    } else {
        limit
    };
    let mut row = [0u32; 256];
    let mut n = 0usize;
    while n < 256 {
        let carry = ((n as u32) < lim) as u32;
        let mut v = n as u32 + 1;
        let mut bits = 0u32;
        while v > 1 {
            v >>= 1;
            bits += 1;
        }
        let mut shift = 1 + bits;
        if shift > cap {
            shift = cap;
        }
        row[n] = shift | (carry << 16);
        n += 1;
    }
    row
}

#[inline(always)]
fn raw_activity_high(l: u32, u: u32, ul: u32) -> bool {
    #[cfg(target_arch = "aarch64")]
    {
        use std::arch::aarch64::*;
        // SAFETY: NEON is mandatory on aarch64.
        unsafe {
            let vl = vreinterpret_u8_u32(vdup_n_u32(l));
            let vu = vreinterpret_u8_u32(vdup_n_u32(u));
            let vul = vreinterpret_u8_u32(vdup_n_u32(ul));
            let d1 = vabd_u8(vl, vu);
            let d2 = vabd_u8(vu, vul);
            return vmaxv_u8(vqadd_u8(d1, d2)) >= 12;
        }
    }
    #[cfg(not(target_arch = "aarch64"))]
    {
        let act = |a: u8, b: u8, d: u8| -> i32 {
            (a as i32 - b as i32).unsigned_abs() as i32
                + (b as i32 - d as i32).unsigned_abs() as i32
        };
        let lv = [l as u8, (l >> 8) as u8, (l >> 16) as u8, (l >> 24) as u8];
        let uv = [u as u8, (u >> 8) as u8, (u >> 16) as u8, (u >> 24) as u8];
        let ulv = [ul as u8, (ul >> 8) as u8, (ul >> 16) as u8, (ul >> 24) as u8];
        act(lv[0], uv[0], ulv[0]) >= 12
            || act(lv[1], uv[1], ulv[1]) >= 12
            || act(lv[2], uv[2], ulv[2]) >= 12
            || act(lv[3], uv[3], ulv[3]) >= 12
    }
}

#[inline(always)]
fn med_packed(l: u32, u: u32, ul: u32, ch: usize) -> u32 {
    #[cfg(target_arch = "aarch64")]
    {
        use std::arch::aarch64::*;
        // SAFETY: NEON is mandatory on aarch64.
        unsafe {
            let vl = vmovl_u8(vreinterpret_u8_u32(vdup_n_u32(l)));
            let vu = vmovl_u8(vreinterpret_u8_u32(vdup_n_u32(u)));
            let vul = vmovl_u8(vreinterpret_u8_u32(vdup_n_u32(ul)));
            let lo = vminq_u16(vl, vu);
            let hi = vmaxq_u16(vl, vu);
            let p = vqsubq_u16(vaddq_u16(vl, vu), vul);
            let r = vmaxq_u16(lo, vminq_u16(hi, p));
            let out = vget_lane_u32(vreinterpret_u32_u8(vmovn_u16(r)), 0);
            return if ch >= 4 { out } else { out & 0x00ff_ffff };
        }
    }
    #[cfg(not(target_arch = "aarch64"))]
    {
        let med = |a: u32, b: u32, c: u32| -> u32 { med_predict(a, b, c) & 0xff };
        let lv = [l & 0xff, (l >> 8) & 0xff, (l >> 16) & 0xff, (l >> 24) & 0xff];
        let uv = [u & 0xff, (u >> 8) & 0xff, (u >> 16) & 0xff, (u >> 24) & 0xff];
        let ulv = [ul & 0xff, (ul >> 8) & 0xff, (ul >> 16) & 0xff, (ul >> 24) & 0xff];
        let mut out = med(lv[0], uv[0], ulv[0])
            | (med(lv[1], uv[1], ulv[1]) << 8)
            | (med(lv[2], uv[2], ulv[2]) << 16);
        if ch >= 4 {
            out |= med(lv[3], uv[3], ulv[3]) << 24;
        }
        out
    }
}

#[derive(Clone, Copy)]
struct SourceCache {
    /// Packed raw RGBA bytes: R | G<<8 | B<<16 | A<<24.
    l: u32,
    u: u32,
    ul: u32,
    ur: u32,
    med: u32,
    raw_high: bool,
}

impl Default for SourceCache {
    fn default() -> Self {
        Self {
            l: 0,
            u: 0,
            ul: 0,
            ur: 0,
            med: 0,
            raw_high: false,
        }
    }
}

/// Cached compact-table pointers for the fused flat-top5 byte loop. The
/// underlying tables are fixed for the whole image, so the pointer arrays do
/// not need to be reloaded from `Model` on every bit step.
struct FlatTablePtrs {
    ct: [*mut u16; 6],
    ext: [*mut u16; 3],
    extra: [*mut u16; 3],
    ctxa: *mut u16,
    direct_base: u32,
    mask0: u32,
    extra_hash1: u32,
    extra_hash2: u32,
    #[cfg(target_arch = "aarch64")]
    flat_ext_hashes_v: std::arch::aarch64::uint32x4_t,
    #[cfg(target_arch = "aarch64")]
    dense_large_v: std::arch::aarch64::uint32x4_t,
    dense_h13: u32,
}

/// Load the first four cached mixer weight vectors into v4..v7 with one LD1.
#[cfg(target_arch = "aarch64")]
#[inline(always)]
unsafe fn load_mixer_quad_v4(
    p: *const i32,
) -> (
    std::arch::aarch64::int32x4_t,
    std::arch::aarch64::int32x4_t,
    std::arch::aarch64::int32x4_t,
    std::arch::aarch64::int32x4_t,
) {
    use std::arch::aarch64::*;
    let a: int32x4_t;
    let b: int32x4_t;
    let c: int32x4_t;
    let d: int32x4_t;
    core::arch::asm!(
        "ld1 {{v4.4s, v5.4s, v6.4s, v7.4s}}, [{p}]",
        out("v4") a,
        out("v5") b,
        out("v6") c,
        out("v7") d,
        p = in(reg) p,
        options(nostack, preserves_flags, readonly)
    );
    (a, b, c, d)
}

/// Cached large-path first mixer weight row across the eight fused bits.
#[cfg(target_arch = "aarch64")]
type FlatMixerRow24 = [std::arch::aarch64::int32x4_t; 5];
#[cfg(not(target_arch = "aarch64"))]
type FlatMixerRow24 = [i32; 1];

#[cfg(target_arch = "aarch64")]
struct FlatMixerCache {
    pa: FlatMixerRow24,
    m1_base: *mut i32,
    m2_row: *mut i32,
    m3_base: *mut i32,
    mout_base: *mut i32,
    uses2: *mut u16,
    small_out_base: usize,
    large_s2: u32,
}

#[cfg(not(target_arch = "aarch64"))]
struct FlatMixerCache {
    pa: FlatMixerRow24,
    m1_base: *mut i32,
    m2_row: *mut i32,
    m3_base: *mut i32,
    mout_base: *mut i32,
    uses2: *mut u16,
    small_out_base: usize,
    large_s2: u32,
}

impl FlatMixerCache {
    #[inline(always)]
    fn zero() -> Self {
        #[cfg(target_arch = "aarch64")]
        unsafe {
            use std::arch::aarch64::*;
            FlatMixerCache {
                pa: [vdupq_n_s32(0); 5],
                m1_base: std::ptr::null_mut(),
                m2_row: std::ptr::null_mut(),
                m3_base: std::ptr::null_mut(),
                mout_base: std::ptr::null_mut(),
                uses2: std::ptr::null_mut(),
                small_out_base: 0,
                large_s2: 0,
            }
        }
        #[cfg(not(target_arch = "aarch64"))]
        {
            FlatMixerCache {
                pa: [0; 1],
                m1_base: std::ptr::null_mut(),
                m2_row: std::ptr::null_mut(),
                m3_base: std::ptr::null_mut(),
                mout_base: std::ptr::null_mut(),
                uses2: std::ptr::null_mut(),
                small_out_base: 0,
                large_s2: 0,
            }
        }
    }
}

/// Cached RM quantizer vectors across the fused bits.
#[cfg(target_arch = "aarch64")]
pub(crate) struct FlatRmCache {
    mass: [std::arch::aarch64::uint32x4_t; 3],
    mass_lo: std::arch::aarch64::uint16x8_t,
    preds: [std::arch::aarch64::uint32x4_t; 3],
    r0v_lo: std::arch::aarch64::uint16x8_t,
    r0v_hi: std::arch::aarch64::uint16x8_t,
    upper_lo: std::arch::aarch64::uint16x8_t,
    upper_hi: std::arch::aarch64::uint16x8_t,
    s: std::arch::aarch64::int16x8_t,
    l: std::arch::aarch64::uint16x8_t,
    r: std::arch::aarch64::uint16x8_t,
    r0: std::arch::aarch64::uint16x8_t,
    s_hi: std::arch::aarch64::int16x8_t,
    l_hi: std::arch::aarch64::uint16x8_t,
    r_hi: std::arch::aarch64::uint16x8_t,
    r0_hi: std::arch::aarch64::uint16x8_t,
}

#[cfg(not(target_arch = "aarch64"))]
pub(crate) struct FlatRmCache {
    mass: [u32; 16],
    preds: [u32; 16],
    upper: [u16; 16],
    rm: crate::x86simd::RmCacheState,
}

impl FlatRmCache {
    #[inline(always)]
    fn zero() -> Self {
        #[cfg(target_arch = "aarch64")]
        unsafe {
            use std::arch::aarch64::*;
            FlatRmCache {
                mass: [vdupq_n_u32(0); 3],
                mass_lo: vdupq_n_u16(0),
                preds: [vdupq_n_u32(0); 3],
                r0v_lo: vdupq_n_u16(0),
                r0v_hi: vdupq_n_u16(0),
                upper_lo: vdupq_n_u16(0),
                upper_hi: vdupq_n_u16(0),
                s: vdupq_n_s16(0),
                l: vdupq_n_u16(0),
                r: vdupq_n_u16(0),
                r0: vdupq_n_u16(0),
                s_hi: vdupq_n_s16(0),
                l_hi: vdupq_n_u16(0),
                r_hi: vdupq_n_u16(0),
                r0_hi: vdupq_n_u16(0),
            }
        }
        #[cfg(not(target_arch = "aarch64"))]
        {
            FlatRmCache {
                mass: [0; 16],
                preds: [0; 16],
                upper: [0; 16],
                rm: crate::x86simd::RmCacheState::zero(),
            }
        }
    }
}

#[cfg(target_arch = "aarch64")]
#[inline(always)]
pub(crate) unsafe fn flat_rm_large_mass_update<const EXT: bool>(
    cache: &mut FlatRmCache,
    bit: u32,
) {
    use std::arch::aarch64::*;
    let mask = vdupq_n_u32(0u32.wrapping_sub(bit));
    let u0 = vmovl_u16(vget_low_u16(cache.upper_lo));
    let u1 = vmovl_u16(vget_high_u16(cache.upper_lo));
    let m0 = cache.mass[0];
    let m1 = cache.mass[1];
    cache.mass[0] = vbslq_u32(mask, u0, vsubq_u32(m0, u0));
    cache.mass[1] = vbslq_u32(mask, u1, vsubq_u32(m1, u1));
    if EXT {
        let u2 = vmovl_u16(vget_low_u16(cache.upper_hi));
        let m2 = cache.mass[2];
        cache.mass[2] = vbslq_u32(mask, u2, vsubq_u32(m2, u2));
    }
}

#[cfg(target_arch = "aarch64")]
macro_rules! load_row_pair {
    ($rows:expr, $imm:expr) => {{
        let a: usize;
        let b: usize;
        unsafe {
            core::arch::asm!(
                concat!("ldp {r0}, {r1}, [{p}, #", $imm, "]"),
                r0 = out(reg) a,
                r1 = out(reg) b,
                p = in(reg) $rows,
                options(nostack, preserves_flags, readonly)
            );
        }
        (a as *const u16, b as *const u16)
    }};
}

#[cfg(not(target_arch = "aarch64"))]
macro_rules! load_row_pair {
    ($rows:expr, $imm:expr) => {{
        let base = $rows as *const usize;
        let off = match $imm {
            "256" => 32usize,
            "272" => 34usize,
            "288" => 36usize,
            "312" => 39usize,
            "328" => 41usize,
            _ => unreachable!(),
        };
        unsafe {
            (
                *base.add(off) as *const u16,
                *base.add(off + 1) as *const u16,
            )
        }
    }};
}

#[cfg(target_arch = "aarch64")]
macro_rules! store_pair_x {
    ($p:expr, $imm:expr, $a:expr, $b:expr) => {{
        unsafe {
            core::arch::asm!(
                concat!("stp {a}, {b}, [{p}, #", $imm, "]"),
                p = in(reg) $p,
                a = in(reg) $a,
                b = in(reg) $b,
                options(nostack, preserves_flags)
            );
        }
    }};
}

#[cfg(target_arch = "aarch64")]
macro_rules! store_pair_w {
    ($p:expr, $imm:expr, $a:expr, $b:expr) => {{
        unsafe {
            core::arch::asm!(
                concat!("stp {a:w}, {b:w}, [{p}, #", $imm, "]"),
                p = in(reg) $p,
                a = in(reg) $a,
                b = in(reg) $b,
                options(nostack, preserves_flags)
            );
        }
    }};
}

#[cfg(target_arch = "aarch64")]
macro_rules! store_pair_h {
    ($p:expr, $imm:expr, $a:expr, $b:expr) => {{
        let v: u32 = ($a as u32) | (($b as u32) << 8);
        unsafe {
            core::arch::asm!(
                concat!("strh {v:w}, [{p}, #", $imm, "]"),
                p = in(reg) $p,
                v = in(reg) v,
                options(nostack, preserves_flags)
            );
        }
    }};
}

#[cfg(target_arch = "aarch64")]
#[inline(always)]
unsafe fn select_vec_u32(
    mask: std::arch::aarch64::uint32x4_t,
    a: std::arch::aarch64::uint32x4_t,
    b: std::arch::aarch64::uint32x4_t,
) -> std::arch::aarch64::uint32x4_t {
    use std::arch::aarch64::*;
    let mut d: uint32x4_t = b;
    core::arch::asm!(
        "bit {d:v}.16b, {a:v}.16b, {m:v}.16b",
        d = inout(vreg) d,
        a = in(vreg) a,
        m = in(vreg) mask,
        options(pure, nomem, nostack, preserves_flags)
    );
    d
}

#[cfg(target_arch = "aarch64")]
#[inline(always)]
unsafe fn select_vec_u16(
    mask: std::arch::aarch64::uint16x8_t,
    a: std::arch::aarch64::uint16x8_t,
    b: std::arch::aarch64::uint16x8_t,
) -> std::arch::aarch64::uint16x8_t {
    use std::arch::aarch64::*;
    let mut d: uint16x8_t = b;
    core::arch::asm!(
        "bit {d:v}.16b, {a:v}.16b, {m:v}.16b",
        d = inout(vreg) d,
        a = in(vreg) a,
        m = in(vreg) mask,
        options(pure, nomem, nostack, preserves_flags)
    );
    d
}

/// Apply both the bit-dependent RM mass update and the interval advance with
/// one shared bit mask. In the decode kernel these two steps run back-to-back,
/// and sharing the mask plus an in-place BIT select avoids duplicate mask
/// broadcasts and BSL register copies.
#[cfg(target_arch = "aarch64")]
#[inline(always)]
pub(crate) unsafe fn flat_rm_large_update<const EXT: bool>(
    cache: &mut FlatRmCache,
    rows: *const usize,
    bit: u32,
    h_next: u16,
) {
    use std::arch::aarch64::*;
    let mask_u32 = vdupq_n_u32(0u32.wrapping_sub(bit));
    let u0 = vmovl_u16(vget_low_u16(cache.upper_lo));
    let u1 = vmovl_u16(vget_high_u16(cache.upper_lo));
    let m0 = cache.mass[0];
    let m1 = cache.mass[1];
    cache.mass[0] = vbslq_u32(mask_u32, u0, vsubq_u32(m0, u0));
    cache.mass[1] = vbslq_u32(mask_u32, u1, vsubq_u32(m1, u1));
    if EXT {
        let u2 = vmovl_u16(vget_low_u16(cache.upper_hi));
        let m2 = cache.mass[2];
        cache.mass[2] = vbslq_u32(mask_u32, u2, vsubq_u32(m2, u2));
    }
    let mask = vreinterpretq_u16_u32(mask_u32);
    let d = ((bit as i32 * 2 - 1) * (h_next as i32)) as i16;
    let vd = vdupq_n_s16(d);
    let s_new = vaddq_s16(cache.s, vd);
    let sb = vreinterpretq_u8_u16(vreinterpretq_u16_s16(s_new));
    let negmask = vcltzq_s16(s_new);
    let mut x = vdupq_n_u16(0);
    let (p0, p1) = load_row_pair!(rows, "256");
    x = vld1q_lane_u16::<0>(p0.add(vgetq_lane_u8::<0>(sb) as usize), x);
    x = vld1q_lane_u16::<1>(p1.add(vgetq_lane_u8::<2>(sb) as usize), x);
    let (p2, p3) = load_row_pair!(rows, "272");
    x = vld1q_lane_u16::<2>(p2.add(vgetq_lane_u8::<4>(sb) as usize), x);
    x = vld1q_lane_u16::<3>(p3.add(vgetq_lane_u8::<6>(sb) as usize), x);
    let (p4, p5) = load_row_pair!(rows, "288");
    x = vld1q_lane_u16::<4>(p4.add(vgetq_lane_u8::<8>(sb) as usize), x);
    x = vld1q_lane_u16::<5>(p5.add(vgetq_lane_u8::<10>(sb) as usize), x);
    let (p6, p7) = load_row_pair!(rows, "312");
    x = vld1q_lane_u16::<6>(p6.add(vgetq_lane_u8::<12>(sb) as usize), x);
    x = vld1q_lane_u16::<7>(p7.add(vgetq_lane_u8::<14>(sb) as usize), x);
    let x = vaddq_u16(x, vandq_u16(negmask, cache.r0));
    let r_new = vbslq_u16(mask, cache.r, cache.l);
    cache.s = s_new;
    cache.l = x;
    cache.r = r_new;
    let _ = EXT;
}

/// Fused small-profile RM update: advance the interval state first with the
/// load/scatter work front-loaded, then apply the bit-dependent mass update
/// with the same broadcast mask. This replaces the post-kernel mass update
/// macro and shares its mask with the advance.
#[cfg(target_arch = "aarch64")]
#[inline(always)]
pub(crate) unsafe fn flat_rm_small_update(
    cache: &mut FlatRmCache,
    rows: *const usize,
    bit: u32,
    h_next: u16,
) {
    use std::arch::aarch64::*;
    let mask = vdupq_n_u16(0u16.wrapping_sub(bit as u16));
    let upper = vsubq_u16(cache.l, cache.r);
    let d = ((bit as i32 * 2 - 1) * (h_next as i32)) as i16;
    let s_new = vaddq_s16(cache.s, vdupq_n_s16(d));
    let sb = vreinterpretq_u8_u16(vreinterpretq_u16_s16(s_new));
    let negmask = vcltzq_s16(s_new);
    let mut x = vdupq_n_u16(0);
    let (p0, p1) = load_row_pair!(rows, "256");
    x = vld1q_lane_u16::<0>(p0.add(vgetq_lane_u8::<0>(sb) as usize), x);
    x = vld1q_lane_u16::<1>(p1.add(vgetq_lane_u8::<2>(sb) as usize), x);
    let p2 = *rows.add(34) as *const u16;
    x = vld1q_lane_u16::<2>(p2.add(vgetq_lane_u8::<4>(sb) as usize), x);
    let p3 = *rows.add(35) as *const u16;
    x = vld1q_lane_u16::<3>(p3.add(vgetq_lane_u8::<6>(sb) as usize), x);
    let (p4, p5) = load_row_pair!(rows, "288");
    x = vld1q_lane_u16::<4>(p4.add(vgetq_lane_u8::<8>(sb) as usize), x);
    x = vld1q_lane_u16::<5>(p5.add(vgetq_lane_u8::<10>(sb) as usize), x);
    let x = vaddq_u16(x, vandq_u16(negmask, cache.r0));
    let r_new = vbslq_u16(mask, cache.r, cache.l);
    let diff = vsubq_u16(cache.mass_lo, upper);
    cache.mass_lo = vbslq_u16(mask, upper, diff);
    cache.s = s_new;
    cache.l = x;
    cache.r = r_new;
}

#[cfg(target_arch = "aarch64")]
#[inline(always)]
pub(crate) unsafe fn flat_rm_small_advance(
    cache: &mut FlatRmCache,
    rows: *const usize,
    bit: u32,
    h_next: u16,
) {
    use std::arch::aarch64::*;
    let d = ((bit as i32 * 2 - 1) * (h_next as i32)) as i16;
    let s_new = vaddq_s16(cache.s, vdupq_n_s16(d));
    let sb = vreinterpretq_u8_u16(vreinterpretq_u16_s16(s_new));
    let negmask = vcltzq_s16(s_new);
    let mut x = vdupq_n_u16(0);
    let (p0, p1) = load_row_pair!(rows, "256");
    let idx0 = vgetq_lane_u8::<0>(sb) as usize;
    let idx1 = vgetq_lane_u8::<2>(sb) as usize;
    x = vld1q_lane_u16::<0>(p0.add(idx0), x);
    x = vld1q_lane_u16::<1>(p1.add(idx1), x);
    let p2 = *rows.add(34) as *const u16;
    x = vld1q_lane_u16::<2>(p2.add(vgetq_lane_u8::<4>(sb) as usize), x);
    let p3 = *rows.add(35) as *const u16;
    x = vld1q_lane_u16::<3>(p3.add(vgetq_lane_u8::<6>(sb) as usize), x);
    let (p4, p5) = load_row_pair!(rows, "288");
    let idx4 = vgetq_lane_u8::<8>(sb) as usize;
    let idx5 = vgetq_lane_u8::<10>(sb) as usize;
    x = vld1q_lane_u16::<4>(p4.add(idx4), x);
    x = vld1q_lane_u16::<5>(p5.add(idx5), x);
    let x = vaddq_u16(x, vandq_u16(negmask, cache.r0));
    let mask = vdupq_n_u16(0u16.wrapping_sub(bit as u16));
    let r_new = vbslq_u16(mask, cache.r, cache.l);
    cache.s = s_new;
    cache.l = x;
    cache.r = r_new;
}

#[cfg(target_arch = "aarch64")]
#[inline(always)]
pub(crate) unsafe fn flat_rm_large_advance(
    cache: &mut FlatRmCache,
    rows: *const usize,
    bit: u32,
    h_next: u16,
) {
    use std::arch::aarch64::*;
    let d = ((bit as i32 * 2 - 1) * (h_next as i32)) as i16;
    let vd = vdupq_n_s16(d);
    let mask = vdupq_n_u16(0u16.wrapping_sub(bit as u16));
    let s_new = vaddq_s16(cache.s, vd);
    let sb = vreinterpretq_u8_u16(vreinterpretq_u16_s16(s_new));
    let negmask = vcltzq_s16(s_new);
    let mut x = vdupq_n_u16(0);
    let (p0, p1) = load_row_pair!(rows, "256");
    let idx0 = vgetq_lane_u8::<0>(sb) as usize;
    let idx1 = vgetq_lane_u8::<2>(sb) as usize;
    x = vld1q_lane_u16::<0>(p0.add(idx0), x);
    x = vld1q_lane_u16::<1>(p1.add(idx1), x);
    let (p2, p3) = load_row_pair!(rows, "272");
    let idx2 = vgetq_lane_u8::<4>(sb) as usize;
    let idx3 = vgetq_lane_u8::<6>(sb) as usize;
    x = vld1q_lane_u16::<2>(p2.add(idx2), x);
    x = vld1q_lane_u16::<3>(p3.add(idx3), x);
    let (p4, p5) = load_row_pair!(rows, "288");
    let idx4 = vgetq_lane_u8::<8>(sb) as usize;
    let idx5 = vgetq_lane_u8::<10>(sb) as usize;
    x = vld1q_lane_u16::<4>(p4.add(idx4), x);
    x = vld1q_lane_u16::<5>(p5.add(idx5), x);
    let (p6, p7) = load_row_pair!(rows, "312");
    x = vld1q_lane_u16::<6>(p6.add(vgetq_lane_u8::<12>(sb) as usize), x);
    x = vld1q_lane_u16::<7>(p7.add(vgetq_lane_u8::<14>(sb) as usize), x);
    let x = vaddq_u16(x, vandq_u16(negmask, cache.r0));
    let r_new = select_vec_u16(mask, cache.r, cache.l);
    cache.s = s_new;
    cache.l = x;
    cache.r = r_new;
}

/// Self-describing flat-top5 model configuration stored in the container
/// header. Byte 0 holds three 2-bit per-channel schedule menu selections
/// plus the wide-small-table bit; byte 1 holds 2-bit per-channel solver
/// refit-cadence selections; byte 2 holds the low two bits and byte 3 bits
/// 0..2 hold the high bit of the 3-bit per-channel iteration-menu
/// selections. Byte 4 holds three 2-bit per-channel large-profile
/// neighbour-weight selections in bits 0..5 and a 2-bit large-profile
/// solver-candidate selection in bits 6..7. Byte 5 bits 0..5 hold three
/// 2-bit large-profile initial-weight menu selections (0 default,
/// 1 zeroed, 2 halved, 3 negated); bits 6..7 and bytes 6..9 are reserved
/// zero.
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct FlatConfig {
    pub schedules: [u8; 3],
    pub wide_tables: bool,
    pub cadence: [u8; 3],
    pub solver_iters: [u8; 3],
    pub neighbor_weight: [u8; 3],
    pub candidate: u8,
    pub solver_init: [u8; 3],
}

impl FlatConfig {
    pub const BYTE_MASK: u8 = 0x3f;
    pub const WIDE_TABLES_BIT: u8 = 0x40;
    pub const BYTES: usize = 10;

    pub fn to_bytes(self) -> [u8; Self::BYTES] {
        let mut out = [0u8; Self::BYTES];
        let mut v = if self.wide_tables { Self::WIDE_TABLES_BIT } else { 0 };
        v |= (self.schedules[0] & 3)
            | ((self.schedules[1] & 3) << 2)
            | ((self.schedules[2] & 3) << 4);
        out[0] = v;
        let pack = |src: [u8; 3]| {
            (src[0] & 3) | ((src[1] & 3) << 2) | ((src[2] & 3) << 4)
        };
        out[1] = pack(self.cadence);
        out[2] = pack([
            self.solver_iters[0] & 3,
            self.solver_iters[1] & 3,
            self.solver_iters[2] & 3,
        ]);
        out[3] = ((self.solver_iters[0] >> 2) & 1)
            | (((self.solver_iters[1] >> 2) & 1) << 1)
            | (((self.solver_iters[2] >> 2) & 1) << 2);
        out[4] = (self.neighbor_weight[0] & 3)
            | ((self.neighbor_weight[1] & 3) << 2)
            | ((self.neighbor_weight[2] & 3) << 4)
            | ((self.candidate & 3) << 6);
        out[5] = pack(self.solver_init);
        out
    }

    pub fn from_bytes(bytes: &[u8; Self::BYTES]) -> Result<Self, String> {
        if bytes[6..].iter().any(|&v| v != 0) {
            return Err("nonzero reserved bytes in flat config".into());
        }
        if bytes[0] & !(Self::BYTE_MASK | Self::WIDE_TABLES_BIT) != 0
            || bytes[1] & 0xc0 != 0
            || bytes[2] & 0xc0 != 0
            || bytes[3] & !0x07 != 0
            || bytes[5] & 0xc0 != 0
        {
            return Err("invalid flat configuration bits".into());
        }
        let unpack = |v: u8| [v & 3, (v >> 2) & 3, (v >> 4) & 3];
        let lo = unpack(bytes[2]);
        let hi = bytes[3];
        Ok(Self {
            schedules: unpack(bytes[0]),
            wide_tables: bytes[0] & Self::WIDE_TABLES_BIT != 0,
            cadence: unpack(bytes[1]),
            solver_iters: [
                lo[0] | (((hi >> 0) & 1) << 2),
                lo[1] | (((hi >> 1) & 1) << 2),
                lo[2] | (((hi >> 2) & 1) << 2),
            ],
            neighbor_weight: [
                bytes[4] & 3,
                (bytes[4] >> 2) & 3,
                (bytes[4] >> 4) & 3,
            ],
            candidate: (bytes[4] >> 6) & 3,
            solver_init: unpack(bytes[5]),
        })
    }
}

// Small-profile per-channel solver iteration menu (3-bit menu codes).
const SMALL_ITERS_MENU: [usize; 8] = [16, 11, 12, 14, 4, 5, 6, 8];
// Large-profile per-channel solver iteration menu. Code 0 keeps the default
// 8 iterations so zero-initialized large configs remain byte-identical.
const LARGE_ITERS_MENU: [usize; 8] = [8, 0, 1, 4, 5, 6, 10, 12];
// Large-profile per-channel neighbour-weight menus; code 0 keeps the default
// profile strengths [20, 17, 9].
const LARGE_PC_MENU: [[i32; 4]; 3] = [
    [20, 1, 2, 4],
    [17, 1, 2, 4],
    [9, 1, 2, 4],
];
// Large-profile solver candidate menu: sliding Gram window lengths.
const LARGE_FIT_MENU: [usize; 4] = [12, 5, 8, 16];

/// Solver refit cadence menu: 0 keeps the profile default mask, 1 refits
/// every second row, 2 every row, and 3 every fourth row.
#[inline]
fn cadence_mask(code: u8, default_mask: u32) -> u32 {
    match code & 3 {
        0 => default_mask,
        1 => 1,
        2 => 0,
        _ => 3,
    }
}

/// Per-byte context indices carried in locals across the fused bit steps.
#[derive(Clone, Copy)]
struct FlatBitState {
    idx: [u32; 6],
    ext_idx: [u32; 4],
    extra_idx: [u32; 3],
}

#[repr(C)]
pub struct Model<
    const NM: usize = N_MODELS_V11,
    const NP: usize = N_PRED_EXPERTS_V14,
    const NI: usize = N_INPUTS_V14,
> {
    salts: [u8; 256],
    flat_rm_base: [usize; 16],
    flat_act: u8,
    byte_feat: i16,
    flat_med_ref: u8,
    flat_orient: u8,
    flat_out_q: u8,
    flat_tile_pred: u8,
    flat_right2_pred: u8,
    flat_left_pred: u8,
    flat_raw_up: u8,
    flat_up_pred: u8,
    adapt_pred: u8,
    ap_err_cur: Vec<i8>,
    ap_err_prev: Vec<i8>,
    ap_w: [[i32; 4]; 4],
    ap_feat: [i32; 4],
    ap_c: u8,
    ap_idx: usize,
    ap_y: usize,
    _flat_pred_pad: [u8; 15],
    pd_ctx_a: u32,
    ctx_pred_a: Compact16,
    pd_idx_a: usize,
    use_ext: bool,
    small28: bool,
    flat_sched: [&'static [u8; 16]; 4],
    active_sched: &'static [u8; 16],
    sched_is_default: bool,
    avx2: bool,
    fit_rows: usize,
    flat_res_pbyte: u8,
    t17_shift: [i32; 3],
    // Tile weights stay in the solver's +/-8192 range, so i16 is exact.
    tile14_w: Vec<i16>,
    tile14_tot_a: Vec<[i32; TILE14_GA_LEN]>,
    tile14_tot_b: Vec<[i32; TILE14_B_LEN]>,
    tile14_ring_a: Vec<i32>,
    tile14_ring_b: Vec<i32>,
    tile14_cur_t: i32,
    tile14_cur_slot: usize,
    tile14_cur_nf: usize,
    // Contiguous per-sample feature rows. Prediction reads a sample row
    // directly; row flush transposes four rows into the interleaved Gram
    // kernel layout in a small reusable workspace.
    tile14_feat_scratch: Vec<Tile14TileFeat>,
    tile14_t_buf: Vec<i8>,
    tile14_row_cnt: Vec<u8>,
    flat_ct: Option<Vec<Compact16>>,
    flat_ext16: Option<Vec<Compact16>>,
    flat_masks: [u32; N_MODELS_V11],
    flat_ext_masks: [u32; 4],
    flat_bin_table: &'static [u8; 512],
    flat_ctx1_byte: u8,
    direct_base: u32,
    flat_transfer_act: u8,
    flat_blue_route: u8,
    sel2_base: usize,
    sel3_base: usize,
    #[cfg(target_arch = "x86_64")]
    flat_sel3_large_base: usize,
    #[cfg(target_arch = "x86_64")]
    flat_out_base: usize,
    out_fine_base: usize,
    out_coarse_base: usize,
    flat_logits: [i32; 8],
    ext_ptrs: [*const u16; 3],
    extra_ptrs: [*const u16; 3],
    ct_mut_ptrs: [*mut u16; 6],
    ext_mut_ptrs: [*mut u16; 3],
    extra_mut_ptrs: [*mut u16; 3],
    m1_row: *mut i32,
    m2_row: *mut i32,
    m3_row: *mut i32,
    mout_row: *mut i32,
    ctx_a_slots_ptr: *const u16,
    ctx_a_slots_mut: *mut u16,
    res_slots_ptr: *mut u32,
    res_update_row: *const u32,
    big_mask: usize,
    flat_res_idx: usize,
    flat_res_base: usize,
    flat_res: Option<CounterTable>,
    flat_rm_half: u32,
    flat_rm_cdf: Vec<u16>,
    flat_rm_mass: [u32; 16],
    flat_rm_upper: [u16; 16],
    flat_rm_preds: [i32; 16],
    flat_rm_preds8: [u8; 16],
    flat_rm_err_cur: Vec<u8>,
    flat_rm_err_prev: Vec<u8>,
    flat_rm_err_prev2: Vec<u8>,
    flat_rm_err_y: usize,
    flat_rm_bytes: u32,
    flat_rm_bypass: bool,
    flat_ext_hashes: [u32; 4],
    flat_ext_idx: [u32; 4],
    extra_ct: Vec<Compact16>,
    extra_masks: [u32; 4],
    extra_hashes: [u32; 4],
    extra_idx: [u32; 3],
    active_ctx: [u8; NM],
    n_active_ctx: usize,
    dense_hashes: [u32; NM],
    mixer: Mixer,
    mixer_pred: Option<Mixer>,
    mixer3: Option<Mixer>,
    mixer_out: Option<Mixer>,
    idx: [u32; 6],
    _inputs_pad: u64,
    inputs: [i32; NI],
    _after_inputs_pad: u64,
    left_byte: u8,
    prefix: u32,
    bitpos: u32,
    sel_base: usize,
    ch: usize,
    extra_on: bool,
    med_q: u32,
    mix_gate: usize,
    pred_state: usize,
    src_cache: SourceCache,
    raw_prev: Vec<u32>,
    raw_cur: Vec<u32>,
    pred_bytes: [u8; 5],
    stretch_tbl: &'static [i16; 4097],
    stretch_slot: *const i16,
    flat_squash_center: *const i16,
    flat_gate_logit_center: *const i16,
    flat_l3_448_center: *const i16,
    flat_l3_640_center: *const i16,
    layout_channels: u8,
    layout_width: usize,
    cur_x: u32,
    cur_c: u8,
    match_pos: usize,
    pred_base: usize,
    solve_mask: [u32; 3],
    solver_iters: [usize; 3],
    solver_pc: [i32; 3],
    solver_init: [u8; 3],
    large_cadence_default: bool,
    large_blue_start: usize,
    left_red_bin_ptr: *const u8,
    flat_rm_q_ptr: *const u8,
    flat_rm_q_pair_ptr: *const u8,
    flat_salt_premul: [u32; 3 * FLAT_SALT_LABEL_COUNT],
    mix_table_ptrs: [*const u32; 17],
    // Region-copy streams can leave tile slots empty for whole rows. Track
    // whether each ring row/slot carried data so empty flushes and solves can
    // be skipped lazily, without touching non-region images' hot path.
    tile14_ring_nz: Vec<u8>,
    tile14_nz_rows: Vec<u8>,
    tile14_track_nz: bool,
    // Large non-EXT RM wrap values (row[0] + row[256]) cached at byte start
    // on x86 for the generic AVX2 RM prediction path.
    flat_rm_wrap: [u32; 16],
}

impl<const NM: usize, const NP: usize, const NI: usize> Model<NM, NP, NI> {
    pub fn new(total_bytes: usize) -> Self {
        Self::new_with_config(total_bytes, FlatConfig::default())
    }

    pub fn new_with_config(total_bytes: usize, config: FlatConfig) -> Self {
        let original_total = total_bytes;
        let cap = ((usize::BITS - total_bytes.max(1).leading_zeros()) as i32).clamp(10, 24) as u32;
        let small28 = original_total < 2_000_000;
        let solve_mask = if small28 {
            [
                cadence_mask(config.cadence[0], 3),
                cadence_mask(config.cadence[1], 3),
                cadence_mask(config.cadence[2], 7),
            ]
        } else {
            [
                cadence_mask(config.cadence[0], 0),
                cadence_mask(config.cadence[1], 0),
                cadence_mask(config.cadence[2], 1),
            ]
        };
        let large_cadence_default = !small28 && config.cadence == [0, 0, 0];
        let large_blue_start = if !small28 && config.cadence[2] == 0 { 20 } else { 0 };
        let iters_menu: &[usize; 8] = if small28 {
            &SMALL_ITERS_MENU
        } else {
            &LARGE_ITERS_MENU
        };
        let solver_iters = [
            iters_menu[(config.solver_iters[0] & 7) as usize],
            iters_menu[(config.solver_iters[1] & 7) as usize],
            iters_menu[(config.solver_iters[2] & 7) as usize],
        ];
        let solver_pc = if small28 {
            [0; 3]
        } else {
            [
                LARGE_PC_MENU[0][(config.neighbor_weight[0] & 3) as usize],
                LARGE_PC_MENU[1][(config.neighbor_weight[1] & 3) as usize],
                LARGE_PC_MENU[2][(config.neighbor_weight[2] & 3) as usize],
            ]
        };
        let fit_rows = if small28 {
            14
        } else {
            LARGE_FIT_MENU[(config.candidate & 3) as usize]
        };
        let solver_init = if small28 {
            [0; 3]
        } else {
            [
                config.solver_init[0] & 3,
                config.solver_init[1] & 3,
                config.solver_init[2] & 3,
            ]
        };
        let default_sched: &'static [u8; 16] = if small28 {
            &crate::compact::SCHED_SMALL
        } else {
            &crate::compact::SCHED_LARGE
        };
        let sched_menu: [&'static [u8; 16]; 4] = [
            default_sched,
            &crate::compact::SCHED_FAST,
            &crate::compact::SCHED_VERY_FAST,
            &crate::compact::SCHED_SLOW,
        ];
        let flat_sched = [
            sched_menu[(config.schedules[0] & 3) as usize],
            sched_menu[(config.schedules[1] & 3) as usize],
            sched_menu[(config.schedules[2] & 3) as usize],
            default_sched,
        ];
        let sched = flat_sched[0];
        let sched_is_default = if small28 {
            config.schedules[0] & 3 == 0
        } else {
            config.schedules.iter().all(|&v| v & 3 == 0)
        };
        let wide = small28 && config.wide_tables;
        let active_slots: [u8; 6] = if small28 {
            [0, 4, 7, 8, 13, 0]
        } else {
            [1, 4, 5, 7, 8, 13]
        };
        let n_active_ctx = if small28 { 5usize } else { 6usize };
        let table_bits = [17u32, 23, 23, 23, 23, 23];
        let compact_tables: Vec<Compact16> = if small28 {
            let wide_delta = if wide { 2 } else { 0 };
            let real0 = Compact16::new_sched((table_bits[0].min(cap) + 1).min(25), sched);
            // Move one bit of small-profile table budget from the unused
            // extra lane into the dense slot-13 table, and shrink unused
            // placeholder tables so total table memory does not increase.
            let real4 = Compact16::new_sched(
                (table_bits[4].min(cap) + 2 + wide_delta).min(25),
                sched,
            );
            vec![
                real0,
                Compact16::new_sched_min(1, sched, 1),
                Compact16::new_sched_min(1, sched, 1),
                Compact16::new_sched_min(1, sched, 1),
                real4,
            ]
        } else {
            table_bits
                .iter()
                .enumerate()
                .take(6)
                .map(|(i, &b)| {
                    let bits = (b.min(cap) + 1).min(24);
                    let bits = if i == 1 || i == 5 { bits + 1 } else { bits };
                    Compact16::new_sched(bits.min(25), sched)
                })
                .collect()
        };
        let mut flat_masks = [0u32; N_MODELS_V11];
        for (i, c) in compact_tables.iter().enumerate() {
            flat_masks[i] = c.mask() as u32;
        }
        // Small RGB skips the extra context lane; reinvest its hash-table
        // budget in the remaining extended context tables. The extra bit
        // lowers hash collisions once the static confidence lane is active.
        let flat_ext16: Vec<Compact16> = if small28 {
            let wide_delta = if wide { 1 } else { 0 };
            (0..3)
                .map(|e| {
                    // In wide-table mode the extra reallocated bit is funded
                    // by trimming one bit from two extended context tables.
                    let shrink = wide && e < 2;
                    let bits = (cap.min(21) + 1 + wide_delta)
                        .saturating_sub(shrink as u32)
                        .max(8);
                    Compact16::new_sched(bits.min(25), sched)
                })
                .collect()
        } else {
            Vec::new()
        };
        let mut flat_ext_masks = [0u32; 4];
        for (e, c) in flat_ext16.iter().enumerate() {
            flat_ext_masks[e] = c.mask() as u32;
        }
        let extra_ct: Vec<Compact16> = (0..1)
            .map(|_| {
                if small28 {
                    return Compact16::new_sched(8, sched);
                }
                let b = cap.min(23);
                let wide_delta = if wide { 1 } else { 0 };
                Compact16::new_sched((b + 1 + wide_delta).min(25), sched)
            })
            .collect();
        let mut extra_masks = [0u32; 4];
        if let Some(c) = extra_ct.first() {
            let m = c.mask() as u32;
            if small28 { extra_masks[0] = m; } else { extra_masks[2] = m; }
        }
        let mut compact_tables = compact_tables;
        let mut flat_ext16 = flat_ext16;
        let mut extra_ct = extra_ct;
        let mut ct_mut_ptrs = [std::ptr::null_mut::<u16>(); 6];
        for (i, c) in compact_tables.iter_mut().enumerate() {
            ct_mut_ptrs[i] = c.slots_ptr_mut();
        }
        let mut ext_ptrs = [std::ptr::null::<u16>(); 3];
        let mut ext_mut_ptrs = [std::ptr::null_mut::<u16>(); 3];
        for (e, c) in flat_ext16.iter_mut().enumerate() {
            ext_ptrs[e] = c.slots_ptr();
            ext_mut_ptrs[e] = c.slots_ptr_mut();
        }
        let mut extra_ptrs = [std::ptr::null::<u16>(); 3];
        let mut extra_mut_ptrs = [std::ptr::null_mut::<u16>(); 3];
        for (e, c) in extra_ct.iter_mut().enumerate() {
            let slot = if small28 { e } else { 2 };
            extra_ptrs[slot] = c.slots_ptr();
            extra_mut_ptrs[slot] = c.slots_ptr_mut();
        }
        let big_mask = if small28 {
            let mut m = flat_masks[4];
            for e in 0..3usize { m = m.min(flat_ext_masks[e]); }
            m as usize
        } else {
            let mut m = flat_masks[1];
            for a in 2..6usize { m = m.min(flat_masks[a]); }
            m = m.min(extra_masks[2]);
            m as usize
        };
        let raw_salts = build_prefix_salts();
        let mut salts = [0u8; 256];
        for i in 0..256usize {
            salts[i] = (raw_salts[i] & big_mask as u32) as u8;
        }
        let mut ctx_pred_a = Compact16::new(18);
        let ctx_a_slots_ptr = ctx_pred_a.slots_ptr();
        let ctx_a_slots_mut = ctx_pred_a.slots_ptr_mut();
        let mut flat_res = CounterTable::with_limit(12, 63);
        let res_slots_ptr = flat_res.slots_ptr_mut();
        let res_update_row = flat_res.update_row_ptr();
        let mixer_n = if small28 { 8usize } else { 20usize };
        let lr1 = 12u32;
        let mix1_sets = if small28 { 640 } else { 8192 };
        let mixer_init = if small28 { 5 } else { 10 };
        let m3_init = if small28 { 5 } else { 10 };
        let out_init = if small28 { 2 } else { 3 };
        let mut mixer = Mixer::with_lr_scaled(mixer_n, mixer_init, mix1_sets, lr1);
        let pred_init = if small28 { 14 } else { 16 };
        let mp_sets = if small28 { 20480 } else { 5 * 6 * 256 };
        let mut mixer_pred = if small28 {
            // Repurpose the unused small-profile intermediate mixer table as
            // a prefix-conditioned companion output-weight row.
            Mixer::zeroed(8, mp_sets)
        } else {
            Mixer::with_lr_scaled(mixer_n, pred_init, mp_sets, lr1)
        };
        let m3_sets = if small28 { 80 * 256 } else { 3 * 256 * 9 };
        let mut mixer3 = Mixer::with_lr_scaled(mixer_n, m3_init, m3_sets, lr1);
        let flat_squash = std::sync::LazyLock::force(&crate::tables::FLAT_SQUASH);
        let mut mixer_out = if small28 {
            let mut m = Mixer::with_lr_scaled(5, out_init, 10240 * 4, 13);
            for lane in 2..5 {
                m.zero_lane(lane);
            }
            m
        } else {
            let mut m = Mixer::with_lr_scaled(4, out_init, 3 * 256 * 128, 13);
            m.set_lane_val(3, 0);
            m
        };
        mixer.set_squash_table(flat_squash);
        mixer_pred.set_squash_table(flat_squash);
        mixer3.set_squash_table(flat_squash);
        mixer_out.set_squash_table(flat_squash);
        let mixer_pred = Some(mixer_pred);
        let mixer3 = Some(mixer3);
        let mut active_ctx = [0u8; NM];
        for (i, &slot) in active_slots.iter().enumerate() {
            active_ctx[i] = slot;
        }
        let match_pos = 6usize;
        let pred_base = 7usize;
        let mut inputs = [0i32; NI];
        inputs[pred_base] = 256;
        inputs[if small28 { 5 } else { 7 }] = -288;
        Self {
            flat_act: 0,
            byte_feat: 0,
            flat_med_ref: 0,
            flat_orient: 0,
            flat_out_q: 0,
            flat_up_pred: 0,
            flat_tile_pred: 0,
            flat_right2_pred: 0,
            flat_left_pred: 0,
            flat_raw_up: 0,
            adapt_pred: 0,
            ap_err_cur: Vec::new(),
            ap_err_prev: Vec::new(),
            ap_w: [[0; 4]; 4],
            ap_feat: [0; 4],
            ap_c: 0,
            ap_idx: 0,
            ap_y: usize::MAX,
            _flat_pred_pad: [0; 15],
            pd_ctx_a: 0,
            ctx_pred_a,
            pd_idx_a: 0,
            use_ext: false,
            small28,
            flat_sched,
            active_sched: flat_sched[0],
            sched_is_default,
            avx2: crate::x86simd::has_avx2(),
            fit_rows,
            flat_res_pbyte: 0,
            t17_shift: if small28 { [10, 10, 12] } else { [10, 11, 11] },
            tile14_w: Vec::new(),
            tile14_tot_a: Vec::new(),
            tile14_tot_b: Vec::new(),
            tile14_ring_a: Vec::new(),
            tile14_ring_b: Vec::new(),
            tile14_ring_nz: Vec::new(),
            tile14_nz_rows: Vec::new(),
            tile14_track_nz: false,
            flat_rm_wrap: [0; 16],
            tile14_cur_t: 0,
            tile14_cur_slot: 0,
            tile14_cur_nf: 0,
            tile14_feat_scratch: Vec::new(),
            tile14_t_buf: Vec::new(),
            tile14_row_cnt: Vec::new(),
            flat_ct: Some(compact_tables),
            flat_ext16: Some(flat_ext16),
            flat_masks,
            flat_ext_masks,
            flat_bin_table: &FLAT_RES_BIN_GREEN,
            flat_ctx1_byte: 0,
            direct_base: 0,
            flat_transfer_act: 0,
            flat_blue_route: 0,
            sel2_base: 0,
            sel3_base: 0,
            #[cfg(target_arch = "x86_64")]
            flat_sel3_large_base: 0,
            #[cfg(target_arch = "x86_64")]
            flat_out_base: 0,
            out_fine_base: 0,
            out_coarse_base: 0,
            flat_logits: [0; 8],
            ext_ptrs,
            extra_ptrs,
            ct_mut_ptrs,
            ext_mut_ptrs,
            extra_mut_ptrs,
            m1_row: std::ptr::null_mut(),
            m2_row: std::ptr::null_mut(),
            m3_row: std::ptr::null_mut(),
            mout_row: std::ptr::null_mut(),
            ctx_a_slots_ptr,
            ctx_a_slots_mut,
            res_slots_ptr,
            res_update_row,
            big_mask,
            flat_res_idx: 0,
            flat_res_base: 0,
            flat_res: Some(flat_res),
            flat_rm_half: if small28 { 98304 } else { 105900 },
            flat_rm_cdf: Vec::new(),
            flat_rm_base: [0; 16],
            flat_rm_mass: [0; 16],
            flat_rm_upper: [0; 16],
            flat_rm_preds: [0; 16],
            flat_rm_preds8: [0; 16],
            flat_rm_err_cur: Vec::new(),
            flat_rm_err_prev: Vec::new(),
            flat_rm_err_prev2: Vec::new(),
            flat_rm_err_y: usize::MAX,
            flat_rm_bytes: 0,
            flat_rm_bypass: false,
            flat_ext_hashes: [0; 4],
            flat_ext_idx: [0; 4],
            extra_ct,
            extra_masks,
            extra_hashes: [0; 4],
            extra_idx: [0; 3],
            active_ctx,
            n_active_ctx,
            dense_hashes: [0; NM],
            mixer,
            mixer_pred,
            mixer3,
            mixer_out: Some(mixer_out),
            salts,
            idx: [0; 6],
            _inputs_pad: 0,
            inputs,
            _after_inputs_pad: 0,
            left_byte: 0,
            prefix: 1,
            bitpos: 0,
            sel_base: 0,
            ch: 0,
            extra_on: false,
            med_q: 0,
            mix_gate: 0,
            pred_state: 0,
            src_cache: SourceCache::default(),
            raw_prev: Vec::new(),
            raw_cur: Vec::new(),
            pred_bytes: [0; 5],
            stretch_tbl: std::sync::LazyLock::force(&crate::tables::FLAT_STRETCH_PADDED),
            stretch_slot: std::sync::LazyLock::force(&crate::tables::FLAT_STRETCH_SLOT).as_ptr(),
            flat_squash_center: unsafe { flat_squash.as_ptr().add(2048) },
            flat_gate_logit_center: unsafe {
                std::sync::LazyLock::force(&crate::tables::FLAT_GATE_LOGIT)
                    .as_ptr()
                    .add(2048)
            },
            flat_l3_448_center: unsafe {
                crate::tables::FLAT_L3_CLAMP
                    .as_ptr()
                    .add((-crate::tables::FLAT_L3_MIN) as usize)
            },
            flat_l3_640_center: unsafe {
                crate::tables::FLAT_L3_CLAMP
                    .as_ptr()
                    .add(crate::tables::FLAT_L3_LEN + (-crate::tables::FLAT_L3_MIN) as usize)
            },
            layout_channels: 0,
            layout_width: 0,
            cur_x: 0,
            cur_c: 0,
            match_pos,
            pred_base,
            solve_mask,
            solver_iters,
            solver_pc,
            solver_init,
            large_cadence_default,
            large_blue_start,
            left_red_bin_ptr: LEFT_RED_BIN.as_ptr(),
            flat_rm_q_ptr: FLAT_RM_Q.as_ptr(),
            flat_rm_q_pair_ptr: FLAT_RM_Q_TABLES.pair.as_ptr(),
            flat_salt_premul: FLAT_SALT_PREMUL,
            mix_table_ptrs: MIX_TABLE_PTRS,
        }
    }

    /// R40: fill the source-domain neighbourhood cache once for pixel (x,y).
    /// Neighbours are fully decoded; the current pixel's unknown bytes are
    /// never read. Raw rows are accumulated as pixels finish.
    #[inline(always)]
    fn fill_source_cache<const INT: bool, const RGB3: bool>(
        &mut self,
        f: &Frame,
        x: usize,
        y: usize,
        interior: bool,
        l_stored: u32,
    ) {
        let w = f.w as usize;
        if !INT && self.raw_prev.len() != w {
            self.raw_prev.resize(w, 0);
            self.raw_cur.resize(w, 0);
        }
        let ch = if RGB3 { 3usize } else { f.ch };
        let fast = (INT || interior) && (INT || x >= 5) && (RGB3 || ch >= 3);
        if fast {
            let idx = (y * w + x - 1) * ch;
            let ptr = f.img.samples.as_ptr();
            let (l, s0, s1, s2) = unsafe {
                let s0 = l_stored & 0xff;
                let s1 = *ptr.add(idx + 1) as u32;
                let s2 = *ptr.add(idx + 2) as u32;
                let a = if ch >= 4 { *ptr.add(idx + 3) as u32 } else { 0 };
                (
                    ((s0.wrapping_add(s1)) & 0xff)
                        | ((s1 & 0xff) << 8)
                        | (((s2.wrapping_add(s1)) & 0xff) << 16)
                        | ((a & 0xff) << 24),
                    s0,
                    s1,
                    s2,
                )
            };
            // Callers of the fast window satisfy x >= 5 and x + 2 < w,
            // and the vectors were resized to w above.
            unsafe {
                *self.raw_cur.get_unchecked_mut(x - 1) = l;
            }
            let (u, ul, ur) = unsafe {
                (
                    *self.raw_prev.get_unchecked(x),
                    *self.raw_prev.get_unchecked(x - 1),
                    *self.raw_prev.get_unchecked(x + 1),
                )
            };
            let raw_high = raw_activity_high(l, u, ul);
            let med = med_packed(l, u, ul, ch);
            self._flat_pred_pad[1] = s0 as u8;
            self._flat_pred_pad[2] = s1 as u8;
            self._flat_pred_pad[3] = s2 as u8;
            self.src_cache = SourceCache {
                l,
                u,
                ul,
                ur,
                med,
                raw_high,
            };
            return;
        }
        let pack = |raw: [u32; 4]| -> u32 {
            (raw[0] & 0xff)
                | ((raw[1] & 0xff) << 8)
                | ((raw[2] & 0xff) << 16)
                | ((raw[3] & 0xff) << 24)
        };
        if x == 0 && y > 0 && w > 0 {
            let last = pack(f.raw_pixel_at(w as isize - 1, y as isize - 1, false));
            self.raw_cur[w - 1] = last;
            std::mem::swap(&mut self.raw_prev, &mut self.raw_cur);
        }
        let l = if x > 0 {
            let lv = if fast {
                let idx = (y * w + x - 1) * ch;
                let ptr = f.img.samples.as_ptr();
                unsafe {
                    let s0 = l_stored & 0xff;
                    let s1 = *ptr.add(idx + 1) as u32;
                    let s2 = *ptr.add(idx + 2) as u32;
                    let a = if ch >= 4 { *ptr.add(idx + 3) as u32 } else { 0 };
                    ((s0.wrapping_add(s1)) & 0xff)
                        | ((s1 & 0xff) << 8)
                        | (((s2.wrapping_add(s1)) & 0xff) << 16)
                        | ((a & 0xff) << 24)
                }
            } else {
                pack(f.raw_pixel_at(x as isize - 1, y as isize, interior && x >= 5))
            };
            self.raw_cur[x - 1] = lv;
            lv
        } else {
            0
        };
        let u = if y > 0 { self.raw_prev[x] } else { 0 };
        let ul = if y > 0 && x > 0 { self.raw_prev[x - 1] } else { 0 };
        let ur = if y > 0 && x + 1 < w {
            self.raw_prev[x + 1]
        } else {
            0
        };
        let raw_high = ch >= 3 && raw_activity_high(l, u, ul);
        let med = med_packed(l, u, ul, ch);
        self._flat_pred_pad[1] = src_ch0(l) as u8;
        self._flat_pred_pad[2] = ((l >> 8) & 0xff) as u8;
        self._flat_pred_pad[3] = (l >> 16).wrapping_sub(l >> 8) as u8;
        self.src_cache = SourceCache {
            l,
            u,
            ul,
            ur,
            med,
            raw_high,
        };
    }

    /// Configure raster/tile/context layout state for the current model.
    /// Mark a region-copy stream in the first reserved alignment-pad byte so
    /// large RGB green feature generation uses the cache-fresh cross-channel
    /// reuse path only on normal full-raster streams without shifting Model
    /// field offsets.
    #[inline]
    pub(crate) fn set_tile14_region(&mut self, region: bool) {
        self._flat_pred_pad[0] = region as u8;
    }

    /// Select the inverse-square-root activity weighting profile for large
    /// default-fast non-region tile rows (used by the source colour layouts
    /// whose transformed lanes benefit from the finer row weighting).
    #[inline]
    pub(crate) fn set_tile14_fine_activity(&mut self, enabled: bool) {
        self._flat_pred_pad[4] = enabled as u8;
    }

    pub fn configure_layout(&mut self, width: usize, channels: usize, _channel_planar: bool) {
        self.layout_channels = channels as u8;
        self.layout_width = width;
        // RM rows keep u16 counts and are halved globally every flat_rm_half
        // bytes. A row's channel residue (cq) is fixed, so it can receive at
        // most ceil(H / channels) updates per cycle. After a halve its mass is
        // at most 32767, so cap H at 32768 * channels to keep mass <= 65535.
        let row_cap = if !self.small28 && channels != 3 {
            // Generic non-RGB large streams can route all channels to the
            // same RM row; halve before a single row can reach u16 saturation.
            32768u32
        } else {
            32768u32.saturating_mul(channels.max(1) as u32)
        };
        self.flat_rm_half = self.flat_rm_half.min(row_cap);
        self.use_ext = !self.small28 && channels == 3;
        if self.raw_prev.len() != width {
            self.raw_prev.resize(width, 0);
            self.raw_cur.resize(width, 0);
        }
        let cols = (width + TILE14_STRIDE - 1) / TILE14_STRIDE;
        let slots = cols * 3;
        self.tile14_w = vec![0i16; slots * TILE14_B_LEN];
        self.tile14_tot_a = vec![[0i32; TILE14_GA_LEN]; slots];
        self.tile14_tot_b = vec![[0i32; TILE14_B_LEN]; slots];
        self.tile14_ring_a =
            crate::huge_zeroed_vec(self.fit_rows * slots * TILE14_GA_LEN);
        self.tile14_ring_b =
            crate::huge_zeroed_vec(self.fit_rows * slots * TILE14_B_LEN);
        self.tile14_ring_nz = vec![0u8; self.fit_rows * slots];
        self.tile14_nz_rows = vec![0u8; slots];
        self.tile14_track_nz = false;
        // Keep 64 bytes of tail padding for the final 16-byte feature chunk load.
        self.tile14_feat_scratch =
            vec![Tile14TileFeat([0i8; TILE14_TILE_FEAT_BYTES]); cols];
        self.tile14_t_buf = vec![0i8; slots * TILE14_STRIDE];
        self.tile14_row_cnt = vec![0u8; slots];
        let maps = if self.use_ext { 11usize } else { 8usize };
        let rm_total_rows: usize = if self.use_ext {
            21504
        } else if self.small28 {
            6 * 256
        } else {
            7 * 256 + 512
        };
        self.flat_rm_cdf = crate::huge_zeroed_vec(rm_total_rows * FLAT_RM_ROW);
        let cap = width.saturating_mul(channels).saturating_mul(maps) + 16;
        self.flat_rm_err_cur.clear();
        self.flat_rm_err_cur.resize(cap, 0);
        self.flat_rm_err_prev.clear();
        self.flat_rm_err_prev.resize(cap, 0);
        self.flat_rm_err_prev2.clear();
        self.flat_rm_err_prev2.resize(cap, 0);
        self.flat_rm_err_y = usize::MAX;
        self.flat_rm_bytes = 0;
        let ap_len = (width + 4).saturating_mul(channels.max(1)) + 16;
        self.ap_err_cur.clear();
        self.ap_err_cur.resize(ap_len, 0);
        self.ap_err_prev.clear();
        self.ap_err_prev.resize(ap_len, 0);
        self.ap_y = usize::MAX;
        self.ap_w = [[0; 4]; 4];
    }

    #[inline]
    fn tile14_nf(ci: usize) -> (usize, &'static [u8]) {
        match ci {
            0 => (TILE14_F0_V15.len(), &TILE14_F0_V15),
            1 => (TILE14_F1_V15.len(), &TILE14_F1_V15),
            _ => (TILE14_F2.len(), &TILE14_F2),
        }
    }

    #[inline(never)]
    fn tile14_solve_pool<const NF: usize, const SMALL: bool>(
        &mut self,
        slot: usize,
        ring_base_a: usize,
        ring_base_b: usize,
    ) {
        let slots = self.tile14_w.len() / TILE14_B_LEN;
        let ncols = slots / 3;
        let ci = slot % 3;
        let tx = slot / 3;
        let pc: i32 = if !SMALL {
            self.solver_pc[ci]
        } else if ci == 0 { 5 } else if ci == 2 { 9 } else { 6 };
        // Small-profile green now pools neighbouring tile statistics like
        // red/blue, with its own neighbour strength.
        let pool_nb = true;
        let left = if pool_nb && tx > 0 { Some(slot - 3) } else { None };
        let right = if pool_nb && tx + 1 < ncols { Some(slot + 3) } else { None };
        if self.tile14_track_nz {
            let mut data_nz = self.tile14_nz_rows[slot] != 0;
            if let Some(ns) = left {
                data_nz |= self.tile14_nz_rows[ns] != 0;
            }
            if let Some(ns) = right {
                data_nz |= self.tile14_nz_rows[ns] != 0;
            }
            // Ridge-only normal equations with a zero right-hand side have
            // the exact quantized solver result zero.
            if !data_nz {
                let base = slot * TILE14_B_LEN;
                let mut k = 0usize;
                while k < NF {
                    self.tile14_w[base + k] = 0;
                    k += 1;
                }
                return;
            }
        }
        let mut aug = std::mem::MaybeUninit::<[i32; TILE14_GA_LEN]>::uninit();
        let mut rhs = std::mem::MaybeUninit::<[i32; TILE14_MAXF]>::uninit();
        let ridge = 4 * if SMALL {
            if ci == 1 { 3i32 } else { 40i32 }
        } else {
            match ci { 0 => 14, 1 => 21, _ => 20 }
        };
        unsafe {
            let tot_a = self.tile14_tot_a.as_ptr();
            let tot_b = self.tile14_tot_b.as_ptr();
            let ring_a = self.tile14_ring_a.as_ptr();
            let ring_b = self.tile14_ring_b.as_ptr();
            let tslot_a = (*tot_a.add(slot)).as_ptr();
            let tslot_b = (*tot_b.add(slot)).as_ptr();
            let rslot_a = ring_a.add(ring_base_a + slot * TILE14_GA_LEN);
            let rslot_b = ring_b.add(ring_base_b + slot * TILE14_B_LEN);
            let la = left.map(|ns| ((*tot_a.add(ns)).as_ptr(), ring_a.add(ring_base_a + ns * TILE14_GA_LEN)));
            let ra = right.map(|ns| ((*tot_a.add(ns)).as_ptr(), ring_a.add(ring_base_a + ns * TILE14_GA_LEN)));
            let lb = left.map(|ns| ((*tot_b.add(ns)).as_ptr(), ring_b.add(ring_base_b + ns * TILE14_B_LEN)));
            let rb = right.map(|ns| ((*tot_b.add(ns)).as_ptr(), ring_b.add(ring_base_b + ns * TILE14_B_LEN)));
            let augp = aug.as_mut_ptr() as *mut i32;
            let rhsp = rhs.as_mut_ptr() as *mut i32;
            #[cfg(target_arch = "aarch64")]
            {
                use std::arch::aarch64::*;
                if !pool_nb {
                    // Small-image middle-channel solve: own/ring pool only,
                    // preserving the factor-2 newest ring weight.
                    let vnw = vdupq_n_s32(2);
                    for i in 0..NF {
                        let off = *TILE14_GA_OFF.get_unchecked(i);
                        let row_len = NF - i;
                        let end_idx = off + row_len;
                        let mut j = i;
                        while j + 4 <= NF {
                            let idx = off + (j - i);
                            let own = vaddq_s32(
                                vld1q_s32(tslot_a.add(idx)),
                                vmulq_s32(vld1q_s32(rslot_a.add(idx)), vnw),
                            );
                            vst1q_s32(augp.add(idx), own);
                            j += 4;
                        }
                        if j < NF && row_len >= 4 {
                            let idx = end_idx - 4;
                            let own = vaddq_s32(
                                vld1q_s32(tslot_a.add(idx)),
                                vmulq_s32(vld1q_s32(rslot_a.add(idx)), vnw),
                            );
                            vst1q_s32(augp.add(idx), own);
                        } else {
                            while j < NF {
                                let idx = off + (j - i);
                                let own = (*tslot_a.add(idx))
                                    .wrapping_add((*rslot_a.add(idx)).wrapping_mul(2));
                                *augp.add(idx) = own;
                                j += 1;
                            }
                        }
                        *augp.add(off) += ridge;
                    }
                    let mut i = 0usize;
                    while i + 4 <= NF {
                        let own = vaddq_s32(
                            vld1q_s32(tslot_b.add(i)),
                            vmulq_s32(vld1q_s32(rslot_b.add(i)), vnw),
                        );
                        vst1q_s32(rhsp.add(i), own);
                        i += 4;
                    }
                    if i < NF && NF >= 4 {
                        let idx = NF - 4;
                        let own = vaddq_s32(
                            vld1q_s32(tslot_b.add(idx)),
                            vmulq_s32(vld1q_s32(rslot_b.add(idx)), vnw),
                        );
                        vst1q_s32(rhsp.add(idx), own);
                    } else {
                        while i < NF {
                            let own = (*tslot_b.add(i))
                                .wrapping_add((*rslot_b.add(i)).wrapping_mul(2));
                            *rhsp.add(i) = own;
                            i += 1;
                        }
                    }
                } else {
                    let vpc = vdupq_n_s32(pc);
                    let z = vdupq_n_s32(0);
                    let zp = TILE14_ZERO.as_ptr();
                    let (lta, lra) = la.unwrap_or((zp, zp));
                    let (rta, rra) = ra.unwrap_or((zp, zp));
                    let (ltb, lrb) = lb.unwrap_or((zp, zp));
                    let (rtb, rrb) = rb.unwrap_or((zp, zp));
                    macro_rules! solve_build_vec {
                        ($idx:expr) => {{
                            let idx = $idx;
                            let ta = vld1q_s32(tslot_a.add(idx));
                            let ra_ = vld1q_s32(rslot_a.add(idx));
                            let own = if SMALL {
                                vaddq_s32(ta, vaddq_s32(ra_, ra_))
                            } else {
                                vaddq_s32(ta, ra_)
                            };
                            let a = vld1q_s32(lta.add(idx));
                            let b = vld1q_s32(lra.add(idx));
                            let lpart = if SMALL {
                                vaddq_s32(a, vaddq_s32(b, b))
                            } else {
                                vaddq_s32(a, b)
                            };
                            let c = vld1q_s32(rta.add(idx));
                            let d = vld1q_s32(rra.add(idx));
                            let rpart = if SMALL {
                                vaddq_s32(c, vaddq_s32(d, d))
                            } else {
                                vaddq_s32(c, d)
                            };
                            let acc = vaddq_s32(vmlaq_s32(z, own, vpc), vaddq_s32(lpart, rpart));
                            vst1q_s32(augp.add(idx), acc);
                        }};
                    }
                    for i in 0..NF {
                        let off = *TILE14_GA_OFF.get_unchecked(i);
                        let len = NF - i;
                        let mut j = 0usize;
                        while j + 4 <= len {
                            solve_build_vec!(off + j);
                            j += 4;
                        }
                        if j < len {
                            if len >= 4 {
                                solve_build_vec!(off + len - 4);
                            } else {
                                while j < len {
                                    let idx = off + j;
                                    let t = *tslot_a.add(idx);
                                    let r = *rslot_a.add(idx);
                                    let own = if SMALL {
                                        t.wrapping_add(r.wrapping_mul(2))
                                    } else {
                                        t.wrapping_add(r)
                                    };
                                    let mut a = pc.wrapping_mul(own);
                                    let t2 = *lta.add(idx);
                                    let r2 = *lra.add(idx);
                                    a = a.wrapping_add(if SMALL {
                                        t2.wrapping_add(r2.wrapping_mul(2))
                                    } else {
                                        t2.wrapping_add(r2)
                                    });
                                    let t3 = *rta.add(idx);
                                    let r3 = *rra.add(idx);
                                    a = a.wrapping_add(if SMALL {
                                        t3.wrapping_add(r3.wrapping_mul(2))
                                    } else {
                                        t3.wrapping_add(r3)
                                    });
                                    *augp.add(idx) = a;
                                    j += 1;
                                }
                            }
                        }
                        *augp.add(off) += ridge;
                    }
                    macro_rules! solve_rhs_vec {
                        ($idx:expr) => {{
                            let idx = $idx;
                            let t = vld1q_s32(tslot_b.add(idx));
                            let r = vld1q_s32(rslot_b.add(idx));
                            let ownb = if SMALL {
                                vaddq_s32(t, vaddq_s32(r, r))
                            } else {
                                vaddq_s32(t, r)
                            };
                            let a = vld1q_s32(ltb.add(idx));
                            let b = vld1q_s32(lrb.add(idx));
                            let lpart = if SMALL {
                                vaddq_s32(a, vaddq_s32(b, b))
                            } else {
                                vaddq_s32(a, b)
                            };
                            let c = vld1q_s32(rtb.add(idx));
                            let d = vld1q_s32(rrb.add(idx));
                            let rpart = if SMALL {
                                vaddq_s32(c, vaddq_s32(d, d))
                            } else {
                                vaddq_s32(c, d)
                            };
                            let acc = vaddq_s32(vmlaq_s32(z, ownb, vpc), vaddq_s32(lpart, rpart));
                            vst1q_s32(rhsp.add(idx), acc);
                        }};
                    }
                    let mut ri = 0usize;
                    while ri + 4 <= NF {
                        solve_rhs_vec!(ri);
                        ri += 4;
                    }
                    if ri < NF {
                        if NF >= 4 {
                            solve_rhs_vec!(NF - 4);
                        } else {
                            while ri < NF {
                                let i = ri;
                                let t = *tslot_b.add(i);
                                let r = *rslot_b.add(i);
                                let ownb = if SMALL {
                                    t.wrapping_add(r.wrapping_mul(2))
                                } else {
                                    t.wrapping_add(r)
                                };
                                let mut ab = pc.wrapping_mul(ownb);
                                let t2 = *ltb.add(i);
                                let r2 = *lrb.add(i);
                                ab = ab.wrapping_add(if SMALL {
                                    t2.wrapping_add(r2.wrapping_mul(2))
                                } else {
                                    t2.wrapping_add(r2)
                                });
                                let t3 = *rtb.add(i);
                                let r3 = *rrb.add(i);
                                ab = ab.wrapping_add(if SMALL {
                                    t3.wrapping_add(r3.wrapping_mul(2))
                                } else {
                                    t3.wrapping_add(r3)
                                });
                                *rhsp.add(i) = ab;
                                ri += 1;
                            }
                        }
                    }
                }
            }
            #[cfg(not(target_arch = "aarch64"))]
            {
                #[cfg(target_arch = "x86_64")]
                if self.avx2 {
                    let zp = TILE14_ZERO.as_ptr();
                    let (lta_p, lra_p) = la.unwrap_or((zp, zp));
                    let (rta_p, rra_p) = ra.unwrap_or((zp, zp));
                    let (ltb_p, lrb_p) = lb.unwrap_or((zp, zp));
                    let (rtb_p, rrb_p) = rb.unwrap_or((zp, zp));
                    crate::x86simd::tile14_solve_build::<NF, SMALL>(
                        tslot_a,
                        rslot_a,
                        lta_p,
                        lra_p,
                        rta_p,
                        rra_p,
                        tslot_b,
                        rslot_b,
                        ltb_p,
                        lrb_p,
                        rtb_p,
                        rrb_p,
                        augp,
                        rhsp,
                        pc,
                        ridge,
                        pool_nb,
                    );
                } else {
                    for i in 0..NF {
                        let off = *TILE14_GA_OFF.get_unchecked(i);
                        let mut j = i;
                        while j < NF {
                            let idx = off + (j - i);
                            let own = (*tslot_a.add(idx))
                                .wrapping_add(if SMALL {
                                    (*rslot_a.add(idx)).wrapping_mul(2)
                                } else {
                                    *rslot_a.add(idx)
                                });
                            let acc = if !pool_nb {
                                own
                            } else {
                                let mut a = pc.wrapping_mul(own);
                                if let Some((tp, rp)) = la {
                                    a = a.wrapping_add(
                                        (*tp.add(idx)).wrapping_add(if SMALL {
                                            (*rp.add(idx)).wrapping_mul(2)
                                        } else {
                                            *rp.add(idx)
                                        }),
                                    );
                                }
                                if let Some((tp, rp)) = ra {
                                    a = a.wrapping_add(
                                        (*tp.add(idx)).wrapping_add(if SMALL {
                                            (*rp.add(idx)).wrapping_mul(2)
                                        } else {
                                            *rp.add(idx)
                                        }),
                                    );
                                }
                                a
                            };
                            *augp.add(idx) = acc;
                            j += 1;
                        }
                        *augp.add(off) += ridge;
                        let ownb = (*tslot_b.add(i))
                            .wrapping_add(if SMALL {
                                (*rslot_b.add(i)).wrapping_mul(2)
                            } else {
                                *rslot_b.add(i)
                            });
                        let accb = if !pool_nb {
                            ownb
                        } else {
                            let mut a = pc.wrapping_mul(ownb);
                            if let Some((tp, rp)) = lb {
                                a = a.wrapping_add(
                                    (*tp.add(i)).wrapping_add(if SMALL {
                                        (*rp.add(i)).wrapping_mul(2)
                                    } else {
                                        *rp.add(i)
                                    }),
                                );
                            }
                            if let Some((tp, rp)) = rb {
                                a = a.wrapping_add(
                                    (*tp.add(i)).wrapping_add(if SMALL {
                                        (*rp.add(i)).wrapping_mul(2)
                                    } else {
                                        *rp.add(i)
                                    }),
                                );
                            }
                            a
                        };
                        *rhsp.add(i) = accb;
                    }
                }
                #[cfg(not(target_arch = "x86_64"))]
                for i in 0..NF {
                    let off = *TILE14_GA_OFF.get_unchecked(i);
                    let mut j = i;
                    while j < NF {
                        let idx = off + (j - i);
                        let own = (*tslot_a.add(idx))
                            .wrapping_add(if SMALL {
                                (*rslot_a.add(idx)).wrapping_mul(2)
                            } else {
                                *rslot_a.add(idx)
                            });
                        let acc = if !pool_nb {
                            own
                        } else {
                            let mut a = pc.wrapping_mul(own);
                            if let Some((tp, rp)) = la {
                                a = a.wrapping_add(
                                    (*tp.add(idx)).wrapping_add(if SMALL {
                                        (*rp.add(idx)).wrapping_mul(2)
                                    } else {
                                        *rp.add(idx)
                                    }),
                                );
                            }
                            if let Some((tp, rp)) = ra {
                                a = a.wrapping_add(
                                    (*tp.add(idx)).wrapping_add(if SMALL {
                                        (*rp.add(idx)).wrapping_mul(2)
                                    } else {
                                        *rp.add(idx)
                                    }),
                                );
                            }
                            a
                        };
                        *augp.add(idx) = acc;
                        j += 1;
                    }
                    *augp.add(off) += ridge;
                    let ownb = (*tslot_b.add(i))
                        .wrapping_add(if SMALL {
                            (*rslot_b.add(i)).wrapping_mul(2)
                        } else {
                            *rslot_b.add(i)
                        });
                    let accb = if !pool_nb {
                        ownb
                    } else {
                        let mut a = pc.wrapping_mul(ownb);
                        if let Some((tp, rp)) = lb {
                            a = a.wrapping_add(
                                (*tp.add(i)).wrapping_add(if SMALL {
                                    (*rp.add(i)).wrapping_mul(2)
                                } else {
                                    *rp.add(i)
                                }),
                            );
                        }
                        if let Some((tp, rp)) = rb {
                            a = a.wrapping_add(
                                (*tp.add(i)).wrapping_add(if SMALL {
                                    (*rp.add(i)).wrapping_mul(2)
                                } else {
                                    *rp.add(i)
                                }),
                            );
                        }
                        a
                    };
                    *rhsp.add(i) = accb;
                }
            }
        }
        let base = slot * TILE14_B_LEN;
        let sh = self.t17_shift[ci];
        let iters = self.solver_iters[ci];
        let ok = tile14_pcg_solve::<NF>(
            aug.as_ptr() as *const i32,
            rhs.as_ptr() as *const i32,
            &mut self.tile14_w[base..base + TILE14_B_LEN],
            sh,
            iters,
            self.avx2,
        );
        if !ok {
            tile14_chol_solve::<NF>(
                aug.as_ptr() as *const i32,
                rhs.as_ptr() as *const i32,
                &mut self.tile14_w[base..base + TILE14_B_LEN],
                sh,
            );
        }
    }

    fn tile14_begin_row<const SMALL: bool>(&mut self, y: usize) {
        let slots = self.tile14_w.len() / TILE14_B_LEN;
        if slots == 0 {
            return;
        }
        if y == 0 {
            self.tile14_w.fill(0);
            self.tile14_row_cnt.fill(0);
            for a in self.tile14_tot_a.iter_mut() {
                a.fill(0);
            }
            for b in self.tile14_tot_b.iter_mut() {
                b.fill(0);
            }
            self.tile14_ring_a.fill(0);
            self.tile14_ring_b.fill(0);
            self.tile14_ring_nz.fill(0);
            self.tile14_nz_rows.fill(0);
            self.tile14_track_nz = false;
            let solver_init = self.solver_init;
            for slot in 0..slots {
                let ci = slot % 3;
                let (nf, list) = Self::tile14_nf(ci);
                let base = slot * TILE14_B_LEN;
                let sh = self.t17_shift[ci];
                let init_code = if SMALL { 0 } else { solver_init[ci] };
                for k in 0..nf {
                    let id = list[k] as usize;
                    let mut dv = if id < 8 { TILE14_DEFAULT[id] } else { 0 };
                    if init_code == 1 {
                        dv = 0;
                    } else if init_code == 2 {
                        dv /= 2;
                    } else if init_code == 3 {
                        dv = -dv;
                    }
                    self.tile14_w[base + k] =
                        (dv << (sh - 8)).clamp(-TILE14_CLAMP, TILE14_CLAMP)
                            as i16;
                }
            }
            return;
        }
        let large_flush = !SMALL;
        let nonregion_large = large_flush && self._flat_pred_pad[0] == 0;
        let red26_large = nonregion_large;
        let fast_sched_all = core::ptr::eq(self.flat_sched[0], &crate::compact::SCHED_FAST)
            && core::ptr::eq(self.flat_sched[1], &crate::compact::SCHED_FAST)
            && core::ptr::eq(self.flat_sched[2], &crate::compact::SCHED_FAST);
        let inv_activity = nonregion_large && fast_sched_all && self._flat_pred_pad[4] != 0;
        let mut track_nz = self.tile14_track_nz;
        let mut feat_work = [0i8; TILE14_STRIDE * TILE14_B_LEN];
        let (ring_base_a, ring_base_b) = unsafe {
            let ring_idx = (y - 1) % self.fit_rows;
            let slots_a = slots * TILE14_GA_LEN;
            let slots_b = slots * TILE14_B_LEN;
            let ring_base_a = ring_idx * slots_a;
            let ring_base_b = ring_idx * slots_b;
            let ring_a_ptr = self.tile14_ring_a.as_mut_ptr();
            let ring_b_ptr = self.tile14_ring_b.as_mut_ptr();
            let ring_nz_ptr = self.tile14_ring_nz.as_mut_ptr();
            let nz_rows_ptr = self.tile14_nz_rows.as_mut_ptr();
            let tot_a_base = self.tile14_tot_a.as_mut_ptr() as *mut i32;
            let tot_b_base = self.tile14_tot_b.as_mut_ptr() as *mut i32;
            let scratch_base = self.tile14_feat_scratch.as_ptr() as *const i8;
            let t_base = self.tile14_t_buf.as_ptr();
            let row_cnt_ptr = self.tile14_row_cnt.as_mut_ptr();
            let ring_nz_ptr = self.tile14_ring_nz.as_mut_ptr();
            let nz_rows_ptr = self.tile14_nz_rows.as_mut_ptr();
            // Fast path for normal images: no empty slot rows, so keep the
            // original branch-minimal flush loop. Region-copy streams activate
            // the empty-row tracking below once a zero-count slot appears.
            let mut has_empty = false;
            let mut sc = 0usize;
            while sc < slots {
                if *row_cnt_ptr.add(sc) == 0 {
                    has_empty = true;
                    break;
                }
                sc += 1;
            }
            macro_rules! flush_slot {
                ($slot:expr, $ci:expr, $cnt:expr, $row_a:expr, $row_b:expr, $ts:expr, $tot_a:expr, $tot_b:expr, $vw:expr) => {{
                    let cnt_u = $cnt as usize;
                    let ng = (cnt_u + 3) >> 2;
                    let tile_base = scratch_base.add(($slot / 3) * TILE14_TILE_FEAT_BYTES);
                    let (row_stride, rows_base) = match $ci {
                        0 => (TILE14_ROW_RED_STRIDE, tile_base),
                        1 => (TILE14_ROW_GREEN_STRIDE, tile_base.add(TILE14_GREEN_FEAT_OFF)),
                        _ => (TILE14_ROW_BLUE_STRIDE, tile_base.add(TILE14_BLUE_FEAT_OFF)),
                    };
                    let mut g = 0usize;
                    while g < ng {
                        tile14_store_feat_group(
                            feat_work.as_mut_ptr().add(g * (TILE14_B_LEN * 4)),
                            rows_base.add(g * 4 * row_stride),
                            row_stride,
                        );
                        g += 1;
                    }
                    let feats = feat_work.as_ptr();
                    match $ci {
                        0 => if red26_large {
                            flat_tile14_flush::<26>(
                                $row_a, $row_b, $tot_a, $tot_b, feats, $ts, $cnt, $vw,
                            )
                        } else {
                            flat_tile14_flush::<24>(
                                $row_a, $row_b, $tot_a, $tot_b, feats, $ts, $cnt, $vw,
                            )
                        },
                        1 => if large_flush {
                            flat_tile14_flush::<26>(
                                $row_a, $row_b, $tot_a, $tot_b, feats, $ts, $cnt, $vw,
                            )
                        } else {
                            flat_tile14_flush::<24>(
                                $row_a, $row_b, $tot_a, $tot_b, feats, $ts, $cnt, $vw,
                            )
                        },
                        _ => if large_flush {
                            flat_tile14_flush::<35>(
                                $row_a, $row_b, $tot_a, $tot_b, feats, $ts, $cnt, $vw,
                            )
                        } else {
                            flat_tile14_flush::<32>(
                                $row_a, $row_b, $tot_a, $tot_b, feats, $ts, $cnt, $vw,
                            )
                        },
                    }
                }};
            }
            if !track_nz && !has_empty {
                for slot in 0..slots {
                    let cnt = *row_cnt_ptr.add(slot) as usize;
                    let ts = t_base.add(slot * TILE14_STRIDE);
                    let sa = slot * TILE14_GA_LEN;
                    let sb = slot * TILE14_B_LEN;
                    let row_a = ring_a_ptr.add(ring_base_a + sa);
                    let row_b = ring_b_ptr.add(ring_base_b + sb);
                    let tot_a = tot_a_base.add(sa);
                    let tot_b = tot_b_base.add(sb);
                    let ci = slot % 3;
                    let vw = tile14_activity_weight(ts, cnt, SMALL, ci, inv_activity);
                    flush_slot!(slot, ci, cnt, row_a, row_b, ts, tot_a, tot_b, vw);
                    *row_cnt_ptr.add(slot) = 0;
                }
            } else {
                if !track_nz {
                    std::slice::from_raw_parts_mut(ring_nz_ptr, self.fit_rows * slots).fill(1);
                    std::slice::from_raw_parts_mut(nz_rows_ptr, slots).fill(self.fit_rows as u8);
                    track_nz = true;
                }
                for slot in 0..slots {
                    let cnt = *row_cnt_ptr.add(slot) as usize;
                    let ts = t_base.add(slot * TILE14_STRIDE);
                    let sa = slot * TILE14_GA_LEN;
                    let sb = slot * TILE14_B_LEN;
                    let row_a = ring_a_ptr.add(ring_base_a + sa);
                    let row_b = ring_b_ptr.add(ring_base_b + sb);
                    let tot_a = tot_a_base.add(sa);
                    let tot_b = tot_b_base.add(sb);
                    let ci = slot % 3;
                    let nz_idx = ring_idx * slots + slot;
                    let old_nz = *ring_nz_ptr.add(nz_idx) != 0;
                    let mut do_flush = true;
                    let mut vw = 4;
                    if cnt == 0 {
                        if old_nz {
                            *ring_nz_ptr.add(nz_idx) = 0;
                            *nz_rows_ptr.add(slot) -= 1;
                        } else {
                            do_flush = false;
                        }
                    } else {
                        if !old_nz {
                            *ring_nz_ptr.add(nz_idx) = 1;
                            *nz_rows_ptr.add(slot) += 1;
                        }
                        vw = tile14_activity_weight(ts, cnt, SMALL, ci, inv_activity);
                    }
                    if do_flush {
                        flush_slot!(slot, ci, cnt, row_a, row_b, ts, tot_a, tot_b, vw);
                    }
                    *row_cnt_ptr.add(slot) = 0;
                }
            }
            (ring_base_a, ring_base_b)
        };
        self.tile14_track_nz = track_nz;
        if SMALL {
            for slot in 0..slots {
                let ci = slot % 3;
                let sm = self.solve_mask[ci];
                if sm != 0 && (y as u32 & sm) != 0 {
                    continue;
                }
                match ci {
                    0 | 1 => self.tile14_solve_pool::<24, true>(slot, ring_base_a, ring_base_b),
                    _ => self.tile14_solve_pool::<32, true>(slot, ring_base_a, ring_base_b),
                }
            }
        } else if self.large_cadence_default {
            // Large-profile default cadence: red/green on every row, blue on
            // every row for startup warm-up and every other row thereafter.
            let cols = slots / 3;
            let blue_this_row = y < 20 || (y & 1) == 0;
            let mut tx = 0usize;
            while tx < cols {
                let slot = tx * 3;
                if red26_large {
                    self.tile14_solve_pool::<26, false>(slot, ring_base_a, ring_base_b);
                } else {
                    self.tile14_solve_pool::<24, false>(slot, ring_base_a, ring_base_b);
                }
                self.tile14_solve_pool::<26, false>(slot + 1, ring_base_a, ring_base_b);
                if blue_this_row {
                    self.tile14_solve_pool::<35, false>(slot + 2, ring_base_a, ring_base_b);
                }
                tx += 1;
            }
        } else {
            let cols = slots / 3;
            let mr = self.solve_mask[0];
            let mg = self.solve_mask[1];
            let mb = self.solve_mask[2];
            let do_r = mr == 0 || (y as u32 & mr) == 0;
            let do_g = mg == 0 || (y as u32 & mg) == 0;
            let do_b = y < self.large_blue_start
                || mb == 0
                || (y as u32 & mb) == 0;
            let mut tx = 0usize;
            while tx < cols {
                let slot = tx * 3;
                if do_r {
                    if red26_large {
                        self.tile14_solve_pool::<26, false>(slot, ring_base_a, ring_base_b);
                    } else {
                        self.tile14_solve_pool::<24, false>(slot, ring_base_a, ring_base_b);
                    }
                }
                if do_g {
                    self.tile14_solve_pool::<26, false>(slot + 1, ring_base_a, ring_base_b);
                }
                if do_b {
                    self.tile14_solve_pool::<35, false>(slot + 2, ring_base_a, ring_base_b);
                }
                tx += 1;
            }
        }
    }

    #[inline]
    fn flat_rm_begin_byte_small<
        const C: usize,
        const SMALL: bool,
        const RGB3: bool,
        const INT: bool,
    >(
        &mut self,
        x: usize,
        y: usize,
        c: usize,
        pred_bytes: *const u8,
    ) {
        let c = if C < 3 { C } else { c };
        if !RGB3 && self.flat_rm_err_cur.is_empty() {
            return;
        }
        if !INT {
            while self.flat_rm_err_y != y {
                if self.flat_rm_err_y != usize::MAX {
                    std::mem::swap(&mut self.flat_rm_err_prev2, &mut self.flat_rm_err_prev);
                    std::mem::swap(&mut self.flat_rm_err_prev, &mut self.flat_rm_err_cur);
                    self.flat_rm_err_y += 1;
                } else {
                    self.flat_rm_err_y = y;
                }
                self.flat_rm_err_cur.fill(0);
            }
        }
        let lanes = if RGB3 { 3usize } else { self.layout_channels.max(1) as usize };
        let width = self.layout_width;
        const K: usize = 8;
        let step = lanes * K;
        let idx = (x * lanes + c) * K;
        const ZERO: [u8; 8] = [0; 8];
        let cur = self.flat_rm_err_cur.as_ptr();
        let prev = self.flat_rm_err_prev.as_ptr();
        let prev2 = self.flat_rm_err_prev2.as_ptr();
        let zero = ZERO.as_ptr();
        unsafe {
            let left = if INT || x > 0 { cur.add(idx - step) } else { zero };
            let left2 = if INT || x > 1 { cur.add(idx - 2 * step) } else { zero };
            let up = if INT || y > 0 { prev.add(idx) } else { zero };
            let up_left = if INT || (y > 0 && x > 0) { prev.add(idx - step) } else { zero };
            let up_right = if INT || (y > 0 && x + 1 < width) {
                prev.add(idx + step)
            } else {
                zero
            };
            let up2 = if INT || y > 1 { prev2.add(idx) } else { zero };
            let up_right2 = if INT || (y > 0 && x + 2 < width) {
                prev.add(idx + 2 * step)
            } else {
                zero
            };
            let up_right3 = if (INT || y > 0) && x + 3 < width {
                prev.add(idx + 3 * step)
            } else {
                zero
            };
            let up_left2 = if INT || (y > 0 && x > 1) {
                prev.add(idx - 2 * step)
            } else {
                zero
            };
            let prev_ch = if c > 0 { cur.add(idx - K) } else { zero };
            let bases_p = self as *mut Self as *mut usize;
            let masses_p = self.flat_rm_mass.as_mut_ptr();
            let preds_p = self.flat_rm_preds.as_mut_ptr();
            let preds8_p = self.flat_rm_preds8.as_mut_ptr();
            let mut eavgs = [0u8; 8];
            let mut bins = [0u16; 8];
            #[cfg(target_arch = "aarch64")]
            unsafe {
                use std::arch::aarch64::*;
                let l = vld1_u8(left);
                let u = vld1_u8(up);
                let ul = vld1_u8(up_left);
                let ur = vld1_u8(up_right);
                let l2 = vld1_u8(left2);
                let u2 = vld1_u8(up2);
                let ur2 = vmovl_u8(vld1_u8(up_right2));
                let lul_grad = vmovl_u8(vsub_u8(vmax_u8(l, ul), vmin_u8(l, ul)));
                let pv = vmovl_u8(vld1_u8(prev_ch));
                let eavgv = if c == 2 {
                    // Oriented error activity plus previous-channel,
                    // extended up-right, left-up-left gradient and half
                    // up-left2 terms for blue:
                    // (4(l+u+prev) + 2(ul+l2+u2+ur2) + 3ur + ur3
                    //  + |l-ul| + (up_left2 >> 1)) >> 3.
                    let part_a = vshlq_n_u16::<2>(vaddq_u16(vaddl_u8(l, u), pv));
                    let part_b = vshlq_n_u16::<1>(vaddq_u16(
                        vaddq_u16(vaddl_u8(ul, l2), vmovl_u8(u2)),
                        ur2,
                    ));
                    let urw = vmovl_u8(ur);
                    let part_c = vaddq_u16(urw, vshlq_n_u16::<1>(urw));
                    let ur3 = vmovl_u8(vld1_u8(up_right3));
                    let ul2h = vshrq_n_u16::<1>(vmovl_u8(vld1_u8(up_left2)));
                    let acc = vaddq_u16(
                        vaddq_u16(
                            vaddq_u16(
                                vaddq_u16(vaddq_u16(part_a, part_b), part_c),
                                ur3,
                            ),
                            lul_grad,
                        ),
                        ul2h,
                    );
                    let acc = if !SMALL {
                        vaddq_u16(acc, vmovl_u8(vmax_u8(ul, ur)))
                    } else {
                        acc
                    };
                    vminq_u16(vshrq_n_u16::<3>(acc), vdupq_n_u16(255))
                } else {
                    // Green/red add the local left-up and left-up-left
                    // magnitude gradients plus extended up-right error.
                    let grad = vmovl_u8(vsub_u8(vmax_u8(l, u), vmin_u8(l, u)));
                    let mut acc = vshlq_n_u16::<1>(vaddl_u8(l, u));
                    acc = vaddq_u16(acc, vaddl_u8(ul, ur));
                    acc = vaddq_u16(acc, vaddl_u8(l2, u2));
                    acc = vaddq_u16(acc, pv);
                    acc = vaddq_u16(acc, ur2);
                    acc = vaddq_u16(acc, grad);
                    acc = vaddq_u16(acc, lul_grad);
                    if !SMALL {
                        acc = vaddq_u16(acc, vmovl_u8(vmax_u8(ul, ur)));
                        if c == 0 || c == 1 {
                            acc = vaddq_u16(acc, vmovl_u8(vabd_u8(ul, ur)));
                            acc = vaddq_u16(
                                acc,
                                vmovl_u8(vadd_u8(vmin_u8(l, u), vmin_u8(ul, ur))),
                            );
                        }
                        if c == 0 {
                            acc = vaddq_u16(acc, vmovl_u8(vabd_u8(u, ur)));
                            acc = vaddq_u16(acc, vmovl_u8(ur));
                        }
                        if c == 1 {
                            let ur3 = vld1_u8(up_right3);
                            acc = vaddq_u16(acc, vmovl_u8(vabd_u8(ur, ur3)));
                        }
                    }
                    vminq_u16(vshrq_n_u16::<3>(acc), vdupq_n_u16(255))
                };
                vst1_u8(eavgs.as_mut_ptr(), vmovn_u16(eavgv));
                if c != 0 {
                    let p2 = vshlq_n_u16::<1>(pv);
                    let e8 = vaddq_u16(eavgv, vdupq_n_u16(8));
                    let one = vdupq_n_u16(1);
                    let mut b = vandq_u16(vcgtq_u16(p2, eavgv), one);
                    b = vaddq_u16(b, vandq_u16(vcgtq_u16(pv, eavgv), one));
                    b = vaddq_u16(b, vandq_u16(vcgtq_u16(pv, e8), one));
                    vst1q_u16(bins.as_mut_ptr(), b);
                }
            }
            #[cfg(not(target_arch = "aarch64"))]
            {
                #[cfg(target_arch = "x86_64")]
                if self.avx2 {
                    crate::x86simd::rm_begin_avg_small::<SMALL>(
                        left,
                        up,
                        up_left,
                        up_right,
                        left2,
                        up2,
                        up_right2,
                        up_right3,
                        up_left2,
                        prev_ch,
                        c != 0,
                        c == 2,
                        c == 0 || c == 1,
                        c == 0,
                        eavgs.as_mut_ptr(),
                        bins.as_mut_ptr(),
                    );
                } else {
                    for a in 0..8usize {
                        let lv = *left.add(a) as u32;
                        let uv = *up.add(a) as u32;
                        let ulv = *up_left.add(a) as u32;
                        let urv = *up_right.add(a) as u32;
                        let l2v = *left2.add(a) as u32;
                        let u2v = *up2.add(a) as u32;
                        let ur2v = *up_right2.add(a) as u32;
                        let ur3v = *up_right3.add(a) as u32;
                        let ul2v = *up_left2.add(a) as u32;
                        let p = *prev_ch.add(a) as usize;
                        let lul = lv.abs_diff(ulv);
                        let acc = if c == 2 {
                            4 * (lv + uv + p as u32)
                                + 2 * (ulv + l2v + u2v + ur2v)
                                + 3 * urv
                                + ur3v
                                + lul
                                + (ul2v >> 1)
                        } else {
                            2 * (lv + uv) + ulv + urv + l2v + u2v
                                + p as u32 + ur2v + lv.abs_diff(uv) + lul
                                + if !SMALL && (c == 0 || c == 1) {
                                    ulv.abs_diff(urv)
                                        + ((lv.min(uv) + ulv.min(urv)) & 255)
                                } else {
                                    0
                                }
                                + if !SMALL && c == 0 { uv.abs_diff(urv) + urv } else { 0 }
                                + if !SMALL && c == 1 { urv.abs_diff(ur3v) } else { 0 }
                        };
                        let acc = if !SMALL { acc + ulv.max(urv) } else { acc };
                        let e = (acc >> 3).min(255) as u8;
                        eavgs[a] = e;
                        let eu = e as usize;
                        bins[a] = ((p * 2 > eu) as u16
                            + (p > eu) as u16
                            + (p > eu + 8) as u16)
                            as u16;
                    }
                }
                #[cfg(not(target_arch = "x86_64"))]
                for a in 0..8usize {
                    let lv = *left.add(a) as u32;
                    let uv = *up.add(a) as u32;
                    let ulv = *up_left.add(a) as u32;
                    let urv = *up_right.add(a) as u32;
                    let l2v = *left2.add(a) as u32;
                    let u2v = *up2.add(a) as u32;
                    let ur2v = *up_right2.add(a) as u32;
                    let ur3v = *up_right3.add(a) as u32;
                    let ul2v = *up_left2.add(a) as u32;
                    let p = *prev_ch.add(a) as usize;
                    let lul = lv.abs_diff(ulv);
                    let acc = if c == 2 {
                        4 * (lv + uv + p as u32)
                            + 2 * (ulv + l2v + u2v + ur2v)
                            + 3 * urv
                            + ur3v
                            + lul
                            + (ul2v >> 1)
                    } else {
                        2 * (lv + uv) + ulv + urv + l2v + u2v
                            + p as u32 + ur2v + lv.abs_diff(uv) + lul
                            + if !SMALL && (c == 0 || c == 1) {
                                ulv.abs_diff(urv)
                                    + ((lv.min(uv) + ulv.min(urv)) & 255)
                            } else {
                                0
                            }
                            + if !SMALL && c == 0 { uv.abs_diff(urv) + urv } else { 0 }
                            + if !SMALL && c == 1 { urv.abs_diff(ur3v) } else { 0 }
                    };
                    let acc = if !SMALL { acc + ulv.max(urv) } else { acc };
                    let e = (acc >> 3).min(255) as u8;
                    eavgs[a] = e;
                    let eu = e as usize;
                    bins[a] = ((p * 2 > eu) as u16
                        + (p > eu) as u16
                        + (p > eu + 8) as u16)
                        as u16;
                }
            }
            let cq = c & 3;
            const RM_ROW_OFF: [usize; 8] = [0, 256, 512, 768, 1024, 1280, 1536, 1792];
            let cdf_ptr = self.flat_rm_cdf.as_ptr();
            let cdf_cq = cdf_ptr.wrapping_add((cq & 3) * FLAT_RM_ROW);
            let q_ptr = self.flat_rm_q_ptr;
            // Keep the channel-offset base opaque so each map folds the
            // quantised index into one umaddl plus its fixed map offset.
            #[cfg(target_arch = "aarch64")]
            let cdf_cq = unsafe {
                let mut p = cdf_cq;
                core::arch::asm!(
                    "/* {p} */",
                    p = inout(reg) p,
                    options(nomem, nostack, preserves_flags)
                );
                p
            };
            macro_rules! rm_calc {
                ($new:expr, $a:expr) => {{
                    let a = $a;
                    let eavg = *eavgs.get_unchecked(a) as usize;
                    let q = *q_ptr.add(eavg) as usize;
                    let bin = {
                        #[cfg(target_arch = "aarch64")]
                        {
                            let mut b = *bins.get_unchecked(a) as usize;
                            if a == 6 {
                                b = (self.flat_tile_pred >> 6) as usize;
                            }
                            b
                        }
                        #[cfg(not(target_arch = "aarch64"))]
                        {
                            let mut b = *bins.get_unchecked(a) as usize;
                            if a == 6 {
                                b = (self.flat_tile_pred >> 6) as usize;
                            }
                            b
                        }
                    };
                    let h = if a == 7 {
                        let bin3 = ((self.flat_tile_pred >> 4) & 7) as usize;
                        (q << 5) | (bin3 << 2)
                    } else {
                        (q << 4) | (bin << 2)
                    };
                    let map_base = cdf_cq.add(RM_ROW_OFF[$new] * FLAT_RM_ROW);
                    let row = map_base.add(h * FLAT_RM_ROW);
                    let mass = if SMALL {
                        *row.add(FLAT_RM_R0_OFF) as u32
                    } else {
                        (*row).wrapping_add(*row.add(FLAT_RM_BASE_OFF)) as u32
                    };
                    let pbyte = if a == 6 || a == 7 {
                        self.flat_tile_pred as i32
                    } else if a == 5 {
                        self.flat_med_ref as i32
                    } else {
                        *pred_bytes.add(a) as i32
                    };
                    (row as usize, mass, pbyte)
                }};
            }
            #[cfg(target_arch = "aarch64")]
            macro_rules! rm_pair_small {
                ($n0:expr, $a0:expr, $n1:expr, $a1:expr, $xoff:expr, $woff:expr) => {{
                    let (r0, m0, p0) = rm_calc!($n0, $a0);
                    let (r1, m1, p1) = rm_calc!($n1, $a1);
                    store_pair_x!(bases_p, $xoff, r0, r1);
                    store_pair_w!(masses_p, $woff, m0, m1);
                    store_pair_w!(preds_p, $woff, p0 as u32, p1 as u32);
                    if $a0 >= 4 {
                        *preds8_p.add($a0) = p0 as u8;
                        *preds8_p.add($a1) = p1 as u8;
                    }
                }};
            }
            #[cfg(target_arch = "aarch64")]
            macro_rules! rm_setup_a {
                ($new:expr, $a:expr, $store8:literal) => {{
                    let (r, m, p) = rm_calc!($new, $a);
                    *bases_p.add(32 + $new) = r;
                    *masses_p.add($new) = m;
                    *preds_p.add($new) = p;
                    if $store8 {
                        *preds8_p.add($a) = p as u8;
                    }
                }};
            }
            #[cfg(target_arch = "aarch64")]
            if SMALL {
                let packed_head = std::ptr::read_unaligned(
                    pred_bytes as *const u32,
                );
                std::ptr::write_unaligned(preds8_p as *mut u32, packed_head);
                rm_pair_small!(0, 0, 1, 1, "256", "0");
                rm_setup_a!(2, 2, false);
                rm_setup_a!(3, 3, false);
                rm_pair_small!(4, 4, 5, 6, "288", "16");
            } else {
                rm_setup_a!(0, 0, true);
                rm_setup_a!(1, 1, true);
                rm_setup_a!(2, 2, true);
                rm_setup_a!(3, 3, true);
                rm_setup_a!(4, 4, true);
                rm_setup_a!(5, 5, true);
                rm_setup_a!(6, 6, true);
                rm_setup_a!(7, 7, true);
            }
            #[cfg(not(target_arch = "aarch64"))]
            {
                #[cfg(target_arch = "x86_64")]
                let wraps_p = self.flat_rm_wrap.as_mut_ptr();
                macro_rules! rm_setup {
                    ($new:expr, $a:expr) => {{
                        let (r, m, p) = rm_calc!($new, $a);
                        *bases_p.add(32 + $new) = r;
                        *masses_p.add($new) = m;
                        *preds_p.add($new) = p;
                        if !SMALL {
                            *preds8_p.add($a) = p as u8;
                            #[cfg(target_arch = "x86_64")]
                            {
                                *wraps_p.add($new) = m;
                            }
                        }
                    }};
                }
                if SMALL {
                    rm_setup!(0, 0);
                    rm_setup!(1, 1);
                    rm_setup!(2, 2);
                    rm_setup!(3, 3);
                    rm_setup!(4, 4);
                    rm_setup!(5, 6);
                } else {
                    rm_setup!(0, 0);
                    rm_setup!(1, 1);
                    rm_setup!(2, 2);
                    rm_setup!(3, 3);
                    rm_setup!(4, 4);
                    rm_setup!(5, 5);
                    rm_setup!(6, 6);
                    rm_setup!(7, 7);
                }
            }
        }
    }

    #[inline]
    fn flat_rm_begin_byte<
        const C: usize,
        const SMALL: bool,
        const EXT: bool,
        const RGB3: bool,
        const INT: bool,
    >(
        &mut self,
        x: usize,
        y: usize,
        c: usize,
    ) {
        let c = if C < 3 { C } else { c };
        if SMALL || !EXT {
            let pred_bytes = self.pred_bytes.as_ptr();
            self.flat_rm_begin_byte_small::<C, SMALL, RGB3, INT>(
                x, y, c, pred_bytes,
            );
            return;
        }
        if !RGB3 && self.flat_rm_err_cur.is_empty() {
            return;
        }
        if !INT {
            while self.flat_rm_err_y != y {
                if self.flat_rm_err_y != usize::MAX {
                    std::mem::swap(&mut self.flat_rm_err_prev2, &mut self.flat_rm_err_prev);
                    std::mem::swap(&mut self.flat_rm_err_prev, &mut self.flat_rm_err_cur);
                    self.flat_rm_err_y += 1;
                } else {
                    self.flat_rm_err_y = y;
                }
                self.flat_rm_err_cur.fill(0);
            }
        }
        const MAPS: usize = 11;
        let lanes = if RGB3 { 3usize } else { self.layout_channels.max(1) as usize };
        let width = self.layout_width;
        let step = lanes * MAPS;
        let idx = (x * lanes + c) * MAPS;
        const ZERO: [u8; 16] = [0; 16];
        let cur = self.flat_rm_err_cur.as_ptr();
        let prev = self.flat_rm_err_prev.as_ptr();
        let prev2 = self.flat_rm_err_prev2.as_ptr();
        let zero = ZERO.as_ptr();
        unsafe {
            let left = if INT || x > 0 { cur.add(idx - step) } else { zero };
            let left2 = if INT || x > 1 { cur.add(idx - 2 * step) } else { zero };
            let up = if INT || y > 0 { prev.add(idx) } else { zero };
            let up_left = if INT || (y > 0 && x > 0) { prev.add(idx - step) } else { zero };
            let up_right = if INT || (y > 0 && x + 1 < width) {
                prev.add(idx + step)
            } else {
                zero
            };
            let up2 = if INT || y > 1 { prev2.add(idx) } else { zero };
            let up_right2 = if INT || (y > 0 && x + 2 < width) {
                prev.add(idx + 2 * step)
            } else {
                zero
            };
            let left3 = if c != 0 && (INT || x > 2) {
                cur.add(idx - 3 * step)
            } else {
                zero
            };
            let up_right3 = if c != 0 && (INT || y > 0) && x + 3 < width {
                prev.add(idx + 3 * step)
            } else {
                zero
            };
            let up_right4 = if c == 0 && (INT || y > 0) && x + 4 < width {
                prev.add(idx + 4 * step)
            } else {
                zero
            };
            let prev_ch = if c > 0 { cur.add(idx - MAPS) } else { zero };
            let bases_p = self as *mut Self as *mut usize;
            let masses_p = self.flat_rm_mass.as_mut_ptr();
            let preds_p = self.flat_rm_preds8.as_mut_ptr();
            let mut eavgs = [0u8; 16];
            let mut sbs = [0u16; 16];
            #[cfg(target_arch = "aarch64")]
            unsafe {
                use std::arch::aarch64::*;
                let vone = vdupq_n_u16(1);
                let sb_mask = vdupq_n_u16(0x400);
                macro_rules! finish_half {
                    ($acc:expr, $sum:expr, $dst:expr) => {{
                        let eavgv = vminq_u16(
                            vshrq_n_u16::<3>($acc),
                            vdupq_n_u16(255),
                        );
                        vst1_u8(eavgs.as_mut_ptr().add($dst), vmovn_u16(eavgv));
                        let shifted: uint16x8_t;
                        let sb: uint16x8_t;
                        core::arch::asm!(
                            "ushr {shifted:v}.8h, {sum:v}.8h, #5",
                            "bic {sb:v}.16b, {mask:v}.16b, {shifted:v}.16b",
                            shifted = out(vreg) shifted,
                            sb = out(vreg) sb,
                            sum = in(vreg) $sum,
                            mask = in(vreg) sb_mask,
                            options(pure, nomem, nostack, preserves_flags)
                        );
                        (eavgv, sb)
                    }};
                }
                macro_rules! add_prev {
                    ($p8:expr, $eavg:expr, $sb:expr, $v8:expr) => {{
                        let pv = vmovl_u8($p8);
                        let p2 = vshlq_n_u16::<1>(pv);
                        let e8 = vaddq_u16($eavg, $v8);
                        let mut b = vandq_u16(vcgtq_u16(p2, $eavg), vone);
                        b = vaddq_u16(b, vandq_u16(vcgtq_u16(pv, $eavg), vone));
                        b = vaddq_u16(b, vandq_u16(vcgtq_u16(pv, e8), vone));
                        vorrq_u16($sb, vshlq_n_u16::<2>(b))
                    }};
                }
                let l16 = vld1q_s8(left as *const i8);
                let u16v = vld1q_s8(up as *const i8);
                let ul16 = vld1q_s8(up_left as *const i8);
                let ur16 = vld1q_s8(up_right as *const i8);
                let l2_16 = vld1q_s8(left2 as *const i8);
                let u2_16 = vld1q_s8(up2 as *const i8);
                let l_abs = vreinterpretq_u8_s8(vabsq_s8(l16));
                let u_abs = vreinterpretq_u8_s8(vabsq_s8(u16v));
                let ul_abs = vreinterpretq_u8_s8(vabsq_s8(ul16));
                let ur_abs = vreinterpretq_u8_s8(vabsq_s8(ur16));
                let l2_abs = vreinterpretq_u8_s8(vabsq_s8(l2_16));
                let u2_abs = vreinterpretq_u8_s8(vabsq_s8(u2_16));
                let p_abs = vreinterpretq_u8_s8(vabsq_s8(vld1q_s8(
                    prev_ch as *const i8,
                )));
                let ur2_abs = vreinterpretq_u8_s8(vabsq_s8(vld1q_s8(
                    up_right2 as *const i8,
                )));
                let left3_abs = vreinterpretq_u8_s8(vabsq_s8(vld1q_s8(
                    left3 as *const i8,
                )));
                let ur3_abs = vreinterpretq_u8_s8(vabsq_s8(vld1q_s8(
                    up_right3 as *const i8,
                )));
                let feat_abs = if c == 0 {
                    vshrq_n_u8::<1>(vabdq_u8(ul_abs, ur_abs))
                } else {
                    vabdq_u8(l_abs, l2_abs)
                };
                let (ur4_lo, ur4_hi) = if c == 0 {
                    let ur4 = vreinterpretq_u8_s8(vabsq_s8(vld1q_s8(
                        up_right4 as *const i8,
                    )));
                    (vmovl_u8(vget_low_u8(ur4)), vmovl_high_u8(ur4))
                } else {
                    (vdupq_n_u16(0), vdupq_n_u16(0))
                };
                let ur0 = vmovl_u8(vget_low_u8(ur_abs));
                let acc0 = vaddq_u16(
                    vaddq_u16(
                        vshlq_n_u16::<2>(vaddl_u8(
                            vget_low_u8(l_abs),
                            vget_low_u8(u_abs),
                        )),
                        vshlq_n_u16::<1>(vaddq_u16(
                            vaddq_u16(
                                vaddl_u8(vget_low_u8(ul_abs), vget_low_u8(l2_abs)),
                                vmovl_u8(vget_low_u8(u2_abs)),
                            ),
                            vmovl_u8(vget_low_u8(ur2_abs)),
                        )),
                    ),
                    vaddq_u16(ur0, vshlq_n_u16::<1>(ur0)),
                );
                let acc0 = vaddq_u16(acc0, vmovl_u8(vget_low_u8(p_abs)));
                let acc0 = vaddq_u16(
                    acc0,
                    vmovl_u8(vget_low_u8(left3_abs)),
                );
                let acc0 = vaddq_u16(
                    acc0,
                    vmovl_u8(vget_low_u8(ur3_abs)),
                );
                let acc0 = vaddq_u16(acc0, vmovl_u8(vget_low_u8(feat_abs)));
                let acc0 = if c == 0 {
                    vaddq_u16(acc0, ur4_lo)
                } else {
                    acc0
                };
                let sum0 = vaddq_s16(
                    vshlq_n_s16::<1>(vaddl_s8(
                        vget_low_s8(l16),
                        vget_low_s8(u16v),
                    )),
                    vaddl_s8(vget_low_s8(ul16), vget_low_s8(ur16)),
                );
                let (eavg0, sb0) = finish_half!(acc0, sum0, 0);
                let ur1 = vmovl_high_u8(ur_abs);
                let acc1 = vaddq_u16(
                    vaddq_u16(
                        vshlq_n_u16::<2>(vaddl_high_u8(l_abs, u_abs)),
                        vshlq_n_u16::<1>(vaddq_u16(
                            vaddq_u16(
                                vaddl_high_u8(ul_abs, l2_abs),
                                vmovl_high_u8(u2_abs),
                            ),
                            vmovl_high_u8(ur2_abs),
                        )),
                    ),
                    vaddq_u16(ur1, vshlq_n_u16::<1>(ur1)),
                );
                let acc1 = vaddq_u16(acc1, vmovl_high_u8(p_abs));
                let acc1 = vaddq_u16(
                    acc1,
                    vmovl_high_u8(left3_abs),
                );
                let acc1 = vaddq_u16(
                    acc1,
                    vmovl_high_u8(ur3_abs),
                );
                let acc1 = vaddq_u16(acc1, vmovl_high_u8(feat_abs));
                let acc1 = if c == 0 {
                    vaddq_u16(acc1, ur4_hi)
                } else {
                    acc1
                };
                let sum1 = vaddq_s16(
                    vshlq_n_s16::<1>(vaddl_high_s8(l16, u16v)),
                    vaddl_high_s8(ul16, ur16),
                );
                let (eavg1, sb1) = finish_half!(acc1, sum1, 8);
                let (sb0, sb1) = if c != 0 {
                    let v8 = vdupq_n_u16(8);
                    (
                        add_prev!(vget_low_u8(p_abs), eavg0, sb0, v8),
                        add_prev!(vget_high_u8(p_abs), eavg1, sb1, v8),
                    )
                } else {
                    (sb0, sb1)
                };
                vst1q_u16(sbs.as_mut_ptr(), sb0);
                vst1q_u16(sbs.as_mut_ptr().add(8), sb1);
            }
            #[cfg(not(target_arch = "aarch64"))]
            {
                #[cfg(target_arch = "x86_64")]
                if self.avx2 {
                    crate::x86simd::rm_begin_avg_large(
                        left,
                        up,
                        up_left,
                        up_right,
                        left2,
                        up2,
                        up_right2,
                        left3,
                        up_right3,
                        up_right4,
                        c == 0,
                        prev_ch,
                        self.flat_res_pbyte,
                        eavgs.as_mut_ptr(),
                        sbs.as_mut_ptr(),
                    );
                } else {
                    for a in 0..11usize {
                        let lv = *left.add(a) as i8 as i32;
                        let uv = *up.add(a) as i8 as i32;
                        let ulv = *up_left.add(a) as i8 as i32;
                        let urv = *up_right.add(a) as i8 as i32;
                        let l2v = *left2.add(a) as i8 as i32;
                        let u2v = *up2.add(a) as i8 as i32;
                        let ur2v = *up_right2.add(a) as i8 as i32;
                        let left3v = *left3.add(a) as i8 as i32;
                        let ur3v = *up_right3.add(a) as i8 as i32;
                        let ur4v = if c == 0 {
                            (*up_right4.add(a) as i8).unsigned_abs() as u32
                        } else {
                            0
                        };
                        let gradv = if c == 0 {
                            ulv.unsigned_abs()
                                .abs_diff(urv.unsigned_abs())
                                >> 1
                        } else {
                            lv.unsigned_abs().abs_diff(l2v.unsigned_abs())
                        };
                        let p = (*prev_ch.add(a) as i8).unsigned_abs() as u32;
                        eavgs[a] = ((4 * (lv.unsigned_abs() + uv.unsigned_abs())
                            + 2 * (ulv.unsigned_abs()
                                + l2v.unsigned_abs()
                                + u2v.unsigned_abs()
                                + ur2v.unsigned_abs())
                            + 3 * urv.unsigned_abs()
                            + p
                            + left3v.unsigned_abs()
                            + ur3v.unsigned_abs()
                            + ur4v
                            + gradv)
                            >> 3)
                            .min(255) as u8;
                        let p = p as usize;
                        let e = eavgs[a] as usize;
                        let mut bin = (p * 2 > e) as usize
                            + (p > e) as usize
                            + (p > e + 8) as usize;
                        let sgn = ((2 * (lv + uv) + ulv + urv) >= 0) as usize;
                        let sb = ((sgn << 10)
                            | ((bin & 3) << 2)
                            | (((self.flat_res_pbyte as usize) >> 3) & 16))
                            as u16;
                        sbs[a] = sb;
                        let _ = &mut bin;
                    }
                }
                #[cfg(not(target_arch = "x86_64"))]
                for a in 0..11usize {
                    let lv = *left.add(a) as i8 as i32;
                    let uv = *up.add(a) as i8 as i32;
                    let ulv = *up_left.add(a) as i8 as i32;
                    let urv = *up_right.add(a) as i8 as i32;
                    let l2v = *left2.add(a) as i8 as i32;
                    let u2v = *up2.add(a) as i8 as i32;
                    let ur2v = *up_right2.add(a) as i8 as i32;
                    let left3v = *left3.add(a) as i8 as i32;
                    let ur3v = *up_right3.add(a) as i8 as i32;
                    let ur4v = if c == 0 {
                        (*up_right4.add(a) as i8).unsigned_abs() as u32
                    } else {
                        0
                    };
                    let gradv = if c == 0 {
                        ulv.unsigned_abs().abs_diff(urv.unsigned_abs()) >> 1
                    } else {
                        lv.unsigned_abs().abs_diff(l2v.unsigned_abs())
                    };
                    let p = (*prev_ch.add(a) as i8).unsigned_abs() as u32;
                    eavgs[a] = ((4 * (lv.unsigned_abs() + uv.unsigned_abs())
                        + 2 * (ulv.unsigned_abs()
                            + l2v.unsigned_abs()
                            + u2v.unsigned_abs()
                            + ur2v.unsigned_abs())
                        + 3 * urv.unsigned_abs()
                        + p
                        + left3v.unsigned_abs()
                        + ur3v.unsigned_abs()
                        + ur4v
                        + gradv)
                        >> 3)
                        .min(255) as u8;
                    let p = p as usize;
                    let e = eavgs[a] as usize;
                    let bin = (p * 2 > e) as usize
                        + (p > e) as usize
                        + (p > e + 8) as usize;
                    let sgn = ((2 * (lv + uv) + ulv + urv) >= 0) as usize;
                    sbs[a] = ((sgn << 10)
                        | ((bin & 3) << 2)
                        | (((self.flat_res_pbyte as usize) >> 3) & 16))
                        as u16;
                }
            }
            #[cfg(target_arch = "aarch64")]
            let (qbase, q7base) = unsafe {
                let extra_off = ((self.flat_res_pbyte as usize) & 0x80) << 1;
                let p = self.flat_rm_q_pair_ptr;
                (p.add(extra_off), p.add(512) as *const u16)
            };
            let left_bin_ptr = self.left_red_bin_ptr;
            let cq = c & 3;
            let cdf_ptr = self.flat_rm_cdf.as_ptr();
            let cdf_cq = cdf_ptr.wrapping_add((cq & 3) * FLAT_RM_ROW);
            // Keep the channel-offset base opaque so each map folds the
            // quantised index into one umaddl plus its fixed map offset.
            #[cfg(target_arch = "aarch64")]
            let cdf_cq = unsafe {
                let mut p = cdf_cq;
                core::arch::asm!(
                    "/* {p} */",
                    p = inout(reg) p,
                    options(nomem, nostack, preserves_flags)
                );
                p
            };
            macro_rules! rm_calc {
                ($a:expr, $rowoff:expr) => {{
                    let a = $a;
                    let eavg = *eavgs.get_unchecked(a) as usize;
                    #[cfg(target_arch = "aarch64")]
                    let h = if a == 7 {
                        let tile_b = self.flat_tile_pred as usize;
                        let bin3 = *left_bin_ptr.add(tile_b) as usize;
                        (*q7base.add(eavg) as usize) | (bin3 << 2)
                    } else {
                        let q = *qbase.add(eavg) as usize;
                        let sb = *sbs.get_unchecked(a) as usize;
                        (q << 4) | sb
                    };
                    #[cfg(not(target_arch = "aarch64"))]
                    let h = {
                        let q = *FLAT_RM_Q.get_unchecked(eavg) as usize;
                        if a == 7 {
                            let tile_b = self.flat_tile_pred as usize;
                            let bin3 = *left_bin_ptr.add(tile_b) as usize;
                            (q << 6) | (bin3 << 2)
                        } else {
                            let mut sb = *sbs.get_unchecked(a) as usize;
                            if a == 6 {
                                sb = (sb & !0x0c)
                                    | (((self.flat_tile_pred >> 6) as usize) << 2);
                            }
                            (q << 5) | sb
                        }
                    };
                    let map_base = cdf_cq.add($rowoff * FLAT_RM_ROW);
                    let row = map_base.add(h * FLAT_RM_ROW);
                    let mass = (*row).wrapping_add(*row.add(FLAT_RM_BASE_OFF));
                    let pbyte = if a == 1 {
                        // Slot 1's pred1 map was weak; reuse the bank for the
                        // right-neighbour tile predictor (map 8 was dropped by
                        // the earlier RM-vector collapse).
                        self.flat_right2_pred as i32
                    } else if a >= 8 {
                        match a {
                            8 => self.flat_right2_pred as i32,
                            9 => self.flat_left_pred as i32,
                            _ => self.flat_raw_up as i32,
                        }
                    } else if a == 6 || a == 7 {
                        self.flat_tile_pred as i32
                    } else if a == 5 {
                        // The med_ref map was the weakest large-profile RM
                        // lane; reuse its bank for the up-neighbour predictor.
                        self.flat_up_pred as i32
                    } else {
                        *self.pred_bytes.get_unchecked(a) as i32
                    };
                    (row as usize, mass, pbyte as u8)
                }};
            }
            // Masses fit in 16 bits and every writer keeps the upper half
            // of each u32 entry zero, so store only the low half with STRH
            // instead of masking each sum to 16 bits and storing full words.
            #[cfg(target_arch = "aarch64")]
            macro_rules! rm_pair {
                ($n0:expr, $a0:expr, $o0:expr, $n1:expr, $a1:expr, $o1:expr, $xoff:expr, $wi0:expr, $hoff:expr) => {{
                    let (r0, m0, p0) = rm_calc!($a0, $o0);
                    let (r1, m1, p1) = rm_calc!($a1, $o1);
                    store_pair_x!(bases_p, $xoff, r0, r1);
                    let mp = masses_p as *mut u16;
                    *mp.add($wi0 * 2) = m0;
                    *mp.add(($wi0 + 1) * 2) = m1;
                    store_pair_h!(preds_p, $hoff, p0, p1);
                }};
            }
            #[cfg(target_arch = "aarch64")]
            macro_rules! rm_pair_tail {
                ($n0:expr, $a0:expr, $o0:expr, $n1:expr, $a1:expr, $o1:expr, $xoff:expr, $wi0:expr) => {{
                    let (r0, m0, _p0) = rm_calc!($a0, $o0);
                    let (r1, m1, _p1) = rm_calc!($a1, $o1);
                    store_pair_x!(bases_p, $xoff, r0, r1);
                    let mp = masses_p as *mut u16;
                    *mp.add($wi0 * 2) = m0;
                    *mp.add(($wi0 + 1) * 2) = m1;
                    if !INT {
                        *preds_p.add($n0) = _p0;
                        *preds_p.add($n1) = _p1;
                    }
                }};
            }
            #[cfg(target_arch = "aarch64")]
            {
                rm_pair!(0, 0, 0, 1, 1, 2048, "256", 0, "0");
                rm_pair!(2, 2, 4096, 3, 3, 6144, "272", 2, "2");
                rm_pair!(4, 4, 8192, 5, 5, 10240, "288", 4, "4");
                // Keep map 9 (adjacent left) in lane 6 and map 7 (tile) in
                // lane 7: both rows fit in the single upper_lo vector.
                rm_pair_tail!(9, 9, 17408, 7, 7, 14336, "312", 6);
                // flat_tile_pred, flat_right2_pred, flat_left_pred and
                // flat_raw_up are contiguous u8 fields; copy all four map
                // predictions for maps 7..=10 in one unaligned word move.
                if INT {
                    let packed = std::ptr::read_unaligned(
                        (&self.flat_tile_pred as *const u8) as *const u32,
                    );
                    std::ptr::write_unaligned(
                        preds_p.add(7) as *mut u32,
                        packed,
                    );
                }
                *preds_p.add(6) = self.flat_left_pred;
            }
            #[cfg(not(target_arch = "aarch64"))]
            {
                macro_rules! rm_setup {
                    ($new:expr, $a:expr, $rowoff:expr) => {{
                        let (r, m, p) = rm_calc!($a, $rowoff);
                        *bases_p.add(32 + $new) = r;
                        *masses_p.add($new) = m as u32;
                        *preds_p.add($new) = p;
                    }};
                }
                rm_setup!(0, 0, 0);
                rm_setup!(1, 1, 2048);
                rm_setup!(2, 2, 4096);
                rm_setup!(3, 3, 6144);
                rm_setup!(4, 4, 8192);
                rm_setup!(5, 5, 10240);
                let (r9, m9, p9) = rm_calc!(9, 17408);
                *bases_p.add(39) = r9;
                *masses_p.add(6) = m9 as u32;
                *preds_p.add(6) = p9;
                let (r7, m7, p7) = rm_calc!(7, 14336);
                *bases_p.add(40) = r7;
                *masses_p.add(7) = m7 as u32;
                *preds_p.add(7) = p7;
                if INT {
                    *preds_p.add(8) = self.flat_right2_pred;
                    *preds_p.add(10) = self.flat_raw_up;
                }
                *preds_p.add(9) = self.flat_left_pred;
            }
        }
    }

    /// Dedicated start-of-byte path for the flat-top5 profile.
    #[inline]
    fn start_byte_flat_top5<const SMALL: bool, const EXT: bool>(
        &mut self,
        img: &ImageData,
        x: usize,
        y: usize,
        c: usize,
        aux: u32,
    ) {
        macro_rules! call_c {
            ($k:expr, $cv:expr) => {{
                if img.bits <= 8 && x >= 5 && y >= 4 && x + 2 < img.width as usize {
                    if SMALL || x + 9 < img.width as usize {
                        self.start_byte_flat_top5_impl::<$k, SMALL, EXT, true, true, false, false, false, false, false, false>(
                            img, x, y, $cv, aux,
                        )
                    } else {
                        self.start_byte_flat_top5_impl::<$k, SMALL, EXT, true, false, false, false, false, false, false, false>(
                            img, x, y, $cv, aux,
                        )
                    }
                } else {
                    self.start_byte_flat_top5_impl::<$k, SMALL, EXT, false, false, false, false, false, false, false, false>(
                        img, x, y, $cv, aux,
                    )
                }
            }};
        }
        match c {
            0 => call_c!(0, 0),
            1 => call_c!(1, 1),
            2 => call_c!(2, 2),
            _ => call_c!(255, c),
        }
    }

    /// Channel-specialized dispatch for the fused/fast flat-top5 encode loop.
    #[inline(always)]
    pub fn start_byte_flat_full_c<const C: usize, const SMALL: bool, const EXT: bool>(
        &mut self,
        img: &ImageData,
        x: usize,
        y: usize,
    ) {
        if img.bits <= 8 && x >= 5 && y >= 4 && x + 2 < img.width as usize {
            if SMALL || x + 9 < img.width as usize {
                self.start_byte_flat_top5_impl::<C, SMALL, EXT, true, true, true, true, false, false, false, false>(
                    img, x, y, C, 0,
                )
            } else {
                self.start_byte_flat_top5_impl::<C, SMALL, EXT, true, false, true, true, false, false, false, false>(
                    img, x, y, C, 0,
                )
            }
        } else {
            self.start_byte_flat_top5_impl::<C, SMALL, EXT, false, false, true, true, false, false, false, false>(
                img, x, y, C, 0,
            )
        }
    }

    #[inline(always)]
    pub fn start_byte_flat_full_c_flags<
        const C: usize,
        const SMALL: bool,
        const EXT: bool,
        const GFIRST: bool,
        const LGFX: bool,
        const S2: bool,
    >(
        &mut self,
        img: &ImageData,
        x: usize,
        y: usize,
        interior: bool,
        feat: bool,
    ) {
        let use_gfirst = GFIRST && (C == 0 || !SMALL);
        if interior {
            if feat {
                if use_gfirst {
                    self.start_byte_flat_top5_impl::<C, SMALL, EXT, true, true, true, true, true, LGFX, S2, false>(
                        img, x, y, C, 0,
                    )
                } else {
                    self.start_byte_flat_top5_impl::<C, SMALL, EXT, true, true, true, true, false, false, S2, false>(
                        img, x, y, C, 0,
                    )
                }
            } else if use_gfirst {
                self.start_byte_flat_top5_impl::<C, SMALL, EXT, true, false, true, true, true, LGFX, S2, false>(
                    img, x, y, C, 0,
                )
            } else {
                self.start_byte_flat_top5_impl::<C, SMALL, EXT, true, false, true, true, false, false, S2, false>(
                    img, x, y, C, 0,
                )
            }
        } else if use_gfirst {
            self.start_byte_flat_top5_impl::<C, SMALL, EXT, false, false, true, true, true, LGFX, S2, false>(
                img, x, y, C, 0,
            )
        } else {
            self.start_byte_flat_top5_impl::<C, SMALL, EXT, false, false, true, true, false, false, S2, false>(
                img, x, y, C, 0,
            )
        }
    }


    #[inline(always)]
    pub fn start_byte_flat_full_c_dispatch(
        &mut self,
        img: &ImageData,
        x: usize,
        y: usize,
        c: usize,
        aux: u32,
    ) {
        if self.small28 {
            self.start_byte_flat_top5::<true, false>(img, x, y, c, aux);
        } else if self.use_ext {
            self.start_byte_flat_top5::<false, true>(img, x, y, c, aux);
        } else {
            self.start_byte_flat_top5::<false, false>(img, x, y, c, aux);
        }
    }

    #[inline(never)]
    fn start_byte_flat_top5_impl<
        const C: usize,
        const SMALL: bool,
        const EXT: bool,
        const INT: bool,
        const FEAT: bool,
        const RGB3: bool,
        const AUX0: bool,
        const GFIRST: bool,
        const LGFX: bool,
        const S2: bool,
        const PARTIAL: bool,
    >(
        &mut self,
        img: &ImageData,
        x: usize,
        y: usize,
        c: usize,
        aux: u32,
    ) {
        let c = if C < 3 { C } else { c };
        // Use the cached left-red table pointer in the hot large interior
        // path; keep the static table elsewhere so cold variants keep their
        // smaller layout.
        macro_rules! left_red_byte {
            ($i:expr) => {
                if !SMALL && INT && FEAT && RGB3 && AUX0 {
                    unsafe { *self.left_red_bin_ptr.add($i) }
                } else {
                    LEFT_RED_BIN[$i]
                }
            };
        }
        if !SMALL {
            self.flat_bin_table = unsafe {
                &*(if c & 1 == 0 {
                    self.mix_table_ptrs[MIX_TBL_RES_CHROMA]
                } else {
                    self.mix_table_ptrs[MIX_TBL_RES_GREEN]
                } as *const [u8; 512])
            };
        }
        if !RGB3 {
            self.cur_x = x as u32;
            self.cur_c = c as u8;
            self.flat_rm_bypass = false;
        }
        if !INT && x == 0 && c == 0 {
            self.tile14_begin_row::<SMALL>(y);
        }
        let channels = if RGB3 { 3usize } else { img.channels as usize };
        let mut f = Frame::new(img);
        if RGB3 {
            f.ch = 3;
        }
        let (xi, yi) = (x as isize, y as isize);
        let interior = INT;
        let feat_interior = FEAT;
        let stride = img.width as usize * channels;
        let chn = channels as isize;
        let base_row = unsafe {
            img.samples.as_ptr().add((y * img.width as usize + x) * channels)
        };
        let getw = |dx: isize, dy: isize, cc: usize| -> u32 {
            if feat_interior {
                let off = dy * stride as isize + dx * chn + cc as isize;
                unsafe { (*base_row.offset(off) & 0xff) as u32 }
            } else if SMALL {
                f.get_window(xi + dx, yi + dy, cc, false)
            } else {
                f.get(xi + dx, yi + dy, cc)
            }
        };
        let nb = if interior {
            f.neighbours_interior(x, y, c)
        } else {
            f.neighbours_generic(xi, yi, c)
        };
        let Neighbours {
            l,
            ll,
            lll,
            llll,
            u,
            uu,
            uuu,
            ul,
            ur,
            lul,
            uul,
            nne,
            uur,
        } = nb;
        if c == 0 {
            self.fill_source_cache::<INT, RGB3>(&f, x, y, interior, l);
        }
        let (pc_cur, pc_left) = if c > 0 {
            let cur = getw(0, 0, c - 1);
            let left = if INT {
                if c == 1 {
                    self._flat_pred_pad[1] as u32
                } else {
                    self._flat_pred_pad[2] as u32
                }
            } else {
                getw(-1, 0, c - 1)
            };
            (cur, left)
        } else {
            (l, ul)
        };
        let green_dd = if c == 1 {
            flat_s(pc_cur as i32 - pc_left as i32)
        } else {
            0
        };
        let (pc2_cur, pc2_left) = if c > 1 {
            let cur = getw(0, 0, c - 2);
            let left = if INT {
                self._flat_pred_pad[1] as u32
            } else {
                getw(-1, 0, c - 2)
            };
            (cur, left)
        } else {
            (l, ul)
        };
        let sat_r = c == 1
            && (INT || x > 0)
            && {
                let rr = self.src_cache.l & 255;
                rr == 0 || rr == 255
            };
        let chroma = c == 0 || c == 2;
        let all_eq = l == u && l == ul && l == ur;
        let med = if SMALL {
            0
        } else if all_eq {
            l
        } else if chroma {
            let lw = l as i32;
            let uw = lw + flat_s(u as i32 - lw);
            let ulw = lw + flat_s(ul as i32 - lw);
            flat_b(flat_m(lw, uw, ulw)) as u32
        } else {
            med_predict(l, u, ul)
        };
        let dabs = |a: u32, b: u32| -> i32 {
            let d = if chroma {
                flat_s(a as i32 - b as i32)
            } else {
                a as i32 - b as i32
            };
            d.abs()
        };
        let (dh, dv) = if all_eq {
            (dabs(l, ll), dabs(l, uu) + dabs(l, nne))
        } else {
            (
                dabs(l, ll) + dabs(u, ul) + dabs(ur, u),
                dabs(l, ul) + dabs(u, uu) + dabs(ur, nne),
            )
        };
        let gap = if all_eq {
            l
        } else if dv - dh > 32 {
            l
        } else if dv - dh < -32 {
            u
        } else if chroma {
            let lw = l as i32;
            let uw = lw + flat_s(u as i32 - lw);
            let urw = lw + flat_s(ur as i32 - lw);
            let ulw = lw + flat_s(ul as i32 - lw);
            flat_b((lw + uw) / 2 + (urw - ulw) / 4) as u32
        } else {
            ((l as i32 + u as i32) / 2 + (ur as i32 - ul as i32) / 4).clamp(0, 255) as u32
        };
        let activity = if all_eq {
            0
        } else if chroma {
            flat_s(l as i32 - u as i32).unsigned_abs()
                + flat_s(u as i32 - ul as i32).unsigned_abs()
        } else {
            (l as i32 - u as i32).unsigned_abs() + (u as i32 - ul as i32).unsigned_abs()
        };
        let act: usize = (activity > 3) as usize
            + (activity > 11) as usize
            + (activity > 31) as usize;
        let dgrad = dv - dh;
        let orient: u8 = (dgrad <= 32) as u8
            + (dgrad <= 0) as u8
            + (dgrad <= -32) as u8;
        let e0 = (l == ll) as u8;
        let e1 = (ll == lll) as u8;
        let e2 = (lll == llll) as u8;
        let plateau: u8 = e0 + (e0 & e1) + (e0 & e1 & e2);
        if !SMALL {
            self.flat_med_ref = med as u8;
            let act_plus = act + (act < 3) as usize;
            let transfer_act: usize = act_plus * ((activity != 0) as usize);
            self.flat_res_base = (c * 32 + transfer_act as usize) << 5;
        }

        let v7_blue_interior = c == 2 && (INT || x > 0) && (INT || y > 0);
        let (b7_er, b7_eg, b7_med) = if v7_blue_interior {
            let med_raw = self.src_cache.med;
            (
                flat_b(pc2_cur as i32 + pc_cur as i32) - (med_raw & 0xff) as i32,
                pc_cur as i32 - ((med_raw >> 8) & 0xff) as i32,
                ((med_raw >> 16) & 0xff) as i32,
            )
        } else {
            (0, 0, 0)
        };
        let v13_blue_flat3 = v7_blue_interior
            && (((self.src_cache.l ^ self.src_cache.u)
                | (self.src_cache.l ^ self.src_cache.ul))
                & 0x00ff_0000)
                == 0;
        let v13_blue_flat4 = v13_blue_flat3
            && (INT || x + 1 < img.width as usize)
            && (self.src_cache.l ^ self.src_cache.ur) & 0x00ff_0000 == 0;

        let mut h4 = 0u32;
        let mut h5 = 0u32;
        let mut h7 = 0u32;
        let mut h8 = 0u32;
        let mut h13 = 0u32;
        // Four active context models: slot 12 (cross-channel), slot 1
        // (left), slot 8 (2x2 quantised), slot 13 (two previous channels).
        let ch = c as u32 + 1;
        let salt = if (AUX0 || aux == 0) && c < 3 {
            FLAT_BYTE_SALTS[c]
        } else {
            mix2(
                ch.wrapping_mul(0x9E37_79B1) ^ aux.wrapping_mul(0x85EB_CA77),
                0x5EED_1234,
            )
        };
        macro_rules! mix_salt_byte_small {
            ($x:expr, $label:expr, $t1:expr, $t2:expr) => {{
                if (AUX0 || aux == 0) && c == 1 {
                    mix_lut(&$t1, $x)
                } else if (AUX0 || aux == 0) && c == 2 {
                    mix_lut(&$t2, $x)
                } else {
                    mix2(salt ^ $label, $x)
                }
            }};
        }
        macro_rules! mix_salt_byte_small_ptr {
            ($x:expr, $label:expr, $t1:expr, $t2:expr) => {{
                if (AUX0 || aux == 0) && c == 1 {
                    mix_lut_ptr($t1, $x)
                } else if (AUX0 || aux == 0) && c == 2 {
                    mix_lut_ptr($t2, $x)
                } else {
                    mix2(salt ^ $label, $x)
                }
            }};
        }
        macro_rules! mix_salt_byte_small_mixed {
            ($x:expr, $label:expr, $t1:expr, $t2:expr) => {{
                if (AUX0 || aux == 0) && c == 1 {
                    mix_lut_ptr($t1, $x)
                } else if (AUX0 || aux == 0) && c == 2 {
                    mix_lut_ptr($t2, $x)
                } else {
                    mix2(salt ^ $label, $x)
                }
            }};
        }
        macro_rules! mix_salt_first {
            ($idx:expr, $label:expr, $x:expr $(,)?) => {{
                let x = $x;
                if AUX0 && C < 3 {
                    let a_mul = self.flat_salt_premul[
                        (C % 3) * FLAT_SALT_LABEL_COUNT + $idx
                    ];
                    mix2_premul_first(a_mul, x)
                } else {
                    mix2(salt ^ $label, x)
                }
            }};
        }
        if !SMALL {
            if c > 0 {
                // Large chroma slot-8 context: exact current up byte paired
                // with a rounded half-precision vertical previous-channel delta.
                let pch8 = c - 1;
                let pc_up8 = if INT {
                    let uu0 = self.src_cache.u;
                    if c == 1 { src_ch0(uu0) } else { src_ch1(uu0) }
                } else {
                    getw(0, -1, pch8) & 0xff
                };
                let pdv8 = (flat_s(pc_cur as i32 - pc_up8 as i32) as u32) & 255;
                let key8 = (u << 8) | ((pdv8 + 1) >> 1);
                h8 = mix_salt_first!(1, 0xDDDD_EEEE, key8);
            } else {
                // Quantised source-domain colour neighbourhood of the
                // up-right sample, giving red a cross-channel neighbour
                // context alongside the exact four-neighbour h13 context.
                let raw_ur = self.src_cache.ur;
                let ur1 = (raw_ur >> 8) & 255;
                let ur2 = ((raw_ur >> 16) & 255).wrapping_sub(ur1) & 255;
                let key = (((ur1 + 2) >> 2) << 16)
                    | (((ur2 + 2) >> 2) << 8)
                    | ur;
                h8 = mix_salt_first!(1, 0xDDDD_EEEE, key);
            }
        }
        // V21 unified directional cross-channel delta contexts (slots 4/5/7).
        let raw_l = self.src_cache.l;
        let raw_u = self.src_cache.u;
        let gl = (raw_l >> 8) & 255;
        let bl = (raw_l >> 16) & 255;
        let bgl = bl.wrapping_sub(gl) & 255;
        let gu = (raw_u >> 8) & 255;
        let bu = (raw_u >> 16) & 255;
        let bgu = bu.wrapping_sub(gu) & 255;
        let has_prev = c > 0;
        let (pdh, pdv, pdur) = if has_prev {
            let pch = c - 1;
            let pc_up = if INT {
                let u = self.src_cache.u;
                if c == 1 { src_ch0(u) } else { src_ch1(u) }
            } else {
                getw(0, -1, pch) & 0xff
            };
            let pc_ur = if INT {
                let ur = self.src_cache.ur;
                if c == 1 { src_ch0(ur) } else { src_ch1(ur) }
            } else {
                getw(1, -1, pch) & 0xff
            };
            (
                flat_s(pc_cur as i32 - pc_left as i32) as u32,
                flat_s(pc_cur as i32 - pc_up as i32) as u32,
                flat_s(pc_cur as i32 - pc_ur as i32) as u32,
            )
        } else {
            (0, 0, 0)
        };
        let cur_dh = flat_s(l as i32 - ll as i32) as u32;
        let cur_dv = flat_s(u as i32 - uu as i32) as u32;
        if !SMALL {
            if c >= 2 {
                let h4_l = if (AUX0 || aux == 0) && c == 2 {
                    mix_lut_ptr(self.mix_table_ptrs[MIX_TBL_H4_L_C2], l)
                } else {
                    mix_salt_first!(2, 0x1111_0003, l)
                };
                let pdh_idx = if !RGB3 {
                    pdh & 0xff
                } else {
                    let q = (pdh & 0xff) as u8 as i8 as i32;
                    let r = if q >= 0 {
                        ((q + 1) >> 1) << 1
                    } else {
                        -((((-q) + 1) >> 1) << 1)
                    };
                    (r.clamp(-128, 126) as u32) & 0xff
                };
                let pdh_mix = unsafe {
                    *self.mix_table_ptrs[MIX_TBL_PDH_1234].add(pdh_idx as usize)
                };
                h4 = mix2(h4_l, pdh_mix);
            }
            if c > 0 {
                let h7_ur = if (AUX0 || aux == 0) && c == 1 {
                    mix_lut_ptr(self.mix_table_ptrs[MIX_TBL_H7_UR_C1], ur)
                } else if (AUX0 || aux == 0) && c == 2 {
                    mix_lut_ptr(self.mix_table_ptrs[MIX_TBL_H7_UR_C2], ur)
                } else {
                    mix_salt_first!(3, 0x1111_0006, ur)
                };
                let pdur_idx = if c == 2 {
                    let q = (pdur & 0xff) as u8 as i8 as i32;
                    let q = if RGB3 {
                        q >> 1
                    } else if q < 0 {
                        -(((-q) + 1) >> 1)
                    } else {
                        (q + 1) >> 1
                    };
                    (q as u32) & 0xff
                } else {
                    pdur & 0xff
                };
                let pdur_mix = unsafe {
                    *self.mix_table_ptrs[MIX_TBL_PDUR_4567].add(pdur_idx as usize)
                };
                h7 = mix2(h7_ur, pdur_mix);
            }
            let h5k: u32 = if c == 2 {
                (((gl + 2) >> 2) << 6) | ((bgl + 2) >> 2)
            } else {
                (((gl + 1) >> 1) << 7) | ((bgl + 1) >> 1)
            };
            h5 = mix_salt_first!(4, 0x1000_005F, h5k);
            if c == 0 {
                // Quantised source-domain colour neighbourhoods of the up
                // and left samples use h4 and h7 respectively; h8 carries
                // the up-right neighbourhood above.
                h4 = mix_salt_first!(
                    5,
                    0x2222_0003,
                    ((gu >> 2) << 16) | (((bgu + 2) >> 2) << 8) | u,
                );
                let key7 = (((gl + 2) >> 2) << 16)
                    | (((bgl + 2) >> 2) << 8)
                    | l
                    | (((ll >> 2) & 63) << 22);
                h7 = mix_salt_first!(6, 0x2222_0006, key7);
            } else if c == 1 {
                h4 = mix_salt_first!(0, 0, (pc_left << 16) | (pc_cur << 8) | l);
            }
        }
        let has_prev2 = c > 1;
        // Small RGB ext1 keeps the vertical previous-channel delta; the
        // other two ext hashes use the large-profile colour contexts below.
        let p2dv = if SMALL && has_prev2 {
            let pch2 = c - 2;
            let p2c = pc2_cur & 0xff;
            let p2u = getw(0, -1, pch2) & 0xff;
            flat_s(p2c as i32 - p2u as i32) as u32
        } else {
            0
        };
        if SMALL {
            // Small RGB uses the large-profile left/up colour and directional
            // contexts in the ext0/ext2 banks and keeps the vertical delta in
            // ext1.
            let h_i: u32 = if c >= 2 {
                let h_l = mix_lut_ptr(self.mix_table_ptrs[MIX_TBL_H4_L_C2], l);
                let small_delta =
                    flat_s((pc_cur as i32) - (pc_left as i32)).unsigned_abs() <= 4;
                let pmask = if small_delta { pdh & 0xff } else { pdh & 0xfe };
                let pdh_m = unsafe {
                    *self.mix_table_ptrs[MIX_TBL_PDH_1234].add(pmask as usize)
                };
                mix2(h_l, pdh_m)
            } else if c == 1 {
                let kc = (pc_left << 16) | (pc_cur << 8) | l;
                let k = if (ll as i32 - l as i32).abs() >= 7 {
                    kc | ((((ll + 4) >> 3) & 31) << 24)
                } else {
                    kc
                };
                mix_salt_first!(0, 0, k)
            } else {
                mix_salt_first!(
                    5,
                    0x2222_0003,
                    (((gu + 1) >> 2) << 16) | (((bgu + 1) >> 2) << 8) | (u >> 1),
                )
            };
            let h_j: u32 = if c == 0 {
                let kbase = ((gl >> 2) << 16) | ((bgl >> 2) << 8) | (l >> 1);
                let k = if (ll as i32 - l as i32).abs() >= 7 {
                    kbase | ((((ll + 4) >> 3) & 31) << 22)
                } else {
                    kbase
                };
                mix_salt_first!(6, 0x2222_0006, k)
            } else {
                let h_ur = if c == 1 {
                    mix_lut_ptr(self.mix_table_ptrs[MIX_TBL_H7_UR_C1], ur)
                } else {
                    mix_lut_ptr(self.mix_table_ptrs[MIX_TBL_H7_UR_C2], ur)
                };
                let pdur_m = unsafe {
                    *self.mix_table_ptrs[MIX_TBL_PDUR_4567].add((pdur & 0xff) as usize)
                };
                mix2(h_ur, pdur_m)
            };
            self.flat_ext_hashes[0] = h_j & self.flat_ext_masks[0];
            self.flat_ext_hashes[1] = (if has_prev {
                let side = if has_prev2 {
                    mix2(pdv | 0x10000, p2dv | 0x20000)
                } else {
                    mix_lut_ptr(self.mix_table_ptrs[MIX_TBL_PDH_OR], pdv)
                };
                mix2(
                    mix_salt_byte_small_mixed!(
                        u,
                        0x1111_0002,
                        self.mix_table_ptrs[MIX_TBL_A2_C1],
                        self.mix_table_ptrs[MIX_TBL_A2_C2]
                    ),
                    side,
                )
            } else {
                mix_salt_first!(8, 0x2222_0002, (cur_dv << 8) | u)
            }) & self.flat_ext_masks[1];
            self.flat_ext_hashes[2] = h_i & self.flat_ext_masks[2];
        }
        let ctx1 = if c > 0 { pc_cur as u8 } else { l as u8 };
        self.direct_base = ((c.min(3) as u32) << 16) | ctx1 as u32;
        if c == 0 {
            let key13 = if SMALL {
                ((l as u32) << 24)
                    | ((u as u32) << 16)
                    | ((ul as u32) << 8)
                    | ur as u32
            } else {
                ((l as u32) << 24)
                    | ((u as u32) << 16)
                    | ((((ul as u32) + 2) >> 2) << 8)
                    | ur as u32
            };
            h13 = mix_salt_first!(0, 0, key13);
        } else if c == 2 {
            h13 = mix_salt_first!(0, 0, (pc2_cur << 8) | pc_cur);
        } else if c == 1 {
            if (INT || x > 0)
                && (INT || y > 0)
                && (INT || x + 1 < img.width as usize)
                && activity == 0
                && !sat_r
            {
                let du = ur as i32 - l as i32;
                let q = (green_dd.clamp(-2, 2) + 2) as u32;
                let rel = if du == 0 {
                    0
                } else if (du ^ green_dd) < 0 {
                    1
                } else {
                    2
                };
                let key0 = (l << 5) | (q << 2) | rel;
                let key = if SMALL {
                    let du4 = ((du.abs() as u32) >> 4) & 15;
                    key0 | (((ur >> 2) & 63) << 13)
                        | (du4 << 19)
                        | (((pc_cur >> 7) & 1) << 23)
                        | (((uu >> 4) & 15) << 24)
                } else {
                    key0
                };
                h13 = mix_salt_first!(11, 0x6D2B_79F5, key);
            } else {
                let qd = unsafe {
                    *((self.mix_table_ptrs[MIX_TBL_GRAD_SIGNED] as *const u8)
                        .add((green_dd + 255) as usize)) as u32
                };
                let in13 = if AUX0 || aux == 0 {
                    mix_lut_ptr(self.mix_table_ptrs[MIX_TBL_SALT_L_C1], l)
                } else {
                    mix_salt_first!(0, 0, l)
                };
                // The large profile drops the current-channel up byte from
                // this context; keeping only the left-byte hash and input
                // gradient avoids over-conditioning the green context.
                h13 = if SMALL {
                    mix2(in13, mix2((ur + 4) >> 3, qd))
                } else {
                    mix2(in13, mix2(0, qd))
                };
            }
        } else {
            let r0 = getw(0, 0, 0);
            let g = getw(0, 0, 1);
            h13 = mix2(mix2(mix_salt_first!(0, 0, r0), mix2(g, l)), 0x0e);
        }
        // V21 fifth context in the match input lane: previous channel's
        // raw-source neighbourhood. The large profile keeps full byte
        // precision for c==1 and quantises c==2 to six bits per component
        // to balance context detail against hash-table density.
        // Small RGB does not consume the extra hash lane.
        if (c == 1 || c == 2) && !(SMALL && RGB3) {
            let pch = c - 1;
            let pc_up = if interior {
                if INT {
                    let u = self.src_cache.u;
                    if c == 1 { src_ch0(u) } else { src_ch1(u) }
                } else {
                    let chn = channels;
                    let idx = ((y - 1) * img.width as usize + x) * chn + pch;
                    unsafe { *img.samples.get_unchecked(idx) as u32 }
                }
            } else {
                getw(0, -1, pch) as u32
            };
            let pc_u = pc_cur & 255;
            let pc_l = pc_left & 255;
            if c == 1 {
                let pc_ur = if INT {
                    src_ch0(self.src_cache.ur)
                } else if y > 0 && x + 1 < img.width as usize {
                    getw(1, -1, 0) as u32
                } else {
                    ur & 255
                };
                if SMALL {
                    self.extra_hashes[1] = mix_salt_first!(
                        12,
                        0x8888_0002,
                        ((pc_u >> 2) << 16) | ((pc_ur >> 2) << 8) | ((ur & 255) >> 2),
                    ) & self.extra_masks[0];
                } else {
                    self.extra_hashes[2] = mix_salt_first!(
                        13,
                        0x5555_000A,
                        (pc_u << 16) | (pc_up << 8) | (u & 255),
                    ) & self.extra_masks[2];
                }
            } else {
                let pc2_u = pc2_cur & 255;
                let pc2_l = pc2_left & 255;
                if SMALL {
                    self.extra_hashes[1] = mix_salt_first!(
                        14,
                        0x3333_000C,
                        (pc2_u << 16) | (pc2_l << 8) | (l & 255),
                    ) & self.extra_masks[0];
                } else {
                    self.extra_hashes[2] = mix_salt_first!(
                        15,
                        0x3333_001E,
                        (pc_u << 16) | (pc_up << 8) | u,
                    ) & self.extra_masks[2];
                }
            }
        }
        if SMALL {
            h4 = 0;
            h5 = 0;
            h7 = 0;
            h8 = 0;
            h13 &= self.flat_masks[4] as u32;
        } else {
            h4 &= self.flat_masks[1] as u32;
            h5 &= self.flat_masks[2] as u32;
            h7 &= self.flat_masks[3] as u32;
            h8 &= self.flat_masks[4] as u32;
            h13 &= self.flat_masks[5] as u32;
        }
        let pb = 1u32;
        // build_prefix_salts always maps prefix 1 to 0.
        let ps = 0u32;
        let raw = self.direct_base | (pb << 8);
        let masks = self.flat_masks.as_ptr();
        unsafe {
            let ct = self.flat_ct.as_ref().unwrap_unchecked();
            let idx0 = ((raw as u32) & *masks) as usize;
            *self.idx.get_unchecked_mut(0) = idx0 as u32;
            ct[0].prefetch_premasked::<SMALL>(idx0);
            macro_rules! pf_ctx_dense {
                ($a:expr, $slot:expr) => {{
                    let idx = ($slot ^ ps) as usize;
                    *self.idx.get_unchecked_mut($a) = idx as u32;
                    ct.get_unchecked($a).prefetch_premasked::<SMALL>(idx);
                }};
            }
            if SMALL {
                pf_ctx_dense!(4, h13);
            } else {
                pf_ctx_dense!(1, h4);
                pf_ctx_dense!(2, h5);
                pf_ctx_dense!(3, h7);
                pf_ctx_dense!(4, h8);
                pf_ctx_dense!(5, h13);
            }
            if (c == 1 || c == 2) && !(SMALL && RGB3) {
                if SMALL {
                    let idx = (self.extra_hashes[1] ^ ps) as usize;
                    self.extra_idx[0] = idx as u32;
                    self.extra_ct[0].prefetch_premasked::<SMALL>(idx);
                } else {
                    let idx = (self.extra_hashes[2] ^ ps) as usize;
                    self.extra_idx[2] = idx as u32;
                    self.extra_ct[0].prefetch_premasked::<SMALL>(idx);
                }
            }
            // Prefetch the first ext-table lines before the bit loop; small
            // images need them from bit 4 onward. Large images drop ext tables.
            if SMALL {
                for e in 0..3usize {
                    let base = *self.ext_ptrs.get_unchecked(e) as *const u16;
                    let idx = (*self.flat_ext_hashes.get_unchecked(e) ^ ps) as usize;
                    crate::tables::prefetch_l1_ptr_nomem(base.add(idx) as *const u32);
                }
            }
        }
        // Five byte predictors into contiguous slots 0..4.
        let c8 = |v: i32| v.clamp(0, 255) as u32;
        let l32 = l as i32;
        let u32 = u as i32;
        let ul32 = ul as i32;
        let ur32 = ur as i32;
        let ll32 = ll as i32;
        let out = |v: i32| -> u32 {
            if chroma {
                flat_b(v) as u32
            } else {
                flat_c(v) as u32
            }
        };
        let unwrap = |raw: u32| -> i32 {
            if chroma {
                l32 + flat_s(raw as i32 - l32)
            } else {
                raw as i32
            }
        };
        let lw = l32;
        let uw = unwrap(u);
        let ulw = unwrap(ul);
        let urw = unwrap(ur);
        let llw = unwrap(ll);
        let uuw = unwrap(uu);
        let (sp_h, sp_v, sp_d) = (2 * lw - llw, 2 * uw - uuw, urw - ulw);
        let p0 = out((31 * sp_h + sp_v) / 32 + 11 * sp_d / 32);
        let qmin = lw.min(uw).min(ulw).min(urw);
        let qmax = lw.max(uw).max(ulw).max(urw);
        let qmid = lw + uw + ulw + urw - qmin - qmax;
        let p1 = out(qmid / 2 + sp_d / 2);
        if !(SMALL && C == 2 && INT && FEAT) {
            self.pred_bytes[0] = p0 as u8;
            self.pred_bytes[1] = p1 as u8;
        }
        let mut p16 = if c < 3 && (INT || x >= 2) && (INT || y >= 2) {
            if all_eq {
                l
            } else {
                let lu = lw;
                let uu_w = uw;
                let ul_w = ulw;
                let ur_w = urw;
                let ll_w = llw;
                let uuu_w2 = uuw;
                let lul_w = unwrap(lul);
                let uul_w = unwrap(uul);
                let nne_w = unwrap(nne);
                let uur_w = unwrap(uur);
                let nw2 = if interior {
                    let chn = channels;
                    let idx = ((y - 2) * img.width as usize + (x - 2)) * chn + c;
                    unsafe { *img.samples.get_unchecked(idx) as u32 }
                } else {
                    getw(-2, -2, c)
                };
                let nw2_w = unwrap(nw2);
                let cl = 3 * ((lu - ll_w).abs() + (uu_w - ul_w).abs());
                let cu = 3 * ((uu_w - uuu_w2).abs() + (lu - ul_w).abs());
                let cul = 2
                    * ((ul_w - nw2_w).abs() + (uu_w - uul_w).abs() + (lu - lul_w).abs());
                let cur = 2 * ((ur_w - uur_w).abs() + (uu_w - nne_w).abs() + (lu - uu_w).abs());
                let mut best = lu;
                let mut best_cost = cl;
                if cu < best_cost {
                    best_cost = cu;
                    best = uu_w;
                }
                if cul < best_cost {
                    best_cost = cul;
                    best = ul_w;
                }
                if cur < best_cost {
                    best = ur_w;
                }
                out(best)
            }
        } else if all_eq {
            l
        } else if dv - dh > 12 {
            l
        } else if dh - dv > 12 {
            u
        } else if chroma {
            flat_b(l32 + flat_s(u32 - l32) / 2 + flat_s(ur32 - ul32) / 4) as u32
        } else {
            c8((l32 + u32) / 2 + (ur32 - ul32) / 4)
        };
        let cc_horiz = if SMALL {
            0
        } else if c > 0 {
            l.wrapping_add(pc_cur).wrapping_sub(pc_left) & 255
        } else {
            flat_b(l32 + flat_s(l32 - ll32) / 2) as u32
        };
        let mut blue_eg = 0i32;
        let mut blue_red_only = false;
        let p21 = if c == 2 && (INT || x > 0) && (INT || y > 0) {
            let g0 = pc_cur as i32;
            let d0 = pc2_cur as i32;
            let (er, blue_med, eg) = if v7_blue_interior {
                (b7_er, b7_med, b7_eg)
            } else {
                (
                    flat_b(d0 + g0) - (self.src_cache.med & 0xff) as i32,
                    ((self.src_cache.med >> 16) & 0xff) as i32,
                    g0 - ((self.src_cache.med >> 8) & 0xff) as i32,
                )
            };
            let mut e = er;
            if !SMALL {
                blue_eg = eg;
                blue_red_only = eg == 0 && er != 0 && activity != 0;
            }
            if v13_blue_flat3 && activity != 0 {
                e = 0;
            }
            if SMALL {
                0
            } else {
                let blue = flat_c(blue_med + e.clamp(-16, 16));
                flat_b(blue - g0) as u32
            }
        } else if SMALL {
            0
        } else if c == 1 {
            let mut p = l.wrapping_add(pc_left).wrapping_sub(pc_cur) & 255;

            p
        } else if c == 2 {
            l.wrapping_add(pc_left).wrapping_sub(pc_cur) & 255
        } else {
            cc_horiz
        };
        if c == 2
            && (INT || x > 0)
            && (INT || y > 0)
            && activity == 0
            && p16 == l
        {
            if blue_eg != 0 {
                p16 = flat_b(l32 - blue_eg.signum()) as u32;
            } else if ur != l && (INT || x + 1 < img.width as usize) {
                p16 = flat_b(l32 + flat_s(ur32 - l32).signum()) as u32;
            }
        }
        if c == 2
            && (INT || x > 0)
            && (INT || y > 0)
            && activity != 0
            && b7_eg.abs() == 1
            && b7_er != 0
            && (b7_er - b7_eg).abs() <= 3
            && (p16 == p0 || p16 == gap)
        {
            p16 = flat_b(b7_med - pc_cur as i32) as u32;
        }
        if c == 1
            && (INT || x > 0)
            && (INT || y > 0)
            && !sat_r
            && activity == 0
            && p16 == l
        {
            if green_dd.abs() >= 2 {
                p16 = c8(l32 + green_dd.signum()) as u32;
            }
        }
        let sc = self.src_cache;
        let up_prev = |pch: usize| -> i32 {
            if interior {
                if INT {
                    let u = sc.u;
                    if pch == 0 {
                        src_ch0(u) as i32
                    } else if pch == 1 {
                        src_ch1(u) as i32
                    } else {
                        let chn = channels;
                        let idx = ((y - 1) * img.width as usize + x) * chn + pch;
                        unsafe { *img.samples.get_unchecked(idx) as i32 }
                    }
                } else {
                    let chn = channels;
                    let idx = ((y - 1) * img.width as usize + x) * chn + pch;
                    unsafe { *img.samples.get_unchecked(idx) as i32 }
                }
            } else {
                getw(0, -1, pch) as i32
            }
        };
        let p2_value = if c == 2 {
            let pch = c - 1;
            let pc_up = up_prev(pch);
            let pdv = pc_cur as i32 - pc_up;
            let pdh = pc_cur as i32 - pc_left as i32;
            let vpred = l32 + flat_s(u32 - l32) - pdv;
            let hpred = l32 - pdh;
            out((vpred + 7 * hpred + 4 * l32) / 12)
        } else {
            p16
        };
        if !(SMALL && C == 2 && INT && FEAT) {
            self.pred_bytes[2] = p2_value as u8;
        }
        if !SMALL {
            self.pred_bytes[3] = p21 as u8;
        }
        let old23 = if chroma {
            flat_b(u32 + 3 * flat_s(l32 - ul32) / 4) as u32
        } else {
            c8(u32 + 3 * (l32 - ul32) / 4)
        };
        let p10a_apply = (INT || x > 0)
            && (INT || y > 0)
            && (INT || x + 1 < img.width as usize)
            && c < 2
            && activity == 0
            && ur != l;
        let p10a_p = if p10a_apply {
            let delta = if c == 0 {
                flat_s(ur32 - l32)
            } else {
                ur32 - l32
            };
            out(l32 + delta.signum()) as u32
        } else {
            old23
        };
        let p11a_apply = c == 0
            && (INT || x >= 2)
            && (INT || y >= 2)
            && (INT || x + 1 < img.width as usize)
            && activity == 0
            && ur == l
            && ll != l;
        let p11a_p = if p11a_apply {
            flat_b(l32 + flat_s(ll32 - l32).signum()) as u32
        } else {
            0
        };
        let mut left_exact = false;
        let mut best_cost_out = 255i32;
        let p23 = if c == 2 && (INT || x > 0) && (INT || y > 0) && (INT || x + 1 < img.width as usize) {
            let g0 = pc_cur as i32;
            let d0 = pc2_cur as i32;
            let (g_l, d_l) = (pc_left as i32, pc2_left as i32);
            if g0 == g_l && d0 == d_l {
                left_exact = true;
                best_cost_out = 0;
                l
            } else {
                let (g_u, g_ur, g_ul, d_u, d_ur, d_ul) = if INT {
                    let (u, ur, ul) = (sc.u, sc.ur, sc.ul);
                    (
                        src_ch1(u) as i32,
                        src_ch1(ur) as i32,
                        src_ch1(ul) as i32,
                        src_ch0(u) as i32,
                        src_ch0(ur) as i32,
                        src_ch0(ul) as i32,
                    )
                } else if interior {
                    let chn = channels;
                    let row = ((y - 1) * img.width as usize + x) * chn;
                    unsafe {
                        let p = img.samples.as_ptr().add(row);
                        (
                            *p.add(1) as i32,
                            *p.add(chn + 1) as i32,
                            *p.sub(chn).add(1) as i32,
                            *p as i32,
                            *p.add(chn) as i32,
                            *p.sub(chn) as i32,
                        )
                    }
                } else {
                    (
                        getw(0, -1, 1) as i32,
                        getw(1, -1, 1) as i32,
                        getw(-1, -1, 1) as i32,
                        getw(0, -1, 0) as i32,
                        getw(1, -1, 0) as i32,
                        getw(-1, -1, 0) as i32,
                    )
                };
                let cl = (g0 - g_l).abs() + flat_s(d0 - d_l).abs();
                let cu = (g0 - g_u).abs() + flat_s(d0 - d_u).abs();
                let cur = (g0 - g_ur).abs() + flat_s(d0 - d_ur).abs();
                let cul = (g0 - g_ul).abs() + flat_s(d0 - d_ul).abs();
                let take_u = cu < cl;
                let best1 = if take_u { u } else { l };
                let cost1 = if take_u { cu } else { cl };
                let take_ur = cur < cost1;
                let best2 = if take_ur { ur } else { best1 };
                let cost2 = if take_ur { cur } else { cost1 };
                let take_ul = cul < cost2;
                let best3 = if take_ul { ul } else { best2 };
                let best_cost = if take_ul { cul } else { cost2 };
                best_cost_out = best_cost;
                best3
            }
        } else if p10a_apply {
            p10a_p
        } else if p11a_apply {
            p11a_p
        } else {
            old23
        };
        let p4_value = if c == 1 {
            let pch = c - 1;
            let pc_up = up_prev(pch);
            let pdv = flat_s(pc_cur as i32 - pc_up);
            out(l32 + flat_s(u32 - l32) - pdv)
        } else if c == 0 {
            let ph = 3 * lw - 3 * llw + unwrap(lll);
            let pv = 3 * uw - 3 * uuw + unwrap(uuu);
            let hv = (sp_h + sp_v) / 2;
            let so = (ph + pv) / 2;
            out(((32 - 8) * hv + 8 * so) / 32 + 4 * sp_d / 32)
        } else {
            p23
        };
        if !(SMALL && C == 2 && INT && FEAT) {
            self.pred_bytes[4] = p4_value as u8;
        }


        let ch = c.min(3);
        // Small-profile mixer bases are computed from `ch` here; only the
        // large predictor reads `self.ch` after the start.
        if !SMALL {
            self.ch = ch;
            self.active_sched = self.flat_sched[(ch as usize).min(3)];
        }
        if !RGB3 {
            self.extra_on = ch == 1 || ch == 2;
        }
        let gate_state = if SMALL {
            if AUX0 || aux == 0 {
                let raw_high = if RGB3 || channels >= 3 {
                    self.src_cache.raw_high
                } else {
                    activity >= 12
                };
                let t_high = (act >= 2) as usize;
                t_high + ((raw_high as usize) << 1)
            } else {
                act
            }
        } else {
            0
        };
        let mut right_pred_val = l32;
        {
            let ch_t = c.min(2);
            let tx = x / TILE14_STRIDE;
            let slot = tx * 3 + ch_t;
            let nf = match ch_t {
                0 => 18,
                1 => 21,
                _ => 26,
            };
            let mut nfe = nf;
            let cnt = unsafe { *self.tile14_row_cnt.get_unchecked(slot) as usize };
            let feat_base = unsafe {
                self.tile14_feat_scratch.as_mut_ptr().add(tx) as *mut i8
            };
            let fp = unsafe {
                match ch_t {
                    0 => feat_base.add(cnt * TILE14_ROW_RED_STRIDE),
                    1 => feat_base.add(TILE14_GREEN_FEAT_OFF + cnt * TILE14_ROW_GREEN_STRIDE),
                    _ => feat_base.add(TILE14_BLUE_FEAT_OFF + cnt * TILE14_ROW_BLUE_STRIDE),
                }
            };
            let feat_ptr = fp as *const i8;
            let red26_large = !SMALL && self._flat_pred_pad[0] == 0;
            if c < 3 {
            if SMALL {
                unsafe {
                    { let v = (flat_s(u as i32 - l32)); *fp.add(0) = v as i8; }
                    { let v = (flat_s(ul as i32 - l32)); *fp.add(1) = v as i8; }
                    { let v = (flat_s(ur as i32 - l32)); *fp.add(2) = v as i8; }
                    { let v = (flat_s(ll as i32 - l32)); *fp.add(3) = v as i8; }
                    if !(C == 0) {
                        let v = flat_s(uu as i32 - l32);
                        *fp.add(4) = v as i8;
                    }
                    { let v = (flat_s(uuu as i32 - l32)); *fp.add(5) = v as i8; }
                    { let v = (flat_s(lll as i32 - l32)); *fp.add(6) = v as i8; }
                    { let v = (flat_s(nne as i32 - l32)); *fp.add(7) = v as i8; }
                    { let v = (flat_s(uur as i32 - l32)); *fp.add(8) = v as i8; }
                    { let v = (flat_s(lul as i32 - l32)); *fp.add(9) = v as i8; }
                    match ch_t {
                        0 => {
                            *fp.add(4) = flat_s(-l32) as i8;
                            let sc = self.src_cache;
                            let raw_gu = ((sc.u >> 8) & 255) as i32;
                            let raw_gl = ((sc.l >> 8) & 255) as i32;
                            let raw_gul = ((sc.ul >> 8) & 255) as i32;
                            let raw_gur = ((sc.ur >> 8) & 255) as i32;
                            let raw_guu = if (INT || y >= 2) { getw(0, -2, 1) as i32 } else { 0 };
                            { let v = (flat_s(raw_gu - raw_gl)); *fp.add(10) = v as i8; }
                            { let v = (flat_s(raw_gul - raw_gl)); *fp.add(11) = v as i8; }
                            { let v = (flat_s(raw_gur - raw_gl)); *fp.add(12) = v as i8; }
                            { let v = (flat_s(raw_guu - raw_gl)); *fp.add(13) = v as i8; }
                            let c2l = ((((sc.l >> 16) & 255).wrapping_sub((sc.l >> 8) & 255)) as i32) & 255;
                            let c2u = ((((sc.u >> 16) & 255).wrapping_sub((sc.u >> 8) & 255)) as i32) & 255;
                            let c2ul = ((((sc.ul >> 16) & 255).wrapping_sub((sc.ul >> 8) & 255)) as i32) & 255;
                            let c2ur = ((((sc.ur >> 16) & 255).wrapping_sub((sc.ur >> 8) & 255)) as i32) & 255;
                            let c2ll = if (INT || x >= 2) { getw(-2, 0, 2) as i32 } else { 0 };
                            { let v = (flat_s(c2l - c2u)); *fp.add(14) = v as i8; }
                            { let v = (flat_s(c2ul - c2l)); *fp.add(15) = v as i8; }
                            { let v = (flat_s(c2ur - c2l)); *fp.add(16) = v as i8; }
                            { let v = (flat_s(c2ll - c2l)); *fp.add(17) = v as i8; }
                            let raw_gll = if (INT || x >= 2) { getw(-2, 0, 1) as i32 } else { 0 };
                            let raw_glul = if (INT || x >= 2) && (INT || y > 0) { getw(-2, -1, 1) as i32 } else { 0 };
                            { let v = (flat_s(raw_gll - raw_gl)); *fp.add(18) = v as i8; }
                            { let v = (flat_s(raw_glul - raw_gl)); *fp.add(19) = v as i8; }
                            { let v = (flat_s(med_predict(ur, u, ul) as i32 - l32)); *fp.add(20) = v as i8; }
                            let c2_lx = if (INT || x > 0) { getw(-1, 0, 2) as i32 } else { 0 };
                            let c2_lul = if (INT || x >= 2) && (INT || y > 0) { getw(-2, -1, 2) as i32 } else { 0 };
                            { let v = (flat_s(raw_gl - l32)); *fp.add(21) = v as i8; }
                            { let v = (flat_s(uul as i32 - l32)); *fp.add(22) = v as i8; }
                            { let v = (flat_s(c2_lul - c2_lx)); *fp.add(23) = v as i8; }
                            nfe = 24;
                        }
                        1 => {
                            let pc_up = up_prev(0);
                            { let v = (flat_s(pc_cur as i32 - pc_left as i32)); *fp.add(10) = v as i8; }
                            { let v = (flat_s(med_predict(ur, u, ul) as i32 - l32)); *fp.add(11) = v as i8; }
                            { let v = (flat_s(pc_cur as i32 - pc_up)); *fp.add(12) = v as i8; }
                            let pc_ul = if INT { src_ch0(self.src_cache.ul) as i32 } else if (y > 0) && (x > 0) { getw(-1, -1, 0) as i32 } else { 0 };
                            let pc_ll = if (INT || x >= 2) { getw(-2, 0, 0) as i32 } else { 0 };
                            let pc_uu = if (INT || y >= 2) { getw(0, -2, 0) as i32 } else { 0 };
                            { let v = (flat_s(pc_left as i32 - pc_ul)); *fp.add(13) = v as i8; }
                            { let v = (flat_s(pc_up - pc_ul)); *fp.add(14) = v as i8; }
                            { let v = (flat_s(pc_left as i32 - pc_ll)); *fp.add(15) = v as i8; }
                            { let v = (flat_s(pc_up - pc_uu)); *fp.add(16) = v as i8; }
                            { let v = (flat_s((pc_cur as i32 - pc_left as i32) - (l32 - ul32))); *fp.add(17) = v as i8; }
                            { let v = (flat_s(l32 - 2 * ll32 + lll as i32)); *fp.add(18) = v as i8; }
                            { let v = (flat_s(u32 - 2 * (uu as i32) + uuu as i32)); *fp.add(19) = v as i8; }
                            if RGB3 && C == 1 {
                                let red_row = feat_base.add(cnt * TILE14_ROW_RED_STRIDE) as *const i8;
                                *fp.add(20) = *red_row.add(17);
                            } else {
                                let sc = self.src_cache;
                                let c2l = ((((sc.l >> 16) & 255).wrapping_sub((sc.l >> 8) & 255)) as i32) & 255;
                                let c2ll = if (INT || x >= 2) { getw(-2, 0, 2) as i32 } else { 0 };
                                { let v = (flat_s(c2ll - c2l)); *fp.add(20) = v as i8; }
                            }
                            { let v = (flat_s(uul as i32 - l32)); *fp.add(21) = v as i8; }
                            let pc_ur = if INT {
                                src_ch0(self.src_cache.ur) as i32
                            } else if y > 0 && x + 1 < img.width as usize {
                                getw(1, -1, 0) as i32
                            } else { 0 };
                            let pc_lul = if (INT || x >= 2) && (INT || y > 0) {
                                getw(-2, -1, 0) as i32
                            } else { 0 };
                            { let v = (flat_s(pc_ur - pc_left as i32)); *fp.add(22) = v as i8; }
                            { let v = (flat_s(pc_lul - pc_left as i32)); *fp.add(23) = v as i8; }
                            nfe = 24;
                        }
                        _ => {
                            if RGB3 && C == 2 {
                                let red_row = feat_base.add(cnt * TILE14_ROW_RED_STRIDE) as *const i8;
                                let green_row = feat_base.add(TILE14_GREEN_FEAT_OFF + cnt * TILE14_ROW_GREEN_STRIDE) as *const i8;
                                *fp.add(11) =
                                    flat_s(l32 - 2 * (ll as i32) + lll as i32) as i8;
                                *fp.add(14) =
                                    flat_s(med_predict(l, u, ul) as i32 - l32) as i8;
                                *fp.add(16) = flat_s(
                                    (u as i32 - 2 * l32 + ll as i32).clamp(-32, 32),
                                ) as i8;
                                *fp.add(19) = flat_s(
                                    u as i32 - 2 * (uu as i32) + uuu as i32,
                                ) as i8;
                                *fp.add(20) = flat_s(
                                    ul as i32 - 2 * (u as i32) + ur as i32,
                                ) as i8;
                                *fp.add(21) =
                                    flat_s((u as i32 - l32).clamp(-127, 127)) as i8;
                                let pc_up = up_prev(1);
                                { let v = (flat_s(pc_cur as i32 - pc_left as i32)); *fp.add(10) = v as i8; }
                                { let v = (flat_s(pc_cur as i32 - pc_up)); *fp.add(12) = v as i8; }
                                let pc_uu = if (INT || y >= 2) { getw(0, -2, 1) as i32 } else { 0 };
                                *fp.add(15) = *green_row.add(12);
                                *fp.add(22) = (*green_row.add(3)).wrapping_neg();
                                { let v = (flat_s(pc_up - pc_uu)); *fp.add(23) = v as i8; }
                                { let v = (flat_s(pc2_cur as i32 - pc2_left as i32)); *fp.add(13) = v as i8; }
                                tile14_feat_copy_u16(fp.add(17), red_row.add(11));
                                tile14_feat_copy_u32(fp.add(24), green_row.add(13));
                                let swapped = core::ptr::read_unaligned(
                                    green_row.add(22) as *const u16,
                                ).swap_bytes();
                                core::ptr::write_unaligned(fp.add(29) as *mut u16, swapped);
                                *fp.add(28) = *green_row.add(6);
                                { let v = (flat_s(uul as i32 - l32)); *fp.add(31) = v as i8; }
                            } else {
                            *fp.add(11) =
                                flat_s(l32 - 2 * (ll as i32) + lll as i32) as i8;
                            *fp.add(14) =
                                flat_s(med_predict(l, u, ul) as i32 - l32) as i8;
                            *fp.add(16) = flat_s(
                                (u as i32 - 2 * l32 + ll as i32).clamp(-32, 32),
                            ) as i8;
                            *fp.add(19) = flat_s(
                                u as i32 - 2 * (uu as i32) + uuu as i32,
                            ) as i8;
                            *fp.add(20) = flat_s(
                                ul as i32 - 2 * (u as i32) + ur as i32,
                            ) as i8;
                            *fp.add(21) =
                                flat_s((u as i32 - l32).clamp(-127, 127)) as i8;
                            let pc_up = up_prev(1);
                            { let v = (flat_s(pc_cur as i32 - pc_left as i32)); *fp.add(10) = v as i8; }
                            { let v = (flat_s(pc_cur as i32 - pc_up)); *fp.add(12) = v as i8; }
                            let pc_ll = if (INT || x >= 2) { getw(-2, 0, 1) as i32 } else { 0 };
                            let pc_uu = if (INT || y >= 2) { getw(0, -2, 1) as i32 } else { 0 };
                            { let v = (flat_s(pc_left as i32 - pc_ll)); *fp.add(22) = v as i8; }
                            { let v = (flat_s(pc_up - pc_uu)); *fp.add(23) = v as i8; }
                            let pc2_up = up_prev(0);
                            { let v = (flat_s(pc2_cur as i32 - pc2_left as i32)); *fp.add(13) = v as i8; }
                            { let v = (flat_s(pc2_cur as i32 - pc2_up)); *fp.add(15) = v as i8; }
                            let p2_ul = if INT { src_ch0(self.src_cache.ul) as i32 } else if y > 0 && x > 0 { getw(-1, -1, 0) as i32 } else { 0 };
                            let p2_up = pc2_up;
                            { let v = (flat_s(pc2_left as i32 - p2_ul)); *fp.add(24) = v as i8; }
                            { let v = (flat_s(p2_up - p2_ul)); *fp.add(25) = v as i8; }
                            let sc = self.src_cache;
                            let raw_gl = ((sc.l >> 8) & 255) as i32;
                            let raw_gul = ((sc.ul >> 8) & 255) as i32;
                            let raw_gur = ((sc.ur >> 8) & 255) as i32;
                            { let v = (flat_s(raw_gul - raw_gl)); *fp.add(17) = v as i8; }
                            { let v = (flat_s(raw_gur - raw_gl)); *fp.add(18) = v as i8; }
                            let p2_ll = if (INT || x >= 2) { getw(-2, 0, 0) as i32 } else { 0 };
                            let p2_uu = if (INT || y >= 2) { getw(0, -2, 0) as i32 } else { 0 };
                            { let v = (flat_s(pc2_left as i32 - p2_ll)); *fp.add(26) = v as i8; }
                            { let v = (flat_s(pc2_up - p2_uu)); *fp.add(27) = v as i8; }
                            let g_lll = if (INT || x >= 3) { getw(-3, 0, 1) as i32 } else { 0 };
                            { let v = (flat_s(g_lll - raw_gl)); *fp.add(28) = v as i8; }
                            let rmin_g_lul = if (INT || x >= 2) && (INT || y > 0) {
                                getw(-2, -1, 0) as i32
                            } else { 0 };
                            let rmin_g_ur = if INT {
                                src_ch0(self.src_cache.ur) as i32
                            } else if y > 0 && x + 1 < img.width as usize {
                                getw(1, -1, 0) as i32
                            } else { 0 };
                            { let v = (flat_s(rmin_g_lul - pc2_left as i32)); *fp.add(29) = v as i8; }
                            { let v = (flat_s(rmin_g_ur - pc2_left as i32)); *fp.add(30) = v as i8; }
                            { let v = (flat_s(uul as i32 - l32)); *fp.add(31) = v as i8; }
                            }
                            nfe = 32;
                        }
                    }
                }
            } else {
                unsafe {
                    { let v = (flat_s(u as i32 - l32)); *fp.add(0) = v as i8; }
                    { let v = (flat_s(ul as i32 - l32)); *fp.add(1) = v as i8; }
                    { let v = (flat_s(ur as i32 - l32)); *fp.add(2) = v as i8; }
                    { let v = (flat_s(ll as i32 - l32)); *fp.add(3) = v as i8; }
                    { let v = (flat_s(uu as i32 - l32)); *fp.add(4) = v as i8; }
                    // Blue replaces the vertical lag in slot 5 with a
                    // cross-channel horizontal gradient residual below.
                    if !(C == 2) {
                        let v = flat_s(uuu as i32 - l32);
                        *fp.add(5) = v as i8;
                    }
                    { let v = (flat_s(lll as i32 - l32)); *fp.add(6) = v as i8; }
                    { let v = (flat_s(nne as i32 - l32)); *fp.add(7) = v as i8; }
                    { let v = (flat_s(lul as i32 - l32)); *fp.add(9) = v as i8; }
                    match ch_t {
                        0 => {
                            let raw_gu = (self.src_cache.u >> 8) as i32;
                            let raw_gl = self._flat_pred_pad[2] as i32;
                            let raw_gul = (self.src_cache.ul >> 8) as i32;
                            let c2l = self._flat_pred_pad[3] as i32;
                            let c2u = ((self.src_cache.u >> 16).wrapping_sub(self.src_cache.u >> 8)) as i32;
                            let c2ul = ((self.src_cache.ul >> 16).wrapping_sub(self.src_cache.ul >> 8)) as i32;
                            let c2ur = ((self.src_cache.ur >> 16).wrapping_sub(self.src_cache.ur >> 8)) as i32;
                            let c2ll = if (INT || x >= 2) { getw(-2, 0, 2) as i32 } else { 0 };
                            let raw_gll = if (INT || x >= 2) { getw(-2, 0, 1) as i32 } else { 0 };
                            let raw_glul = if (INT || x >= 2) && (INT || y > 0) { getw(-2, -1, 1) as i32 } else { 0 };
                            let raw_guul = if (INT || x > 0) && (INT || y >= 2) { getw(-1, -2, 1) as i32 } else { 0 };
                            { let v = (flat_s(getw(-3, -1, 0) as i32 - l32)); *fp.add(8) = v as i8; }
                            { let v = (flat_s(raw_gu - raw_gl)); *fp.add(10) = v as i8; }
                            { let v = (flat_s(raw_gul - raw_gl)); *fp.add(11) = v as i8; }
                            { let v = (flat_s(getw(4, -1, 0) as i32 - l32)); *fp.add(12) = v as i8; }
                            { let v = (flat_s(getw(7, -1, 0) as i32 - l32)); *fp.add(13) = v as i8; }
                            { let v = (flat_s(c2l - c2u)); *fp.add(14) = v as i8; }
                            { let v = (flat_s(c2ul - c2l)); *fp.add(15) = v as i8; }
                            { let v = (flat_s(c2ur - c2l)); *fp.add(16) = v as i8; }
                            { let v = (flat_s(c2ll - c2l)); *fp.add(17) = v as i8; }
                            { let v = (flat_s(raw_gll - raw_gl)); *fp.add(18) = v as i8; }
                            { let v = (flat_s(raw_glul - raw_gl)); *fp.add(19) = v as i8; }
                            { let v = (flat_s(raw_guul - raw_gl)); *fp.add(20) = v as i8; }
                            { let v = (flat_s(raw_gl - l32)); *fp.add(21) = v as i8; }
                            { let v = (flat_s(uul as i32 - l32)); *fp.add(22) = v as i8; }
                            { let v = (flat_s(getw(2, -1, 0) as i32 - l32)); *fp.add(23) = v as i8; }
                            // Large non-region red rows add the causal
                            // up-up-right and up-left diagonal taps used by
                            // the adaptive predictors, aligning red with the
                            // richer neighbor set of green/blue rows.
                            // Region-copy streams keep the 24-feature red row
                            // so copy maps retain their exact stale-neighbour
                            // behavior.
                            if red26_large {
                                { let v = (flat_s(uur as i32 - l32)); *fp.add(24) = v as i8; }
                                { let v = (flat_s(getw(-2, -2, 0) as i32 - l32)); *fp.add(25) = v as i8; }
                                nfe = 26;
                            } else {
                                nfe = 24;
                            }
                        }
                        1 => {
                            macro_rules! green_fast {
                                () => {{
                                    let red_row = feat_base.add(cnt * TILE14_ROW_RED_STRIDE) as *const i8;
                                    let g10 = flat_s(pc_cur as i32 - pc_left as i32);
                                    let (g12, g13, g22) = if RGB3 && self._flat_pred_pad[0] == 0 {
                                        (
                                            flat_s(g10 - *red_row.add(0) as i32),
                                            (*red_row.add(1)).wrapping_neg(),
                                            *red_row.add(2),
                                        )
                                    } else {
                                        let pc_up = up_prev(0);
                                        let pc_ul = if INT { src_ch0(self.src_cache.ul) as i32 } else if (y > 0) && (x > 0) { getw(-1, -1, 0) as i32 } else { 0 };
                                        let pc_ur = if INT {
                                            src_ch0(self.src_cache.ur) as i32
                                        } else if y > 0 && x + 1 < img.width as usize {
                                            getw(1, -1, 0) as i32
                                        } else { 0 };
                                        (
                                            flat_s(pc_cur as i32 - pc_up),
                                            flat_s(pc_left as i32 - pc_ul) as i8,
                                            flat_s(pc_ur as i32 - pc_left as i32) as i8,
                                        )
                                    };
                                    { let v = (flat_s(uur as i32 - l32)); *fp.add(8) = v as i8; }
                                    *fp.add(10) = g10 as i8;
                                    { let v = (flat_s(pc_left as i32 - l32)); *fp.add(11) = v as i8; }
                                    *fp.add(12) = g12 as i8;
                                    *fp.add(13) = g13;
                                    { let v = (flat_s(getw(4, -1, 1) as i32 - l32)); *fp.add(14) = v as i8; }
                                    { let v = (flat_s(getw(9, -1, 1) as i32 - l32)); *fp.add(15) = v as i8; }
                                    { let v = flat_s(g10 - g12 - *red_row.add(4) as i32); *fp.add(16) = v as i8; }
                                    tile14_feat_copy_u32(fp.add(17), red_row.add(14));
                                    { let v = (flat_s(getw(2, -1, 1) as i32 - l32)); *fp.add(20) = v as i8; }
                                    { let v = (flat_s(uul as i32 - l32)); *fp.add(21) = v as i8; }
                                    *fp.add(22) = g22;
                                    *fp.add(23) = *red_row.add(9);
                                    *fp.add(25) = *red_row.add(6);
                                    { let v = (flat_s(getw(-3, -1, 1) as i32 - l32)); *fp.add(24) = v as i8; }
                                }};
                            }
                            if PARTIAL {
                                tile14_large_green_partial::<INT, FEAT>(
                                    fp, img, x, y, base_row, stride as isize, chn,
                                    l32, uur, uul, pc_cur, pc_left,
                                    self.src_cache.l, self.src_cache.u,
                                    self.src_cache.ul, self.src_cache.ur,
                                );
                            } else {
                                green_fast!();
                            }
                            nfe = 26;
                        }
                        _ => {
                            if C == 2 {
                                macro_rules! blue_fast {
                                    () => {{
                                        let red_row = feat_base.add(cnt * TILE14_ROW_RED_STRIDE) as *const i8;
                                        let green_row = feat_base.add(TILE14_GREEN_FEAT_OFF + cnt * TILE14_ROW_GREEN_STRIDE) as *const i8;
                                        // Precompute bytes reused across several blue features so
                                        // feature-row stores cannot force repeated alias loads.
                                        let r10 = *red_row.add(10);
                                        let r11 = *red_row.add(11);
                                        let g4 = *green_row.add(4);
                                        let g10 = *green_row.add(10);
                                        let g12 = *green_row.add(12);
                                        let g13 = *green_row.add(13);
                                        let raw_gl = self._flat_pred_pad[2] as i32;
                                        let raw_gur = (self.src_cache.ur >> 8) as i32;
                                        let b18 = flat_s(raw_gur - raw_gl) as i8;
                                        let g_diff = flat_s(pc_cur as i32 - pc_left as i32);
                                        { let v = (flat_s(g_diff - g10 as i32)); *fp.add(5) = v as i8; }
                                        { let v = (flat_s(uur as i32 - l32)); *fp.add(8) = v as i8; }
                                        *fp.add(10) = g_diff as i8;
                                        { let v = (flat_s(pc_left as i32 - l32)); *fp.add(11) = v as i8; }
                                        if INT {
                                            { let v = (flat_s(g_diff - r10 as i32)); *fp.add(12) = v as i8; }
                                        } else {
                                            let pc_up = up_prev(1);
                                            { let v = (flat_s(pc_cur as i32 - pc_up)); *fp.add(12) = v as i8; }
                                        }
                                        *fp.add(13) = g10;
                                        { let v = (flat_s(pc2_left as i32 - l32)); *fp.add(14) = v as i8; }
                                        *fp.add(15) = g12;
                                        tile14_feat_copy_u16(fp.add(16), red_row.add(10));
                                        *fp.add(18) = b18;
                                        *fp.add(19) = g4;
                                        if INT {
                                            *fp.add(20) = r11.wrapping_neg();
                                            *fp.add(21) = r10.wrapping_sub(r11);
                                            *fp.add(23) = r10.wrapping_sub(g4);
                                        } else {
                                            let pc_up = up_prev(1);
                                            let pc_ul = if y > 0 && x > 0 { getw(-1, -1, 1) as i32 } else { 0 };
                                            *fp.add(20) = flat_s(pc_left as i32 - pc_ul) as i8;
                                            *fp.add(21) = flat_s(pc_up - pc_ul) as i8;
                                            let raw_guu = if y >= 2 { getw(0, -2, 1) as i32 } else { 0 };
                                            *fp.add(23) = flat_s(pc_up - raw_guu) as i8;
                                        }
                                        *fp.add(22) = (*green_row.add(3)).wrapping_neg();
                                        *fp.add(24) = g13;
                                        *fp.add(25) = g10.wrapping_sub(g12).wrapping_add(g13);
                                        *fp.add(26) = (*red_row.add(3)).wrapping_neg();
                                        *fp.add(27) = *green_row.add(16);
                                        *fp.add(28) = *green_row.add(6);
                                        let swapped = core::ptr::read_unaligned(
                                            green_row.add(22) as *const u16,
                                        ).swap_bytes();
                                        core::ptr::write_unaligned(fp.add(29) as *mut u16, swapped);
                                        { let v = (flat_s(uul as i32 - l32)); *fp.add(31) = v as i8; }
                                        *fp.add(32) = *red_row.add(4);
                                        *fp.add(33) = *green_row.add(9);
                                        *fp.add(34) = *green_row.add(25);
                                    }};
                                }
                                if PARTIAL {
                                    tile14_large_blue_partial::<INT, FEAT>(
                                        fp, img, x, y, base_row, stride as isize, chn,
                                        l32, uul, uur,
                                        pc_cur, pc_left, pc2_cur, pc2_left,
                                        self.src_cache.l, self.src_cache.u,
                                        self.src_cache.ul, self.src_cache.ur,
                                    );
                                } else {
                                    blue_fast!();
                                }
                            } else {
                            let pc_up = up_prev(1);
                            let pc_ul = if INT { src_ch1(self.src_cache.ul) as i32 } else if (y > 0) && (x > 0) { getw(-1, -1, 1) as i32 } else { 0 };
                            let pc_ll = if (INT || x >= 2) { getw(-2, 0, 1) as i32 } else { 0 };
                            let raw_guu = if (INT || y >= 2) { getw(0, -2, 1) as i32 } else { 0 };
                            let pc2_up = up_prev(0);
                            let p2_ul = if INT { src_ch0(self.src_cache.ul) as i32 } else if y > 0 && x > 0 { getw(-1, -1, 0) as i32 } else { 0 };
                            let p2_up = pc2_up;
                            let raw_gu = ((self.src_cache.u >> 8) & 255) as i32;
                            let raw_gl = ((self.src_cache.l >> 8) & 255) as i32;
                            let raw_gul = ((self.src_cache.ul >> 8) & 255) as i32;
                            let raw_gur = ((self.src_cache.ur >> 8) & 255) as i32;
                            let p2_ll = if (INT || x >= 2) { getw(-2, 0, 0) as i32 } else { 0 };
                            let p2_uu = if (INT || y >= 2) { getw(0, -2, 0) as i32 } else { 0 };
                            let g_l = if INT { src_ch1(self.src_cache.l) as i32 } else if x > 0 { getw(-1, 0, 1) as i32 } else { 0 };
                            let g_lll = if (INT || x >= 3) { getw(-3, 0, 1) as i32 } else { 0 };
                            let rmin_g_l = if INT { src_ch0(self.src_cache.l) as i32 } else if x > 0 { getw(-1, 0, 0) as i32 } else { 0 };
                            let rmin_g_lul = if (INT || x >= 2) && (INT || y > 0) { getw(-2, -1, 0) as i32 } else { 0 };
                            let rmin_g_ur = if INT {
                                src_ch0(self.src_cache.ur) as i32
                            } else if y > 0 && x + 1 < img.width as usize {
                                getw(1, -1, 0) as i32
                            } else { 0 };
                            let g_lul = if (INT || x >= 2) && (INT || y > 0) { getw(-2, -1, 1) as i32 } else { 0 };
                            let p2_lll = if (INT || x >= 3) { getw(-3, 0, 0) as i32 } else { 0 };
                            { let v = (flat_s((pc_cur as i32 - pc_left as i32) - (pc2_cur as i32 - pc2_left as i32))); *fp.add(5) = v as i8; }
                            { let v = (flat_s(uur as i32 - l32)); *fp.add(8) = v as i8; }
                            { let v = (flat_s(pc_cur as i32 - pc_left as i32)); *fp.add(10) = v as i8; }
                            { let v = (flat_s(pc_left as i32 - l32)); *fp.add(11) = v as i8; }
                            { let v = (flat_s(pc_cur as i32 - pc_up)); *fp.add(12) = v as i8; }
                            { let v = (flat_s(pc2_cur as i32 - pc2_left as i32)); *fp.add(13) = v as i8; }
                            { let v = (flat_s(pc2_left as i32 - l32)); *fp.add(14) = v as i8; }
                            { let v = (flat_s(pc2_cur as i32 - pc2_up)); *fp.add(15) = v as i8; }
                            { let v = (flat_s(raw_gu - raw_gl)); *fp.add(16) = v as i8; }
                            { let v = (flat_s(raw_gul - raw_gl)); *fp.add(17) = v as i8; }
                            { let v = (flat_s(raw_gur - raw_gl)); *fp.add(18) = v as i8; }
                            { let v = (flat_s(raw_guu - raw_gl)); *fp.add(19) = v as i8; }
                            { let v = (flat_s(pc_left as i32 - pc_ul)); *fp.add(20) = v as i8; }
                            { let v = (flat_s(pc_up - pc_ul)); *fp.add(21) = v as i8; }
                            { let v = (flat_s(pc_left as i32 - pc_ll)); *fp.add(22) = v as i8; }
                            { let v = (flat_s(pc_up - raw_guu)); *fp.add(23) = v as i8; }
                            { let v = (flat_s(pc2_left as i32 - p2_ul)); *fp.add(24) = v as i8; }
                            { let v = (flat_s(p2_up - p2_ul)); *fp.add(25) = v as i8; }
                            { let v = (flat_s(pc2_left as i32 - p2_ll)); *fp.add(26) = v as i8; }
                            { let v = (flat_s(pc2_up - p2_uu)); *fp.add(27) = v as i8; }
                            { let v = (flat_s(g_lll - g_l)); *fp.add(28) = v as i8; }
                            { let v = (flat_s(rmin_g_lul - rmin_g_l)); *fp.add(29) = v as i8; }
                            { let v = (flat_s(rmin_g_ur - rmin_g_l)); *fp.add(30) = v as i8; }
                            { let v = (flat_s(uul as i32 - l32)); *fp.add(31) = v as i8; }
                            { let v = (flat_s(p2_uu - rmin_g_l)); *fp.add(32) = v as i8; }
                            { let v = (flat_s(g_lul - g_l)); *fp.add(33) = v as i8; }
                            { let v = (flat_s(p2_lll - rmin_g_l)); *fp.add(34) = v as i8; }
                            }
                            nfe = 35;
                        }

                    }
                }
            }
                let sh = match ch_t {
                    0 => 10,
                    1 => if SMALL { 10 } else { 11 },
                    _ => if SMALL { 12 } else { 11 },
                };
                let ncols = (img.width as usize + TILE14_STRIDE - 1) / TILE14_STRIDE;
                if EXT && !SMALL && tx >= 2 && tx + 2 < ncols {
                    let base = unsafe {
                        self.tile14_w.as_ptr().add((slot - 6) * TILE14_B_LEN)
                    };
                    let d = if C == 0 || C == 2 {
                        match ch_t {
                            0 => if red26_large {
                                tile14_dot4::<26, true>(base, feat_ptr, self.avx2, l32, sh)
                            } else {
                                tile14_dot4::<24, true>(base, feat_ptr, self.avx2, l32, sh)
                            },
                            1 => tile14_dot4::<26, true>(
                                base, feat_ptr, self.avx2, l32, sh,
                            ),
                            _ => tile14_dot4::<35, true>(
                                base, feat_ptr, self.avx2, l32, sh,
                            ),
                        }
                    } else {
                        match ch_t {
                            0 => if red26_large {
                                tile14_dot4::<26, false>(base, feat_ptr, self.avx2, l32, sh)
                            } else {
                                tile14_dot4::<24, false>(base, feat_ptr, self.avx2, l32, sh)
                            },
                            1 => tile14_dot4::<26, false>(
                                base, feat_ptr, self.avx2, l32, sh,
                            ),
                            _ => tile14_dot4::<35, false>(
                                base, feat_ptr, self.avx2, l32, sh,
                            ),
                        }
                    };
                    let left1 = d[0];
                    let own = d[1];
                    let right = d[2];
                    let right2 = d[3];
                    self.flat_tile_pred = own as u8;
                    right_pred_val = right;
                    self.flat_right2_pred = right2 as u8;
                    self.flat_left_pred = left1 as u8;
                } else {
                let wp = unsafe { self.tile14_w.as_ptr().add(slot * TILE14_B_LEN) };
                let dot = if !SMALL {
                    match ch_t {
                        0 => if red26_large {
                            tile14_dot::<26>(wp, feat_ptr, self.avx2)
                        } else {
                            tile14_dot::<24>(wp, feat_ptr, self.avx2)
                        },
                        1 => tile14_dot::<26>(wp, feat_ptr, self.avx2),
                        _ => tile14_dot::<35>(wp, feat_ptr, self.avx2),
                    }
                } else {
                    match ch_t {
                        0 => tile14_dot_legacy::<24>(wp, feat_ptr, self.avx2),
                        1 => tile14_dot_legacy::<24>(wp, feat_ptr, self.avx2),
                        _ => tile14_dot_legacy::<32>(wp, feat_ptr, self.avx2),
                    }
                };
                self.flat_tile_pred =
                    out(l32 + ((dot + (1 << (sh - 1))) >> sh)) as u8;
                if EXT {
                    let own = self.flat_tile_pred as u32;
                    let pred_slot = |ns: usize| -> u32 {
                        let wp = unsafe {
                            self.tile14_w.as_ptr().add(ns * TILE14_B_LEN)
                        };
                        let d = match ch_t {
                            0 => if red26_large {
                                tile14_dot::<26>(wp, feat_ptr, self.avx2)
                            } else {
                                tile14_dot::<24>(wp, feat_ptr, self.avx2)
                            },
                            1 => tile14_dot::<26>(wp, feat_ptr, self.avx2),
                            _ => tile14_dot::<35>(wp, feat_ptr, self.avx2),
                        };
                        out(l32 + ((d + (1 << (sh - 1))) >> sh)) as i32 as u32
                    };
                    let left = if tx > 0 { pred_slot(slot - 3) } else { own };
                    let right = if tx + 1 < ncols {
                        pred_slot(slot + 3)
                    } else {
                        own
                    };
                    let right2 = if tx + 2 < ncols {
                        pred_slot(slot + 6)
                    } else {
                        right
                    };
                    right_pred_val = right as i32;
                    self.flat_right2_pred = right2 as u8;
                    self.flat_left_pred = left as u8;
                }
                }
                self.tile14_cur_t = l32;
                self.tile14_cur_slot = slot;
                if !RGB3 {
                    self.tile14_cur_nf = nfe;
                }
            } else {
                self.flat_tile_pred = l32 as u8;
                right_pred_val = l32;
                self.flat_right2_pred = l32 as u8;
                self.flat_left_pred = l32 as u8;
                if !RGB3 {
                    self.tile14_cur_nf = 0;
                }
            }
        }
        if SMALL && RGB3 {
            let tp = self.flat_tile_pred as i32;
            let md = med_predict(l, u, ul) as i32;
            self.byte_feat = ((tp + md + l32 + u32 - 512) * 2).clamp(-512, 512) as i16;
        }
        if EXT {
            let sc = self.src_cache;
            let fast_raw = (INT || f.shift == 0)
                && (RGB3 || channels == 3)
                && (INT || y >= 2)
                && (FEAT || x + 3 < img.width as usize);
            let rd = |dx: isize, dy: isize, pair: u8| -> i32 {
                if fast_raw {
                    let base = ((y as isize + dy) as usize * img.width as usize
                        + (x as isize + dx) as usize)
                        * 3;
                    unsafe {
                        let ptr = img.samples.as_ptr().add(base);
                        let a = *ptr as i32;
                        let b = *ptr.add(1) as i32;
                        let cc = *ptr.add(2) as i32;
                        match pair {
                            0 => a,
                            1 => (a + b) & 255,
                            _ => (b + cc) & 255,
                        }
                    }
                } else {
                    match pair {
                        0 => getw(dx, dy, 0) as i32,
                        1 => {
                            ((getw(dx, dy, 0)
                                + getw(dx, dy, 1))
                                & 255) as i32
                        }
                        _ => {
                            ((getw(dx, dy, 1)
                                + getw(dx, dy, 2))
                                & 255) as i32
                        }
                    }
                }
            };
            if c == 0 {
                self.flat_raw_up = u as u8;
                self.pd_ctx_a = rd(3, -1, 0) as u32 & 255;
            } else if c == 1 {
                let c0 = pc_cur as i32;
                let ru = (sc.u & 255) as i32;
                self.flat_raw_up = flat_b(ru - c0) as u8;
                self.pd_ctx_a = flat_b(rd(3, -1, 1) - c0) as u32 & 255;
            } else {
                let c0 = pc_cur as i32;
                let bu = ((sc.u >> 16) & 255) as i32;
                self.flat_raw_up = flat_b(bu - c0) as u8;
                self.pd_ctx_a = flat_b(rd(3, -1, 2) - c0) as u32 & 255;
            }
        }
        if SMALL {
            self.left_byte = l as u8;
        }
        let (gs, pst) = if SMALL {
            let gate_ps = (self.flat_tile_pred >> 6) as usize;
            let sel_base = (ch * 4 + gate_state) * 4 + gate_ps;
            self.mix_gate = sel_base * 8;
            ((sel_base >> 2) & 3, sel_base & 3)
        } else {
            (0, 0)
        };
        {
            if SMALL {
                let act_u = act as usize;
                self.sel3_base =
                    (ch * 16 + ((self.left_byte as usize) >> 4)) * 8;
                let md = self.src_cache.med as usize;
                let red_band = (md >> 6) & 3;
                let green_band = (md >> 14) & 3;
                // Reallocate the activity slot on the first and third planes
                // to lower source-median colour bands; keep activity on the
                // middle plane (and any extra planes). Green-first layouts
                // retain the activity slot on flat runs of the first plane.
                let plane_slot = if c == 0 {
                    if GFIRST && l == ll && ll == lll && lll == llll {
                        act_u
                    } else {
                        (md >> 11) & 3
                    }
                } else if c == 2 {
                    (md >> 4) & 3
                } else {
                    act_u
                };
                self.out_fine_base = ((((ch * 4 + green_band) * 4 + plane_slot)
                    * 4
                    + red_band)
                    * 4
                    + pst)
                    * 8;
                // Partition fine output-mixer rows by the two high bits of
                // the source-domain median predictor's third (blue) byte.
                // Coarse warmup rows stay shared across all four partitions.
                self.out_fine_base += ((md >> 22) & 3) * 10240;
                self.out_coarse_base = (ch * 4 + 1) * 512;
            } else {
                let act_u = act as usize;
                let dep0 = (activity == 0) as usize;
                let mut code = act_u * 2 + dep0;
                if c == 2 {
                    if code == 0 && blue_red_only {
                        code = 3;
                    }
                    if code == 1 && blue_eg != 0 {
                        code = 7;
                    }
                }
                if c == 1 && sat_r {
                    // V5 green saturation mixer2 routing: 0->5, 2/3->7.
                    if code == 0 {
                        code = 5;
                    } else if code == 2 || code == 3 {
                        code = 7;
                    }
                }
                let act_sel = code >> 1;
                let dep_sel = code & 1;
                let mut orient_sel = orient as usize;
                if c == 1 && code == 0 && self.flat_blue_route != 0 {
                    orient_sel = if self.flat_blue_route == 1 { 0 } else { 3 };
                }
                if c == 1
                    && (INT || x > 0)
                    && (INT || y > 0)
                    && ((code == 0 && self.flat_blue_route == 0) || code == 3)
                {
                    let sc = &self.src_cache;
                    let flat3 = ((sc.l ^ sc.u) | (sc.l ^ sc.ul)) & 255 == 0;
                    let flat4 = flat3 && (INT || x + 1 < img.width as usize) && (sc.l ^ sc.ur) & 255 == 0;
                    orient_sel = if flat4 { 0 } else if flat3 { 3 } else { 1 + (dgrad <= 0) as usize };
                }
                if c == 1
                    && (INT || x > 0)
                    && (INT || y > 0)
                    && (INT || x + 1 < img.width as usize)
                    && code == 1
                    && !sat_r
                {
                    let du = ur as i32 - l as i32;
                    orient_sel = if green_dd == 0 {
                        0
                    } else if du == 0 {
                        1
                    } else if (du ^ green_dd) < 0 {
                        2
                    } else {
                        3
                    };
                }
                if v7_blue_interior {
                    if code == 0 && best_cost_out == 0 {
                        orient_sel = if left_exact { 0 } else { 3 };
                    }
                    if code == 1 && b7_eg == 0 && b7_er != 0 {
                        orient_sel = 3;
                    }
                    if code == 7 {
                        if b7_er == 0 {
                            orient_sel = 0;
                        } else if b7_er == b7_eg {
                            orient_sel = 3;
                        }
                    }
                    if code == 2 {
                        orient_sel = if best_cost_out == 0 {
                            0
                        } else if best_cost_out == 1 {
                            3
                        } else {
                            1 + (dgrad <= 0) as usize
                        };
                    }
                    if code == 3 {
                        orient_sel = if v13_blue_flat4 {
                            0
                        } else if v13_blue_flat3 {
                            3
                        } else {
                            1 + (dgrad <= 0) as usize
                        };
                    }
                }
                let tp = self.flat_tile_pred as usize;
                let b = left_red_byte!(tp) as usize;
                let tile_q = (b + 2) / 4;
                let sel2_q = if S2 {
                    if all_eq {
                        3
                    } else if dep0 != 0 {
                        4
                    } else if (LGFX && (self.flat_raw_up as usize) >= 128)
                        || (GFIRST && !LGFX && act_u != 0)
                    {
                        5
                    } else {
                        tile_q
                    }
                } else {
                    tile_q
                };
                let raw_l = (self.src_cache.l & 255) as usize;
                let gidx = if raw_l == 0 { 0 } else if raw_l >= 128 { 1 } else { 2 };
                let group = if c == 0 { gidx } else { 2 + c.min(2) };
                self.sel2_base =
                    ((((group * 6 + sel2_q) * 4 + act_sel) * 4
                        + orient_sel)
                        * 2
                        + dep_sel)
                        * 8;
            }
        }
        if RGB3 || self.layout_channels == 3 {
            let raw_r_l = self.src_cache.l & 255;
            let gidx: usize = if raw_r_l == 0 {
                0
            } else if raw_r_l >= 128 {
                1
            } else {
                2
            };
            if SMALL {
                let (om, o2, o3, oo, oc) = if c == 0 {
                    (gidx * 128, gidx * 4096, gidx * 128, gidx * 2048, 0)
                } else {
                    (256, 8192, 256, 4096, 4096)
                };
                self.mix_gate += om;
                if !SMALL {
                    self.sel2_base += o2;
                }
                self.sel3_base += o3;
                self.out_fine_base += oo;
                self.out_coarse_base += oc;
            }
        }
        if !SMALL {
            let raw_all = self.src_cache.l;
            let b0 = (raw_all & 255) as u16;
            let b1 = ((raw_all >> 8) & 255) as u16;
            let b2 = ((raw_all >> 16) & 255) as u16;
            let avg_rg = ((b0 + b1) >> 1) as usize;
            let avg_rb = ((b0 + b2) >> 1) as usize;
            let m3_feat = if LGFX {
                ((self.src_cache.med >> 8) & 255) as usize
            } else if c == 1 {
                avg_rb
            } else {
                avg_rg
            };
            self.sel3_base = left_red_byte!(m3_feat) as usize;
            let raw_l = b0 as usize;
            let gidx = left_red_byte!(raw_l) as usize;
            let grp = c.min(2) * 9 + gidx;
            let res = self.flat_res_pbyte as usize;
            let tile = self.flat_tile_pred as usize;
            let raw_hi = if GFIRST {
                all_eq as usize
            } else {
                ((self.flat_raw_up as usize) >= 192) as usize
            };
            let tile_bin = left_red_byte!(tile) as usize;
            self.mix_gate =
                ((((grp * 16 + (res >> 4)) * 9 + tile_bin) << 1) | raw_hi);
        }
        if !SMALL {
            self.flat_up_pred = u as u8;
        }
        // Causal per-channel 4-tap LMS error-feedback predictor over the tile
        // predictor's residuals. Small profile feeds it into an unused RM map
        // lane; large profile uses it only in green/blue confidence features.
        if SMALL || (EXT && c != 0) {
            if self.ap_y != y {
                if self.ap_y == usize::MAX {
                    self.ap_y = y;
                } else {
                    std::mem::swap(&mut self.ap_err_prev, &mut self.ap_err_cur);
                    self.ap_err_cur.fill(0);
                    self.ap_y = y;
                }
            }
            let lanes = if RGB3 { 3usize } else { self.layout_channels.max(1) as usize };
            let idx = (x + 2) * lanes + c;
            let curp = self.ap_err_cur.as_ptr();
            let prevp = self.ap_err_prev.as_ptr();
            let feats = unsafe {
                [
                    *curp.offset(idx as isize - lanes as isize) as i32,
                    *prevp.add(idx) as i32,
                    *prevp.offset(idx as isize - lanes as isize) as i32,
                    *prevp.offset(idx as isize + lanes as isize) as i32,
                ]
            };
            let chi = c.min(3);
            self.ap_feat = feats;
            let corr = {
                #[cfg(target_arch = "aarch64")]
                unsafe {
                    use std::arch::aarch64::*;
                    let f0 = vld1q_s32(feats.as_ptr());
                    let w0 = vld1q_s32(self.ap_w[chi].as_ptr());
                    vaddvq_s32(vmulq_s32(w0, f0))
                }
                #[cfg(not(target_arch = "aarch64"))]
                {
                    let w = self.ap_w[chi];
                    let mut acc = 0i32;
                    for i in 0..4usize {
                        acc += w[i] * feats[i];
                    }
                    acc
                }
            };
            let basep = self.flat_tile_pred as i32;
            let pred = out(basep + (corr >> 16)) as u8;
            self.adapt_pred = pred;
            self.ap_idx = idx;
            self.ap_c = chi as u8;
            if SMALL {
                self.pred_bytes[3] = pred;
            }
        }
        if SMALL {
            if C == 2 && INT && FEAT {
                let pred_bytes_local = [
                    p0 as u8,
                    p1 as u8,
                    p2_value as u8,
                    self.pred_bytes[3],
                    p4_value as u8,
                ];
                let pred_bytes = pred_bytes_local.as_ptr();
                self.flat_rm_begin_byte_small::<C, SMALL, RGB3, INT>(
                    x, y, c, pred_bytes,
                );
            } else {
                let pred_bytes = self.pred_bytes.as_ptr();
                self.flat_rm_begin_byte_small::<C, SMALL, RGB3, INT>(
                    x, y, c, pred_bytes,
                );
            }
        } else {
            self.flat_rm_begin_byte::<C, SMALL, EXT, RGB3, INT>(x, y, c);
        }
        if SMALL {
            self.dense_hashes[4] = h13;
        } else {
            self.dense_hashes[1] = h4;
            self.dense_hashes[2] = h5;
            self.dense_hashes[3] = h7;
            self.dense_hashes[4] = h8;
            self.dense_hashes[5] = h13;
        }
        if !SMALL {
            self.flat_res_pbyte = if EXT {
                right_pred_val as u8
            } else {
                self.flat_tile_pred
            };
            let tq = (self.flat_tile_pred >> 1) as usize;
            self.flat_out_q = if GFIRST {
                let tp = self.flat_tile_pred as usize;
                let md = self.src_cache.med as usize;
                let p = if all_eq {
                    1usize
                } else if activity == 0 {
                    2
                } else if activity <= 11 {
                    3
                } else if activity <= 31 {
                    4
                } else {
                    5
                };
                if p == 1 {
                    (((tp >> 3) << 2)
                        | ((((md >> 15) & 1) << 1) | ((md >> 23) & 1))) as u8
                } else if p == 2 {
                    tq as u8
                } else {
                    (((tp >> 3) << 2) | ((md >> 22) & 3)) as u8
                }
            } else if !RGB3 && C == 0 {
                (((self.flat_tile_pred >> 3) as usize) << 2 | (plateau as usize)) as u8
            } else if RGB3 && S2 {
                (((self.flat_tile_pred >> 2) as usize) << 1 | ((plateau >= 3) as usize)) as u8
            } else {
                tq as u8
            };
            if !EXT {
                self.flat_act = (act == 0) as u8;
            }
        }
        if !RGB3 {
            self.prefix = 1;
            self.bitpos = 0;
        }
    }

    /// Lightweight start for a byte whose eight bits are fully recovered by
    /// the joint-plateau shortcut. Only the match-model byte boundary is
    /// advanced; the next ordinary start_byte recomputes all prediction state.
    #[inline]
    pub fn start_bypass_byte(&mut self, x: usize, y: usize, c: usize) {
        self.cur_x = x as u32;
        self.cur_c = c as u8;
    }

    /// Synchronise per-row model state for a row that may begin part-way
    /// through the raster after exact region modes skipped earlier pixels.
    #[inline]
    pub fn begin_region_row(&mut self, y: usize) {
        if self.small28 {
            self.tile14_begin_row::<true>(y);
        } else {
            self.tile14_begin_row::<false>(y);
        }
        if !self.flat_rm_err_cur.is_empty() {
            while self.flat_rm_err_y != y {
                if self.flat_rm_err_y != usize::MAX {
                    std::mem::swap(&mut self.flat_rm_err_prev2, &mut self.flat_rm_err_prev);
                    std::mem::swap(&mut self.flat_rm_err_prev, &mut self.flat_rm_err_cur);
                    self.flat_rm_err_y += 1;
                } else {
                    self.flat_rm_err_y = y;
                }
                self.flat_rm_err_cur.fill(0);
            }
        }
    }

    /// Lightweight start for a bypassed red byte: preserve the match-model
    /// byte boundary and the source-domain cache required by the following
    /// green/blue bytes of the same pixel.
    #[inline]
    pub fn start_bypass_red_byte(&mut self, img: &ImageData, x: usize, y: usize, c: usize) {
        self.cur_x = x as u32;
        self.cur_c = c as u8;
        let f = Frame::new(img);
        let xi = x as isize;
        let yi = y as isize;
        let interior =
            f.shift == 0 && x >= 4 && y >= 4 && x + 2 < img.width as usize;
        let l = if x > 0 {
            if interior {
                f.get_window(xi - 1, yi, c, true)
            } else {
                f.get(xi - 1, yi, c)
            }
        } else {
            0
        };
        self.fill_source_cache::<false, false>(&f, x, y, interior, l);
    }

    /// Prepare to code one byte of the sample at (x, y, channel `c`).
    /// `aux` is 0 for 8 bit images / the high byte of 16 bit images, and
    /// `2*high_byte + 1` for the low byte of a 16 bit sample.
    #[inline]
    pub fn start_byte(&mut self, img: &ImageData, x: usize, y: usize, c: usize, aux: u32) {
        self.start_byte_flat_full_c_dispatch(img, x, y, c, aux);
    }

    /// Non-prefix partial-RGB RGBA region maps can skip a source channel while
    /// coding a later channel, desynchronising per-channel feature rows during
    /// prediction. Route only green/blue through a baseline feature generation
    /// instantiation so normal and suffix-mask streams keep the branch-free
    /// reuse path.
    pub(crate) fn start_byte_partial_channel(
        &mut self,
        img: &ImageData,
        x: usize,
        y: usize,
        c: usize,
        aux: u32,
    ) {
        if self.small28 || self.use_ext || img.bits > 8 || (c != 1 && c != 2) {
            self.start_byte(img, x, y, c, aux);
            return;
        }
        let interior = x >= 5 && y >= 4 && x + 2 < img.width as usize;
        if interior {
            if x + 9 < img.width as usize {
                if c == 1 {
                    self.start_byte_flat_top5_impl::<1, false, false, true, true, false, false, false, false, false, true>(
                        img, x, y, 1, aux,
                    )
                } else {
                    self.start_byte_flat_top5_impl::<2, false, false, true, true, false, false, false, false, false, true>(
                        img, x, y, 2, aux,
                    )
                }
            } else if c == 1 {
                self.start_byte_flat_top5_impl::<1, false, false, true, false, false, false, false, false, false, true>(
                    img, x, y, 1, aux,
                )
            } else {
                self.start_byte_flat_top5_impl::<2, false, false, true, false, false, false, false, false, false, true>(
                    img, x, y, 2, aux,
                )
            }
        } else if c == 1 {
            self.start_byte_flat_top5_impl::<1, false, false, false, false, false, false, false, false, false, true>(
                img, x, y, 1, aux,
            )
        } else {
            self.start_byte_flat_top5_impl::<2, false, false, false, false, false, false, false, false, false, true>(
                img, x, y, 2, aux,
            )
        }
    }
    #[inline(always)]
    fn stretch_p(&self, p: i32) -> i32 {
        debug_assert!((0..4096).contains(&p));
        // SAFETY: callers pass a 12-bit probability from a probability table.
        unsafe { *self.stretch_tbl.get_unchecked(p as usize) as i32 }
    }

    #[inline(always)]
    fn prefetch_flat_next<
        const SMALL: bool,
        const EXTRA: bool,
        const EXT: bool,
    >(
        &self,
        bitpos: u32,
        pb: u8,
        ptrs: &FlatTablePtrs,
    ) {
        let pb = pb as u32;
        let ps = unsafe { *self.salts.get_unchecked(pb as usize) } as u32;
        unsafe {
            let ct = ptrs.ct.as_ptr();
            if SMALL {
                let idx0 = ((ptrs.direct_base | (pb << 8)) as usize) & ptrs.mask0 as usize;
                crate::tables::prefetch_l1_ptr_nomem(
                    (*ct.add(0) as *const u16).add(idx0) as *const u32,
                );
                macro_rules! pf_c {
                    ($a:expr) => {{
                        let idx = (*self.dense_hashes.get_unchecked($a) ^ ps) as usize;
                        crate::tables::prefetch_l1_ptr_nomem(
                            (*ct.add($a) as *const u16).add(idx) as *const u32,
                        );
                    }};
                }
                pf_c!(4);
            } else {
                macro_rules! pf_c {
                    ($a:expr) => {{
                        let idx = (*self.dense_hashes.get_unchecked($a) ^ ps) as usize;
                        crate::tables::prefetch_l1_ptr_nomem(
                            (*ct.add($a) as *const u16).add(idx) as *const u32,
                        );
                    }};
                }
                pf_c!(1);
                pf_c!(2);
                pf_c!(3);
                pf_c!(4);
                pf_c!(5);
            }
            if SMALL && bitpos >= 4 {
                macro_rules! pf_e {
                    ($e:expr) => {{
                        let idx = (*self.flat_ext_hashes.get_unchecked($e) ^ ps) as usize;
                        crate::tables::prefetch_l1_ptr_nomem(
                            (*ptrs.ext.get_unchecked($e) as *const u16).add(idx)
                                as *const u32,
                        );
                    }};
                }
                pf_e!(0);
                pf_e!(1);
                pf_e!(2);
            }
            if EXTRA {
                if SMALL {
                    let idx = (ptrs.extra_hash1 ^ ps) as usize;
                    crate::tables::prefetch_l1_ptr_nomem(
                        (*ptrs.extra.get_unchecked(0) as *const u16).add(idx)
                            as *const u32,
                    );
                } else {
                    let idx = (ptrs.extra_hash2 ^ ps) as usize;
                    crate::tables::prefetch_l1_ptr_nomem(
                        (*ptrs.extra.get_unchecked(2) as *const u16).add(idx)
                            as *const u32,
                    );
                }
            }
        }
    }

    #[inline(always)]
    fn prefetch_flat_group<const SMALL: bool, const EXTRA: bool, const EXT: bool>(
        &self,
        ps: u32,
        ptrs: &FlatTablePtrs,
    ) {
        unsafe {
            let ct = ptrs.ct.as_ptr();
            macro_rules! pfg {
                ($p:expr, $h:expr) => {{
                    let base = $p as *const u16;
                    crate::tables::prefetch_l1_ptr_nomem(
                        base.add(($h ^ ps) as usize) as *const u32,
                    );
                }};
            }
            if SMALL {
                pfg!(*ct.add(4), *self.dense_hashes.get_unchecked(4));
            } else {
                pfg!(*ct.add(1), *self.dense_hashes.get_unchecked(1));
                pfg!(*ct.add(2), *self.dense_hashes.get_unchecked(2));
                pfg!(*ct.add(3), *self.dense_hashes.get_unchecked(3));
                pfg!(*ct.add(4), *self.dense_hashes.get_unchecked(4));
                pfg!(*ct.add(5), *self.dense_hashes.get_unchecked(5));
            }
            if SMALL {
                pfg!(*ptrs.ext.get_unchecked(0), *self.flat_ext_hashes.get_unchecked(0));
                pfg!(*ptrs.ext.get_unchecked(1), *self.flat_ext_hashes.get_unchecked(1));
                pfg!(*ptrs.ext.get_unchecked(2), *self.flat_ext_hashes.get_unchecked(2));
            }
            if EXTRA {
                if SMALL {
                    pfg!(*ptrs.extra.get_unchecked(0), ptrs.extra_hash1);
                } else {
                    pfg!(*ptrs.extra.get_unchecked(2), ptrs.extra_hash2);
                }
            }
        }
        let _ = EXT;
    }

    #[inline(always)]
    fn prefetch_flat_byte<const SMALL: bool, const EXTRA: bool, const EXT: bool>(
        &self,
        byte: u8,
        ptrs: &FlatTablePtrs,
    ) {
        let r = (byte >> 3) as u32;
        if r < 28 {
            if SMALL {
                unsafe {
                    let mut prefix = 1u32;
                    let base0 = *ptrs.ct.as_ptr().add(0) as *const u16;
                    let m0 = ptrs.mask0;
                    let b0 = ptrs.direct_base;
                    for k in 0..7usize {
                        let bit = ((byte >> (7 - k)) & 1) as u32;
                        prefix = (prefix << 1) | bit;
                        // The probe prefixes below stay in 1..=255.
                        let pb = prefix;
                        let idx = ((b0 | (pb << 8)) & m0) as usize;
                        crate::tables::prefetch_l1_ptr_nomem(
                            base0.add(idx) as *const u32,
                        );
                    }
                }
            }
            let group = 1 + (r >> 2);
            self.prefetch_flat_group::<SMALL, EXTRA, EXT>(group << 5, ptrs);
        } else {
            self.prefetch_flat_byte_all::<SMALL, EXTRA, EXT>(byte, ptrs);
        }
    }

    #[inline(always)]
    fn prefetch_flat_byte_all<const SMALL: bool, const EXTRA: bool, const EXT: bool>(
        &self,
        byte: u8,
        ptrs: &FlatTablePtrs,
    ) {
        let mut prefix = 1u32;
        let mut k = 0u32;
        while k < 7 {
            let bit = ((byte >> (7 - k)) & 1) as u32;
            prefix = (prefix << 1) | bit;
            self.prefetch_flat_next::<SMALL, EXTRA, EXT>(
                k + 1,
                prefix as u8,
                ptrs,
            );
            k += 1;
        }
    }

    #[inline(always)]
    fn predict_flat_top5<'a,
        const SMALL: bool,
        const EXTRA: bool,
        const BP: usize,
        const EXT: bool,
        const FUSED: bool,
        const CACHED: bool,
        const AVX: bool,
        const CACHE_RM: bool,
        const FUSE_MIX: bool,
    >(
        &mut self,
        enc_bit: u32,
        prefix: u32,
        next_prefix: u32,
        tblp: *const i16,
        tbl: &'static [i16; 4097],
        squash_in: &'static [i16; 4096],
        res_pbyte: u8,
        res_bin: &'static [u8; 512],
        res_base: usize,
        res_slots: *mut u32,
        res_upd: *const u32,
        pd_base: usize,
        ch_shift: usize,
        left_hi: usize,
        tile_q: usize,
        sel2_base: usize,
        state: &mut FlatBitState,
        ptrs: &FlatTablePtrs,
        mix_cache: &mut FlatMixerCache,
        rm_cache: &mut FlatRmCache,
        sched: &'static [u8; 16],
        dec: Option<&'a mut crate::arith::Decoder<'_>>,
    ) -> i32 {
        let bitpos = if BP < 8 { BP as u32 } else { self.bitpos };
        let flat_act0 = self.flat_act;
        let ext = EXT;
        let tblp = tblp;
        let tbl = tbl;
        if CACHED {
            if bitpos == 3 && prefix >= 8 && prefix < 15 {
                let group = 1 + (prefix - 8);
                let pred_group = 1 + ((self.flat_tile_pred >> 5) as u32);
                if group != pred_group {
                    self.prefetch_flat_group::<SMALL, EXTRA, EXT>(group << 5, ptrs);
                }
            }
        }
        let prefix_byte = prefix & 255;
        let mut res_idx_cur = 0usize;
        let mut res_raw_cur = 0u32;
        let mut pd_idx_cur = 0usize;
        let mut ext_logits = [0i32; 3];
        macro_rules! st {
            ($p:expr) => {
                unsafe { *tbl.get_unchecked($p as usize) as i32 }
            };
        }
        {
            unsafe {
                let p0 = *ptrs.ct.get_unchecked(0);
                let idx0 = *state.idx.get_unchecked(0) as usize;
                let raw0 = *p0.add(idx0);
                let slot0 = if SMALL || CACHED { (raw0 & 0x0fff) as usize } else { raw0 as usize };
                let in0 = *tblp.add(slot0) as i32;
                if SMALL {
                    let idx = *state.idx.get_unchecked(4) as usize;
                    let p = *ptrs.ct.get_unchecked(4);
                    let raw = *p.add(idx);
                    let slot = if SMALL { (raw & 0x0fff) as usize } else { raw as usize };
                    let in1 = *tblp.add(slot) as i32;
                    #[cfg(target_arch = "aarch64")]
                    store_pair_w!(self.inputs.as_ptr(), "0", in0 as u32, in1 as u32);
                    #[cfg(not(target_arch = "aarch64"))]
                    {
                        *self.inputs.get_unchecked_mut(0) = in0;
                        *self.inputs.get_unchecked_mut(1) = in1;
                    }
                } else {
                    macro_rules! ct_lane_val {
                        ($a:expr) => {{
                            let idx = *state.idx.get_unchecked($a) as usize;
                            let p = *ptrs.ct.get_unchecked($a);
                            let raw = *p.add(idx);
                            let slot = if SMALL || CACHED { (raw & 0x0fff) as usize } else { raw as usize };
                            *tblp.add(slot) as i32
                        }};
                    }
                    let in1 = ct_lane_val!(1);
                    let in2 = ct_lane_val!(2);
                    let in3 = ct_lane_val!(3);
                    let in4 = ct_lane_val!(4);
                    let in5 = ct_lane_val!(5);
                    #[cfg(target_arch = "aarch64")]
                    {
                        let inp = self.inputs.as_mut_ptr();
                        store_pair_w!(inp, "0", in0 as u32, in1 as u32);
                        store_pair_w!(inp, "8", in2 as u32, in3 as u32);
                        store_pair_w!(inp, "16", in4 as u32, in5 as u32);
                    }
                    #[cfg(not(target_arch = "aarch64"))]
                    {
                        let inp = self.inputs.as_mut_ptr();
                        *inp.add(0) = in0;
                        *inp.add(1) = in1;
                        *inp.add(2) = in2;
                        *inp.add(3) = in3;
                        *inp.add(4) = in4;
                        *inp.add(5) = in5;
                    }
                }
            }
        }
        if SMALL && bitpos >= 4 {
            unsafe {
                macro_rules! ext_lane_get {
                    ($e:expr) => {{
                        let idx = *state.ext_idx.get_unchecked($e) as usize;
                        let p = *ptrs.ext.get_unchecked($e);
                        let raw = *p.add(idx);
                        let slot = if SMALL { (raw & 0x0fff) as usize } else { raw as usize };
                        ext_logits[$e] = *tblp.add(slot) as i32;
                    }};
                }
                ext_lane_get!(0);
                ext_lane_get!(1);
                ext_lane_get!(2);
            }
        }
        let prefix_low = prefix ^ (1u32 << bitpos);
        let shift = 8 - bitpos;
        let res_half = 1i32 << (shift - 1);
        let res_mid = ((prefix_low << shift) as i32) + res_half;
        let bias_pos = if SMALL { 5usize } else { 7usize };
        let res_pos = bias_pos + 1;
        let rm_base = bias_pos + 2;
        if !SMALL && (!CACHED || !cfg!(target_arch = "aarch64")) {
            let pbyte = res_pbyte as i32;
            let delta_idx = (res_mid + 255 - pbyte) as usize;
            let bin = unsafe { *res_bin.get_unchecked(delta_idx) as usize };
            // RGBA/RGB allow c <= 3, transfer_act <= 3 and bin <= 31, so
            // the disjoint bit fields always fit in 4096 slots.
            let idx = if CACHED {
                ((bitpos as usize) << 7) | bin
            } else {
                res_base | ((bitpos as usize) << 7) | bin
            };
            let raw = unsafe {
                let s = *res_slots.add(idx);
                res_raw_cur = s;
                let p16 = s & 0xffff;
                ((p16 + 8) >> 4) as usize
            };
            res_idx_cur = idx;
            if !FUSED && !CACHED {
                self.flat_res_idx = idx;
            }
            unsafe {
                *self.inputs.get_unchecked_mut(res_pos) =
                    *tbl.get_unchecked(raw) as i32;
            }
        }
        #[cfg(target_arch = "aarch64")]
        let mut deferred_p6 = 0i32;
        #[cfg(target_arch = "aarch64")]
        let (mut upper_lo, mut upper_hi) = unsafe {
            use std::arch::aarch64::*;
            (vdupq_n_u16(0), vdupq_n_u16(0))
        };
        {
            let half = res_half as usize;
            let mid = res_mid;
            let avx_rm = AVX;
            let _ = avx_rm;
            let cached_rm = avx_rm
                && (FUSED || CACHED)
                && BP < 8
                && (SMALL || ext);
            let _ = cached_rm;
            let rm_maps = if SMALL { 6usize } else { 8usize };
            unsafe {
                let rm_base_l = self as *const Self as *const usize;
                let preds_p = self.flat_rm_preds.as_ptr();
                let preds8_p = self.flat_rm_preds8.as_ptr();
                #[cfg(not(target_arch = "aarch64"))]
                let upper_p = if CACHED {
                    rm_cache.upper.as_mut_ptr()
                } else {
                    self.flat_rm_upper.as_mut_ptr()
                };
                macro_rules! rm_upper_put_small {
                    ($a:expr, $v:expr) => {{
                        let v = $v;
                        use std::arch::aarch64::*;
                        match $a {
                            0 => upper_lo = vsetq_lane_u16::<0>(v, upper_lo),
                            1 => upper_lo = vsetq_lane_u16::<1>(v, upper_lo),
                            2 => upper_lo = vsetq_lane_u16::<2>(v, upper_lo),
                            3 => upper_lo = vsetq_lane_u16::<3>(v, upper_lo),
                            4 => upper_lo = vsetq_lane_u16::<4>(v, upper_lo),
                            5 => upper_lo = vsetq_lane_u16::<5>(v, upper_lo),
                            6 => upper_lo = vsetq_lane_u16::<6>(v, upper_lo),
                            7 => upper_lo = vsetq_lane_u16::<7>(v, upper_lo),
                            8 => upper_hi = vsetq_lane_u16::<0>(v, upper_hi),
                            9 => upper_hi = vsetq_lane_u16::<1>(v, upper_hi),
                            10 => upper_hi = vsetq_lane_u16::<2>(v, upper_hi),
                            _ => upper_hi = vsetq_lane_u16::<3>(v, upper_hi),
                        }
                    }};
                }
                macro_rules! rm_upper_lane {
                    ($a:expr) => {{
                        let pbyte = if SMALL {
                            *preds_p.add($a)
                        } else {
                            *preds8_p.add($a) as i32
                        };
                        let start = ((mid - pbyte) as usize) & 255;
                        let row = *rm_base_l.add(32 + $a) as *const u16;
                        let end = start + half;
                        let s = *row.add(start) as u32;
                        let upper = if end < 256 {
                            s.wrapping_sub(*row.add(end) as u32) & 0xffff
                        } else {
                            s.wrapping_add(
                                (*row).wrapping_add(*row.add(FLAT_RM_BASE_OFF)) as u32,
                            )
                                .wrapping_sub(*row.add(end - 256) as u32)
                                & 0xffff
                        };
                        *upper_p.add($a) = upper as u16;
                    }};
                }
                #[cfg(not(target_arch = "aarch64"))]
                macro_rules! rm_upper_lane_at {
                    ($put:expr, $row_a:expr, $pred_a:expr) => {{
                        let pbyte = *preds8_p.add($pred_a) as i32;
                        let start = ((mid - pbyte) as usize) & 255;
                        let row = *rm_base_l.add(32 + $row_a) as *const u16;
                        let end = start + half;
                        let s = *row.add(start) as u32;
                        let upper = if end < 256 {
                            s.wrapping_sub(*row.add(end) as u32) & 0xffff
                        } else {
                            s.wrapping_add(
                                (*row).wrapping_add(*row.add(FLAT_RM_BASE_OFF)) as u32,
                            )
                                .wrapping_sub(*row.add(end - 256) as u32)
                                & 0xffff
                        };
                        *upper_p.add($put) = upper as u16;
                    }};
                }
                // Derive all RM quantiser start indices with NEON subtract/mask
                // and feed the scalar per-map row loads.
                macro_rules! rm_upper_from_start {
                    ($a:expr, $start:expr) => {{
                        let start = $start;
                        let row = *rm_base_l.add(32 + $a) as *const u16;
                        let end = start + half;
                        let s = *row.add(start);
                        let e = *row.add(end & 255);
                        let mut upper = s.wrapping_sub(e);
                        #[cfg(not(target_arch = "aarch64"))]
                        if end >= 256 {
                            upper = upper.wrapping_add(
                                (*row).wrapping_add(*row.add(FLAT_RM_BASE_OFF)),
                            );
                        }
                        #[cfg(target_arch = "aarch64")]
                        if CACHE_RM && !SMALL && !EXT && BP >= 8 {
                            use std::arch::aarch64::*;
                            let total = vgetq_lane_u16::<$a>(rm_cache.r0v_lo);
                            let mask = ((end >= 256) as u16).wrapping_neg();
                            upper = upper.wrapping_add(total & mask);
                        } else if BP >= 8 && end >= 256 {
                            upper = upper.wrapping_add(
                                (*row).wrapping_add(*row.add(FLAT_RM_BASE_OFF)),
                            );
                        }
                        rm_upper_put_small!($a, upper);
                    }};
                }
                macro_rules! rm_upper_from_start_lane {
                    ($put:expr, $row_a:expr, $start:expr) => {{
                        let start = $start;
                        let row = *rm_base_l.add(32 + $row_a) as *const u16;
                        let end = start + half;
                        let s = *row.add(start);
                        let e = *row.add(end & 255);
                        let mut upper = s.wrapping_sub(e);
                        #[cfg(not(target_arch = "aarch64"))]
                        if end >= 256 {
                            upper = upper.wrapping_add(
                                (*row).wrapping_add(*row.add(FLAT_RM_BASE_OFF)),
                            );
                        }
                        #[cfg(target_arch = "aarch64")]
                        if BP >= 8 && end >= 256 {
                            upper = upper.wrapping_add(
                                (*row).wrapping_add(*row.add(FLAT_RM_BASE_OFF)),
                            );
                        }
                        rm_upper_put_small!($put, upper);
                    }};
                }
                #[cfg(target_arch = "aarch64")]
                macro_rules! rm_apply_r0_large {
                    ($starts:expr) => {{
                        if BP < 8 {
                            use std::arch::aarch64::*;
                            let starts = $starts;
                            let thr = vdupq_n_u16((256usize - half) as u16);
                            let mlo = vcgeq_u16(vmovl_u8(vget_low_u8(starts)), thr);
                            let mhi = vcgeq_u16(vmovl_u8(vget_high_u8(starts)), thr);
                            upper_lo =
                                vaddq_u16(upper_lo, vandq_u16(rm_cache.r0v_lo, mlo));
                            upper_hi =
                                vaddq_u16(upper_hi, vandq_u16(rm_cache.r0v_hi, mhi));
                        }
                    }};
                }
                #[cfg(target_arch = "aarch64")]
                macro_rules! rm_apply_r0_small {
                    ($starts16:expr) => {{
                        if BP < 8 {
                            use std::arch::aarch64::*;
                            let thr = vdupq_n_u16((256usize - half) as u16);
                            let m = vcgeq_u16($starts16, thr);
                            upper_lo =
                                vaddq_u16(upper_lo, vandq_u16(rm_cache.r0v_lo, m));
                        }
                    }};
                }
                if SMALL && BP < 8 && (FUSED || CACHED) {
                    #[cfg(target_arch = "aarch64")]
                    {
                        use std::arch::aarch64::*;
                        let lv;
                        let rv;
                        if BP == 0 {
                            let preds_v0 = vld1q_u32(preds_p as *const u32);
                            let preds_v1 = vld1q_u32(preds_p.add(4) as *const u32);
                            let preds_lo =
                                vcombine_u16(vmovn_u32(preds_v0), vmovn_u32(preds_v1));
                            let v128 = vdupq_n_u16(128);
                            let vzero = vdupq_n_u16(0);
                            let s_lo = vsubq_u16(v128, preds_lo);
                            let idx_lo = vreinterpretq_u8_u16(s_lo);
                            let mut la = vdupq_n_u16(0);
                            let mut ra = vdupq_n_u16(0);
                            macro_rules! load_map {
                                ($lane:literal, $b_lane:literal, $row:expr) => {{
                                    let idx = vgetq_lane_u8::<$b_lane>(idx_lo) as usize;
                                    let row = $row;
                                    la = vld1q_lane_u16::<$lane>(row.add(idx), la);
                                    ra = vld1q_lane_u16::<$lane>(
                                        row.add(idx ^ 128),
                                        ra,
                                    );
                                }};
                            }
                            let (rp0, rp1) = load_row_pair!(rm_base_l, "256");
                            let rp2 = *rm_base_l.add(34) as *const u16;
                            let rp3 = *rm_base_l.add(35) as *const u16;
                            let (rp4, rp5) = load_row_pair!(rm_base_l, "288");
                            load_map!(0, 0, rp0);
                            load_map!(1, 2, rp1);
                            load_map!(2, 4, rp2);
                            load_map!(3, 6, rp3);
                            load_map!(4, 8, rp4);
                            load_map!(5, 10, rp5);
                            let r0_lo = rm_cache.r0v_lo;
                            let neg_lo = vcltzq_s16(vreinterpretq_s16_u16(s_lo));
                            let zero_lo = vceqq_u16(preds_lo, vzero);
                            rm_cache.s = vreinterpretq_s16_u16(s_lo);
                            lv = vaddq_u16(la, vandq_u16(r0_lo, neg_lo));
                            rv = vsubq_u16(ra, vandq_u16(r0_lo, zero_lo));
                            rm_cache.l = lv;
                            rm_cache.r = rv;
                            rm_cache.r0 = r0_lo;
                        } else {
                            lv = rm_cache.l;
                            rv = rm_cache.r;
                        }
                        upper_lo = vsubq_u16(lv, rv);
                        if FUSED && BP < 7 {
                            flat_rm_small_advance(
                                rm_cache,
                                rm_base_l,
                                enc_bit,
                                64u16 >> BP,
                            );
                        }
                    }
                    #[cfg(not(target_arch = "aarch64"))]
                    if !avx_rm {
                        rm_upper_lane!(0);
                        rm_upper_lane!(1);
                        rm_upper_lane!(2);
                        rm_upper_lane!(3);
                        rm_upper_lane!(4);
                        rm_upper_lane!(5);
                    }
                } else if SMALL {
                    #[cfg(target_arch = "aarch64")]
                    {
                        use std::arch::aarch64::*;
                        let midv = vdupq_n_u32(mid as u32);
                        let maskv = vdupq_n_u32(255);
                        let pp = preds_p as *const u32;
                        let p0 = vandq_u32(vsubq_u32(midv, if FUSED || CACHED { rm_cache.preds[0] } else { vld1q_u32(pp) }), maskv);
                        let p1 = vandq_u32(vsubq_u32(midv, if FUSED || CACHED { rm_cache.preds[1] } else { vld1q_u32(pp.add(4)) }), maskv);
                        rm_upper_from_start!(0, vgetq_lane_u32::<0>(p0) as usize);
                        rm_upper_from_start!(1, vgetq_lane_u32::<1>(p0) as usize);
                        rm_upper_from_start!(2, vgetq_lane_u32::<2>(p0) as usize);
                        rm_upper_from_start!(3, vgetq_lane_u32::<3>(p0) as usize);
                        rm_upper_from_start!(4, vgetq_lane_u32::<0>(p1) as usize);
                        rm_upper_from_start!(5, vgetq_lane_u32::<1>(p1) as usize);
                        let s16 = vcombine_u16(vmovn_u32(p0), vmovn_u32(p1));
                        rm_apply_r0_small!(s16);
                    }
                    #[cfg(not(target_arch = "aarch64"))]
                    if !avx_rm {
                        rm_upper_lane!(0);
                        rm_upper_lane!(1);
                        rm_upper_lane!(2);
                        rm_upper_lane!(3);
                        rm_upper_lane!(4);
                        rm_upper_lane!(5);
                    }
                } else if ext && BP < 8 && (FUSED || CACHED) {
                    #[cfg(target_arch = "aarch64")]
                    {
                        use std::arch::aarch64::*;
                        if BP == 0 {
                            let preds_v = vld1q_u8(preds8_p);
                            let v128 = vdupq_n_u16(128);
                            let vzero = vdupq_n_u16(0);
                            let preds_lo = vmovl_u8(vget_low_u8(preds_v));
                            let s_lo = vsubq_u16(v128, preds_lo);
                            let idx_lo = vreinterpretq_u8_u16(s_lo);
                            let mut la = vdupq_n_u16(0);
                            let mut ra = vdupq_n_u16(0);
                            macro_rules! load_map {
                                ($la_v:ident, $ra_v:ident, $idx_v:ident, $lane:literal, $b_lane:literal, $row:expr) => {{
                                    let idx =
                                        vgetq_lane_u8::<$b_lane>($idx_v) as usize;
                                    let row = $row;
                                    $la_v = vld1q_lane_u16::<$lane>(row.add(idx), $la_v);
                                    $ra_v = vld1q_lane_u16::<$lane>(row.add(idx ^ 128), $ra_v);
                                }};
                            }
                            let (rp0, rp1) = load_row_pair!(rm_base_l, "256");
                            let (rp2, rp3) = load_row_pair!(rm_base_l, "272");
                            let (rp4, rp5) = load_row_pair!(rm_base_l, "288");
                            let (rp_m9, rp_m7) = load_row_pair!(rm_base_l, "312");
                            load_map!(la, ra, idx_lo, 0, 0, rp0);
                            load_map!(la, ra, idx_lo, 1, 2, rp1);
                            load_map!(la, ra, idx_lo, 2, 4, rp2);
                            load_map!(la, ra, idx_lo, 3, 6, rp3);
                            load_map!(la, ra, idx_lo, 4, 8, rp4);
                            load_map!(la, ra, idx_lo, 5, 10, rp5);
                            // Lane 6 carries map 9 (left2); map 7 stays in
                            // lane 7, so the whole RM state fits upper_lo.
                            load_map!(la, ra, idx_lo, 6, 12, rp_m9);
                            load_map!(la, ra, idx_lo, 7, 14, rp_m7);
                            let r0_lo = rm_cache.r0v_lo;
                            let neg_lo = vcltzq_s16(vreinterpretq_s16_u16(s_lo));
                            let zero_lo = vceqq_u16(preds_lo, vzero);
                            rm_cache.s = vreinterpretq_s16_u16(s_lo);
                            rm_cache.l = vaddq_u16(la, vandq_u16(r0_lo, neg_lo));
                            rm_cache.r = vsubq_u16(ra, vandq_u16(r0_lo, zero_lo));
                            rm_cache.r0 = r0_lo;
                            upper_lo = vsubq_u16(rm_cache.l, rm_cache.r);
                        } else {
                            upper_lo = vsubq_u16(rm_cache.l, rm_cache.r);
                        }
                        if FUSED && BP < 7 {
                            flat_rm_large_advance(
                                rm_cache,
                                rm_base_l,
                                enc_bit,
                                64u16 >> BP,
                            );
                        }
                    }
                    #[cfg(not(target_arch = "aarch64"))]
                    if !avx_rm {
                        rm_upper_lane!(0);
                        rm_upper_lane!(1);
                        rm_upper_lane!(2);
                        rm_upper_lane!(3);
                        rm_upper_lane!(4);
                        rm_upper_lane!(5);
                        rm_upper_lane_at!(6, 7, 6);
                        rm_upper_lane_at!(7, 8, 7);
                    }
                } else if ext {
                    #[cfg(target_arch = "aarch64")]
                    {
                        use std::arch::aarch64::*;
                        let pv = vld1q_u8(self.flat_rm_preds8.as_ptr());
                        let starts = vsubq_u8(vdupq_n_u8(mid as u8), pv);
                        rm_upper_from_start!(0, vgetq_lane_u8::<0>(starts) as usize);
                        rm_upper_from_start!(1, vgetq_lane_u8::<1>(starts) as usize);
                        rm_upper_from_start!(2, vgetq_lane_u8::<2>(starts) as usize);
                        rm_upper_from_start!(3, vgetq_lane_u8::<3>(starts) as usize);
                        rm_upper_from_start!(4, vgetq_lane_u8::<4>(starts) as usize);
                        rm_upper_from_start!(5, vgetq_lane_u8::<5>(starts) as usize);
                        rm_upper_from_start_lane!(6, 7, vgetq_lane_u8::<6>(starts) as usize);
                        rm_upper_from_start_lane!(7, 8, vgetq_lane_u8::<7>(starts) as usize);
                        rm_apply_r0_large!(starts);
                    }
                    #[cfg(not(target_arch = "aarch64"))]
                    if !avx_rm {
                        rm_upper_lane!(0);
                        rm_upper_lane!(1);
                        rm_upper_lane!(2);
                        rm_upper_lane!(3);
                        rm_upper_lane!(4);
                        rm_upper_lane!(5);
                        rm_upper_lane_at!(6, 7, 6);
                        rm_upper_lane_at!(7, 8, 7);
                    }
                } else {
                    #[cfg(target_arch = "aarch64")]
                    {
                        use std::arch::aarch64::*;
                        let pv = vld1q_u8(self.flat_rm_preds8.as_ptr());
                        let starts = vsubq_u8(vdupq_n_u8(mid as u8), pv);
                        rm_upper_from_start!(0, vgetq_lane_u8::<0>(starts) as usize);
                        rm_upper_from_start!(1, vgetq_lane_u8::<1>(starts) as usize);
                        rm_upper_from_start!(2, vgetq_lane_u8::<2>(starts) as usize);
                        rm_upper_from_start!(3, vgetq_lane_u8::<3>(starts) as usize);
                        rm_upper_from_start!(4, vgetq_lane_u8::<4>(starts) as usize);
                        rm_upper_from_start!(5, vgetq_lane_u8::<5>(starts) as usize);
                        rm_upper_from_start!(6, vgetq_lane_u8::<6>(starts) as usize);
                        rm_upper_from_start!(7, vgetq_lane_u8::<7>(starts) as usize);
                        rm_apply_r0_large!(starts);
                    }
                    #[cfg(not(target_arch = "aarch64"))]
                    if !avx_rm {
                        rm_upper_lane!(0);
                        rm_upper_lane!(1);
                        rm_upper_lane!(2);
                        rm_upper_lane!(3);
                        rm_upper_lane!(4);
                        rm_upper_lane!(5);
                        rm_upper_lane!(6);
                        rm_upper_lane!(7);
                    }
                }
            }
            #[cfg(target_arch = "aarch64")]
            if !FUSED && !CACHED {
                if CACHE_RM && !SMALL && !EXT {
                    rm_cache.upper_lo = upper_lo;
                    rm_cache.upper_hi = upper_hi;
                } else {
                    unsafe {
                        use std::arch::aarch64::*;
                        let up = self.flat_rm_upper.as_mut_ptr();
                        vst1q_u16(up, upper_lo);
                        vst1q_u16(up.add(8), upper_hi);
                    }
                }
            }
            #[cfg(target_arch = "aarch64")]
            unsafe {
                use std::arch::aarch64::*;
                let qbias = vdupq_n_u32(2048);
                let lo = vdupq_n_s32(1);
                let mask = vdupq_n_u32(0u32.wrapping_sub(enc_bit));
                let (u0, u1) = (
                    vmovl_u16(vget_low_u16(upper_lo)),
                    vmovl_u16(vget_high_u16(upper_lo)),
                );
                if CACHED && !SMALL {
                    rm_cache.upper_lo = upper_lo;
                }
                #[cfg(target_arch = "aarch64")]
                let (m0, m1) = if CACHE_RM && !SMALL && !EXT {
                    (rm_cache.mass[0], rm_cache.mass[1])
                } else if CACHED && SMALL {
                    (
                        vmovl_u16(vget_low_u16(rm_cache.mass_lo)),
                        vmovl_u16(vget_high_u16(rm_cache.mass_lo)),
                    )
                } else if CACHED || (FUSED && SMALL) {
                    (rm_cache.mass[0], rm_cache.mass[1])
                } else if FUSED && !SMALL {
                    // Large fused bytes keep the row masses in FlatRmCache
                    // across the eight bits, matching the small/cached paths.
                    (rm_cache.mass[0], rm_cache.mass[1])
                } else {
                    (
                        vld1q_u32(self.flat_rm_mass.as_ptr()),
                        vld1q_u32(self.flat_rm_mass.as_ptr().add(4)),
                    )
                };
                #[cfg(not(target_arch = "aarch64"))]
                let (m0, m1) = (
                    vld1q_u32(self.flat_rm_mass.as_ptr()),
                    vld1q_u32(self.flat_rm_mass.as_ptr().add(4)),
                );
                // 4096*upper + 2048 is an exact integer and exactly
                // representable in f32 (at most 17 significant bits), so
                // shift/add before the conversion matches the FMA exactly.
                let q0 = vcvtq_f32_u32(vaddq_u32(vshlq_n_u32::<12>(u0), qbias));
                let q1 = vcvtq_f32_u32(vaddq_u32(vshlq_n_u32::<12>(u1), qbias));
                // mass <= 0xffff converts exactly to f32, so adding one in
                // integer before conversion matches float(mass) + 1.0.
                let one_u = vreinterpretq_u32_s32(lo);
                let d0 = vcvtq_f32_u32(vaddq_u32(m0, one_u));
                let d1 = vcvtq_f32_u32(vaddq_u32(m1, one_u));
                let p0f = vdivq_f32(q0, d0);
                let p1f = vdivq_f32(q1, d1);
                // The RM interval invariant upper <= mass keeps the exact
                // quotient below 4096; index 0 and 1 of FLAT_STRETCH are
                // identical, so no probability clamp is needed before the
                // stretch lookup.
                let p0i = vcvtq_s32_f32(p0f);
                let p1i = vcvtq_s32_f32(p1f);
                let inp = self.inputs.as_mut_ptr();
                if SMALL {
                    let p2 = st!(vgetq_lane_s32::<0>(p0i));
                    let p3 = st!(vgetq_lane_s32::<1>(p0i));
                    let p4 = st!(vgetq_lane_s32::<2>(p0i));
                    let p5 = st!(vgetq_lane_s32::<0>(p1i));
                    let p6 = st!(vgetq_lane_s32::<1>(p1i));
                    #[cfg(target_arch = "aarch64")]
                    {
                        store_pair_w!(inp, "8", p2 as u32, p3 as u32);
                        store_pair_w!(inp, "16", p4 as u32, p5 as u32);
                        if EXTRA {
                            deferred_p6 = p6;
                        } else {
                            *inp.add(6) = p6;
                        }
                        let p7 = st!(vgetq_lane_s32::<3>(p0i));
                        if !EXTRA {
                            *inp.add(7) = p7;
                        }
                    }
                    #[cfg(not(target_arch = "aarch64"))]
                    {
                        *inp.add(2) = p2;
                        *inp.add(3) = p3;
                        *inp.add(4) = p4;
                        *inp.add(5) = p5;
                        *inp.add(6) = p6;
                    }
                } else {
                    {
                        let res_in_val = if CACHED {
                            unsafe {
                                let pbyte = res_pbyte as i32;
                                let delta_idx = (res_mid + 255 - pbyte) as usize;
                                let bin = *res_bin.get_unchecked(delta_idx) as usize;
                                let idx = if CACHED {
                                    ((bitpos as usize) << 7) | bin
                                } else {
                                    res_base | ((bitpos as usize) << 7) | bin
                                };
                                let s = *res_slots.add(idx);
                                res_raw_cur = s;
                                let p16 = s & 0xffff;
                                let raw = ((p16 + 8) >> 4) as usize;
                                res_idx_cur = idx;
                                if !FUSED && !CACHED {
                                    self.flat_res_idx = idx;
                                }
                                *tbl.get_unchecked(raw) as i32
                            }
                        } else {
                            0i32
                        };
                        let p9 = st!(vgetq_lane_s32::<0>(p0i));
                        let p10 = st!(vgetq_lane_s32::<1>(p0i));
                        let p11 = st!(vgetq_lane_s32::<2>(p0i));
                        let p12 = st!(vgetq_lane_s32::<3>(p0i));
                        let p13 = st!(vgetq_lane_s32::<0>(p1i));
                        let p14 = st!(vgetq_lane_s32::<3>(p1i));
                        let p6 = st!(vgetq_lane_s32::<1>(p1i));
                        // Map 9 now shares the single RM probability vector;
                        // maps 8 and 10 (right2/raw_up) are folded out.
                        let p_map9 = st!(vgetq_lane_s32::<2>(p1i));
                        // Cheap static predictor-confidence features replace
                        // the dropped right2/raw_up adaptive RM maps in the two
                        // dead mixer lanes. Scale by half-width and clamp so
                        // the value is an odd, bounded logit-like signal.
                        let (f_right, f_raw) = if bitpos >= 4 {
                            let base = (bitpos as usize) << 9;
                            let feat_tbl = RESID_FEAT_TBL.as_ptr();
                            (
                                *feat_tbl.add(
                                    base + ((if (6 & (1 << self.ch)) != 0 { self.adapt_pred as i32 } else { self.flat_rm_preds8[8] as i32 }) - res_mid + 256) as usize,
                                ) as i32,
                                *feat_tbl.add(
                                    base + (self.flat_rm_preds8[10] as i32 - res_mid + 256) as usize,
                                ) as i32,
                            )
                        } else {
                            (0, 0)
                        };
                        #[cfg(target_arch = "aarch64")]
                        {
                            if CACHED {
                                store_pair_w!(inp, "32", res_in_val as u32, p6 as u32);
                                store_pair_w!(inp, "40", p9 as u32, p10 as u32);
                                store_pair_w!(inp, "48", p11 as u32, p12 as u32);
                                store_pair_w!(inp, "56", p13 as u32, p14 as u32);
                                *inp.add(6) = f_raw;
                            } else {
                                let _ = res_in_val;
                                store_pair_w!(inp, "36", p9 as u32, p10 as u32);
                                store_pair_w!(inp, "44", p11 as u32, p12 as u32);
                                store_pair_w!(inp, "52", p13 as u32, p14 as u32);
                                *inp.add(6) = p6;
                                *inp.add(15) = f_raw;
                            }
                            *inp.add(16) = p_map9;
                            *inp.add(17) = f_right;
                        }
                        #[cfg(not(target_arch = "aarch64"))]
                        {
                            *inp.add(9) = p9;
                            *inp.add(10) = p10;
                            *inp.add(11) = p11;
                            *inp.add(12) = p12;
                            *inp.add(13) = p13;
                            *inp.add(14) = p14;
                            *inp.add(6) = p6;
                            *inp.add(16) = p_map9;
                        }
                    }
                }
                if FUSED && BP < 7 {
                    let n0b = vbslq_u32(mask, u0, vsubq_u32(m0, u0));
                    let n1b = vbslq_u32(mask, u1, vsubq_u32(m1, u1));
                    #[cfg(target_arch = "aarch64")]
                    {
                        rm_cache.mass[0] = n0b;
                        rm_cache.mass[1] = n1b;
                    }
                    #[cfg(not(target_arch = "aarch64"))]
                    {
                        vst1q_u32(self.flat_rm_mass.as_mut_ptr(), n0b);
                        vst1q_u32(self.flat_rm_mass.as_mut_ptr().add(4), n1b);
                    }
                }
            }
            #[cfg(not(target_arch = "aarch64"))]
            {
                macro_rules! rm_scalar_pvals {
                    () => {{
                        let rm_maps = if SMALL { 6usize } else { 8usize };
                        let mut pvals = [0i32; 16];
                        for a in 0..rm_maps {
                            let (mass, upper) = if CACHED {
                                (
                                    unsafe { *rm_cache.mass.get_unchecked(a) },
                                    unsafe { *rm_cache.upper.get_unchecked(a) } as u32,
                                )
                            } else {
                                (
                                    unsafe { *self.flat_rm_mass.get_unchecked(a) },
                                    unsafe { *self.flat_rm_upper.get_unchecked(a) } as u32,
                                )
                            };
                            let pf = ((upper as f32 + 0.5) * 4096.0) / (mass as f32 + 1.0);
                            pvals[a] = (pf as i32).clamp(1, 4095);
                        }
                        unsafe {
                            if SMALL {
                                *self.inputs.get_unchecked_mut(2) = st!(pvals[0]);
                                *self.inputs.get_unchecked_mut(3) = st!(pvals[1]);
                                *self.inputs.get_unchecked_mut(4) = st!(pvals[2]);
                                *self.inputs.get_unchecked_mut(5) = st!(pvals[4]);
                                *self.inputs.get_unchecked_mut(6) = st!(pvals[5]);
                                *self.inputs.get_unchecked_mut(7) = st!(pvals[3]);
                            } else {
                                for a in 0..5usize {
                                    *self.inputs.get_unchecked_mut(9 + a) = st!(pvals[a]);
                                }
                                *self.inputs.get_unchecked_mut(14) = st!(pvals[7]);
                                *self.inputs.get_unchecked_mut(16) = st!(pvals[6]);
                                *self.inputs.get_unchecked_mut(6) = st!(pvals[5]);
                                *self.inputs.get_unchecked_mut(15) = 0;
                                *self.inputs.get_unchecked_mut(17) = 0;
                            }
                        }
                    }};
                }
                #[cfg(target_arch = "x86_64")]
                if avx_rm {
                    unsafe {
                        let rows = (self as *const Self as *const usize).add(32);
                        let (mass_ptr, upper_ptr) = if CACHED {
                            (rm_cache.mass.as_mut_ptr(), rm_cache.upper.as_mut_ptr())
                        } else {
                            (
                                self.flat_rm_mass.as_mut_ptr(),
                                self.flat_rm_upper.as_mut_ptr(),
                            )
                        };
                        if cached_rm {
                            let rm_ptr =
                                &mut rm_cache.rm as *mut crate::x86simd::RmCacheState;
                            if SMALL {
                                if CACHED && !FUSED {
                                    if BP == 0 {
                                        crate::x86simd::rm_cached_init_pred_small(
                                            rows,
                                            self.flat_rm_preds.as_ptr(),
                                            mass_ptr,
                                            rm_ptr,
                                            mid,
                                            self.inputs.as_mut_ptr(),
                                            tbl.as_ptr(),
                                        );
                                    } else {
                                        let h = 64u16 >> (BP - 1);
                                        crate::x86simd::rm_cached_advance_pred_small(
                                            rm_ptr,
                                            mass_ptr,
                                            rows,
                                            self.inputs.as_mut_ptr(),
                                            tbl.as_ptr(),
                                            enc_bit,
                                            h,
                                        );
                                    }
                                } else if FUSED && !CACHED {
                                    let h = 64u16 >> BP;
                                    if BP == 0 {
                                        crate::x86simd::rm_cached_init_update_small(
                                            rows,
                                            self.flat_rm_preds.as_ptr(),
                                            mass_ptr,
                                            rm_ptr,
                                            mid,
                                            self.inputs.as_mut_ptr(),
                                            tbl.as_ptr(),
                                            enc_bit,
                                            h,
                                        );
                                    } else if BP < 7 {
                                        crate::x86simd::rm_cached_step_update_small::<true>(
                                            rm_ptr,
                                            mass_ptr,
                                            rows,
                                            self.inputs.as_mut_ptr(),
                                            tbl.as_ptr(),
                                            enc_bit,
                                            h,
                                        );
                                    } else {
                                        crate::x86simd::rm_cached_step_update_small::<false>(
                                            rm_ptr,
                                            mass_ptr,
                                            rows,
                                            self.inputs.as_mut_ptr(),
                                            tbl.as_ptr(),
                                            enc_bit,
                                            h,
                                        );
                                    }
                                } else if BP == 0 {
                                    crate::x86simd::rm_cached_init_small(
                                        rows,
                                        self.flat_rm_preds.as_ptr(),
                                        mass_ptr,
                                        upper_ptr,
                                        rm_ptr,
                                        mid,
                                        self.inputs.as_mut_ptr(),
                                        tbl.as_ptr(),
                                    );
                                } else {
                                    crate::x86simd::rm_cached_step_small(
                                        rm_ptr,
                                        mass_ptr,
                                        upper_ptr,
                                        self.inputs.as_mut_ptr(),
                                        tbl.as_ptr(),
                                    );
                                }
                            } else if ext {
                                if CACHED && !FUSED {
                                    if BP == 0 {
                                        crate::x86simd::rm_cached_init_pred_large(
                                            rows, self.flat_rm_preds8.as_ptr(),
                                            mass_ptr, rm_ptr, mid,
                                            self.inputs.as_mut_ptr(), tbl.as_ptr(),
                                        );
                                    } else {
                                        let h = 64u16 >> (BP - 1);
                                        crate::x86simd::rm_cached_advance_pred_large(
                                            rm_ptr, mass_ptr, rows,
                                            self.inputs.as_mut_ptr(), tbl.as_ptr(),
                                            enc_bit, h,
                                        );
                                    }
                                } else if FUSED && !CACHED {
                                    let h = 64u16 >> BP;
                                    if BP == 0 {
                                        crate::x86simd::rm_cached_init_update_large(
                                            rows, self.flat_rm_preds8.as_ptr(),
                                            mass_ptr, rm_ptr, mid,
                                            self.inputs.as_mut_ptr(), tbl.as_ptr(),
                                            enc_bit, h,
                                        );
                                    } else if BP < 7 {
                                        crate::x86simd::rm_cached_step_update_large::<true>(
                                            rm_ptr, mass_ptr, rows,
                                            self.inputs.as_mut_ptr(), tbl.as_ptr(),
                                            enc_bit, h,
                                        );
                                    } else {
                                        crate::x86simd::rm_cached_step_update_large::<false>(
                                            rm_ptr, mass_ptr, rows,
                                            self.inputs.as_mut_ptr(), tbl.as_ptr(),
                                            enc_bit, h,
                                        );
                                    }
                                } else if BP == 0 {
                                    crate::x86simd::rm_cached_init_large::<true>(
                                        rows,
                                        self.flat_rm_preds8.as_ptr(),
                                        mass_ptr,
                                        upper_ptr,
                                        rm_ptr,
                                        mid,
                                        self.inputs.as_mut_ptr(),
                                        tbl.as_ptr(),
                                    );
                                } else {
                                    crate::x86simd::rm_cached_step_large::<true>(
                                        rm_ptr,
                                        mass_ptr,
                                        upper_ptr,
                                        self.inputs.as_mut_ptr(),
                                        tbl.as_ptr(),
                                    );
                                }
                            } else if !FUSED && !CACHED && !EXT {
                                crate::x86simd::rm_predict_large_wrap(
                                    rows,
                                    self.flat_rm_preds8.as_ptr(),
                                    self.flat_rm_wrap.as_ptr(),
                                    mass_ptr,
                                    upper_ptr,
                                    mid,
                                    half,
                                    self.inputs.as_mut_ptr(),
                                    tbl.as_ptr(),
                                );
                            } else {
                                crate::x86simd::rm_predict_large_row_wrap::<EXT>(
                                    rows,
                                    self.flat_rm_preds8.as_ptr(),
                                    mass_ptr,
                                    upper_ptr,
                                    mid,
                                    half,
                                    self.inputs.as_mut_ptr(),
                                    tbl.as_ptr(),
                                );
                            }
                        } else if SMALL {
                            crate::x86simd::rm_predict_small(
                                rows,
                                self.flat_rm_preds.as_ptr(),
                                mass_ptr,
                                upper_ptr,
                                mid,
                                half,
                                self.inputs.as_mut_ptr(),
                                tbl.as_ptr(),
                            );
                        } else if !FUSED && !CACHED && !EXT {
                            crate::x86simd::rm_predict_large_wrap(
                                rows,
                                self.flat_rm_preds8.as_ptr(),
                                self.flat_rm_wrap.as_ptr(),
                                mass_ptr,
                                upper_ptr,
                                mid,
                                half,
                                self.inputs.as_mut_ptr(),
                                tbl.as_ptr(),
                            );
                        } else {
                            crate::x86simd::rm_predict_large_row_wrap::<EXT>(
                                rows,
                                self.flat_rm_preds8.as_ptr(),
                                mass_ptr,
                                upper_ptr,
                                mid,
                                half,
                                self.inputs.as_mut_ptr(),
                                tbl.as_ptr(),
                            );
                        }
                    }
                } else {
                    rm_scalar_pvals!();
                }
                #[cfg(not(target_arch = "x86_64"))]
                rm_scalar_pvals!();
                // Static predictor-confidence features shared with the
                // AArch64 path (the freed large lanes 15/17 and the small
                // lane 7). Keep this in the generic RM block so AVX2 and
                // scalar x86 paths feed identical values to the mixer.
                unsafe {
                if !SMALL {
                    let (f_right, f_raw) = if bitpos >= 4 {
                        let base = (bitpos as usize) << 9;
                        let feat_tbl = RESID_FEAT_TBL.as_ptr();
                        (
                            *feat_tbl.add(
                                base + ((if (6 & (1 << self.ch)) != 0 { self.adapt_pred as i32 } else { self.flat_rm_preds8[8] as i32 }) - res_mid + 256)
                                    as usize,
                            ) as i32,
                            *feat_tbl.add(
                                base + (self.flat_rm_preds8[10] as i32 - res_mid + 256)
                                    as usize,
                            ) as i32,
                        )
                    } else {
                        (0, 0)
                    };
                    self.inputs[15] = f_raw;
                    self.inputs[17] = f_right;
                }
                }
            }
        }
        #[cfg(target_arch = "aarch64")]
        let mut deferred_extra = 0i32;
        if EXTRA {
            unsafe {
                if SMALL {
                    let idx = *state.extra_idx.get_unchecked(0) as usize;
                    let p = *ptrs.extra.get_unchecked(0);
                    let raw = *p.add(idx);
                    let slot = if SMALL { (raw & 0x0fff) as usize } else { raw as usize };
                    let val = *tblp.add(slot) as i32;
                    #[cfg(target_arch = "aarch64")]
                    store_pair_w!(
                        self.inputs.as_ptr(),
                        "24",
                        deferred_p6 as u32,
                        val as u32
                    );
                    #[cfg(not(target_arch = "aarch64"))]
                    {
                        *self.inputs.get_unchecked_mut(7) = val;
                    }
                } else {
                    let idx = *state.extra_idx.get_unchecked(2) as usize;
                    let p = *ptrs.extra.get_unchecked(2);
                    let raw = *p.add(idx);
                    let slot = if SMALL || CACHED { (raw & 0x0fff) as usize } else { raw as usize };
                    #[cfg(target_arch = "aarch64")]
                    {
                        deferred_extra = *tblp.add(slot) as i32;
                    }
                    #[cfg(not(target_arch = "aarch64"))]
                    {
                        *self.inputs.get_unchecked_mut(18) =
                            *tblp.add(slot) as i32;
                    }
                }
            }
        } else if bitpos == 0 {
            if SMALL {
                self.inputs[7] = if self.layout_channels == 3 {
                    self.byte_feat as i32
                } else {
                    0
                };
            } else {
                self.inputs[18] = if self.layout_channels == 3 {
                    self.byte_feat as i32
                } else {
                    0
                };
            }
        }
        if ext {
            unsafe {
                // prefix is already an 8-bit leading-one prefix. The
                // decode path keeps the masked form for its register
                // allocation.
                let idx_a = if FUSED {
                    pd_base | ((prefix as usize) << 8)
                } else {
                    pd_base | (((prefix_byte as usize) & 255) << 8)
                };
                pd_idx_cur = idx_a;
                if !FUSED && !CACHED {
                    self.pd_idx_a = idx_a;
                }
                let raw_a = *ptrs.ctxa.add(idx_a);
                let slot_a = if SMALL || CACHED { (raw_a & 0x0fff) as usize } else { raw_a as usize };
                if SMALL {
                    *self.inputs.get_unchecked_mut(7) = *tblp.add(slot_a) as i32;
                } else {
                    let val_a = *tblp.add(slot_a) as i32;
                    #[cfg(target_arch = "aarch64")]
                    {
                        if EXTRA {
                            store_pair_w!(
                                self.inputs.as_ptr(),
                                "72",
                                deferred_extra as u32,
                                val_a as u32
                            );
                        } else {
                            *self.inputs.get_unchecked_mut(19) = val_a;
                        }
                    }
                    #[cfg(not(target_arch = "aarch64"))]
                    {
                        *self.inputs.get_unchecked_mut(19) = val_a;
                    }
                }
            }
        } else if !SMALL {
            #[cfg(target_arch = "aarch64")]
            {
                if EXTRA {
                    store_pair_w!(
                        self.inputs.as_ptr(),
                        "72",
                        deferred_extra as u32,
                        0u32
                    );
                } else {
                    self.inputs[19] = 0;
                }
            }
            #[cfg(not(target_arch = "aarch64"))]
            {
                self.inputs[19] = 0;
            }
        }
        let bit = bitpos as usize;
        let cached_small = CACHED || (FUSED && SMALL);
        let sel;
        let sel2;
        let sel3;
        let out_sel;
        {
            sel = if SMALL { small_main_row_base(self.mix_gate, self.src_cache.med) + bit } else { self.mix_gate };
            sel2 = sel2_base + bit;
            if SMALL {
                // Small-profile mixer3 gates on the full byte prefix tree
                // inside each of the 80 channel/left-nibble/route states
                // (the prefix encodes both bit depth and path), matching the
                // large profile's prefix-conditioned third mixer.
                sel3 = (self.sel3_base >> 3) * 256 + prefix as usize;
                if cached_small {
                    out_sel = unsafe { mix_cache.small_out_base } + bit;
                } else {
                    let mout = unsafe { self.mixer_out.as_mut().unwrap_unchecked() };
                    let fine = self.out_fine_base + bit;
                    let coarse = self.out_coarse_base + bit;
                    out_sel = mout.backoff_sel_small(fine, coarse);
                }
            } else {
                // Large mixers allocate three colour lanes; RGBA alpha shares
                // the blue mixer rows rather than indexing past the tables.
                // The generic encode byte loop hoists both large row bases
                // per byte; the fused fast path and decode paths keep their
                // existing arithmetic.
                #[cfg(target_arch = "x86_64")]
                {
                    if AVX && !FUSED && !CACHED && !CACHE_RM {
                        let _ = (left_hi, ch_shift, tile_q);
                        sel3 = self.flat_sel3_large_base + (prefix as usize);
                        out_sel = self.flat_out_base + (prefix as usize);
                    } else {
                        sel3 = self.ch.min(2) * (256 * 9)
                            + left_hi * 256
                            + (prefix as usize);
                        out_sel = ch_shift + tile_q * 256 + (prefix as usize);
                    }
                }
                #[cfg(not(target_arch = "x86_64"))]
                {
                    sel3 = self.ch.min(2) * (256 * 9) + left_hi * 256 + (prefix as usize);
                    out_sel = ch_shift + tile_q * 256 + (prefix as usize);
                }
            }
        }
        // SAFETY: flat-top5 models always allocate all three extra mixers.
        if !SMALL && !FUSED && !CACHED {
            let skip_unused_sel = CACHE_RM && !EXT && cfg!(target_arch = "aarch64");
            if !skip_unused_sel {
                self.mixer.sel = sel;
                unsafe { self.mixer3.as_mut().unwrap_unchecked().sel = sel3; }
            }
            unsafe {
                self.mixer_pred.as_mut().unwrap_unchecked().sel = sel2;
                self.mixer_out.as_mut().unwrap_unchecked().sel = out_sel;
            }
        }
        if SMALL {
            if !FUSED && !CACHED {
                self.mixer.sel = sel;
                unsafe { self.mixer3.as_mut().unwrap_unchecked() }.sel = sel3;
                unsafe { self.mixer_out.as_mut().unwrap_unchecked() }.sel = out_sel;
            }
            let squash = squash_in;
            let cached_ptrs = cached_small;
            let p1 = if cached_ptrs {
                unsafe { mix_cache.m1_base.add(BP * 8) }
            } else {
                self.mixer.row_ptr_mut(sel, 8)
            };
            let p3 = if cached_ptrs {
                unsafe { mix_cache.m3_base.add((prefix as usize) * 8) }
            } else {
                unsafe {
                    self.mixer3.as_mut().unwrap_unchecked().row_ptr_mut(sel3, 8)
                }
            };
            if !FUSED && !CACHED {
                self.m1_row = p1;
                self.m3_row = p3;
            }
            let mout_row = if cached_ptrs {
                unsafe { mix_cache.mout_base.add(out_sel * 5) }
            } else {
                unsafe {
                    self.mixer_out.as_mut().unwrap_unchecked().row_ptr_mut(out_sel, 5)
                }
            };
            if !FUSED && !CACHED {
                self.mout_row = mout_row;
            }
            if FUSED {
                self.update_flat_contexts::<SMALL, EXTRA, BP, EXT, FUSED, false, AVX, CACHE_RM>(
                    enc_bit,
                    bitpos,
                    next_prefix,
                    res_idx_cur,
                    res_raw_cur,
                    pd_idx_cur,
                    res_slots,
                    res_upd,
                    state,
                    ptrs,
                    rm_cache,
                    sched,
                );
            }
            let view = unsafe { self.inputs.get_unchecked(..8usize) };
            #[cfg(target_arch = "x86_64")]
            if FUSED && AVX {
                let p_pred = if bitpos >= 4 {
                    if cached_ptrs {
                        unsafe { mix_cache.m2_row.add((prefix as usize) * 8) }
                    } else {
                        let prow = small_pred_base_row(self.mix_gate, self.src_cache.med) | (prefix as usize & 255);
                        unsafe {
                            self.mixer_pred.as_mut().unwrap_unchecked().row_ptr_mut(prow, 8)
                        }
                    }
                } else {
                    std::ptr::null_mut()
                };
                return if bitpos < 4 {
                    unsafe {
                        crate::x86simd::mixer_small_fused::<true>(
                            p1,
                            p3,
                            mout_row,
                            p_pred,
                            view.as_ptr(),
                            ext_logits.as_ptr(),
                            enc_bit,
                            squash_in.as_ptr(),
                            tbl.as_ptr(),
                        )
                    }
                } else {
                    unsafe {
                        crate::x86simd::mixer_small_fused::<false>(
                            p1,
                            p3,
                            mout_row,
                            p_pred,
                            view.as_ptr(),
                            ext_logits.as_ptr(),
                            enc_bit,
                            squash_in.as_ptr(),
                            tbl.as_ptr(),
                        )
                    }
                };
            }
            if CACHED {
                #[cfg(feature = "decoder")]
                {
                let dec_ref = unsafe { dec.unwrap_unchecked() };
                let p_pred = if bitpos >= 4 {
                    if cached_ptrs {
                        unsafe { mix_cache.m2_row.add((prefix as usize) * 8) }
                    } else {
                        let prow = small_pred_base_row(self.mix_gate, self.src_cache.med) | (prefix as usize & 255);
                        unsafe {
                            self.mixer_pred.as_mut().unwrap_unchecked().row_ptr_mut(prow, 8)
                        }
                    }
                } else {
                    std::ptr::null_mut()
                };
                #[cfg(target_arch = "x86_64")]
                let bit = if AVX {
                    if bitpos >= 4 {
                        unsafe {
                            crate::x86simd::mixer_small_decode_update::<true>(
                                p1,
                                p3,
                                mout_row,
                                p_pred,
                                view.as_ptr(),
                                ext_logits.as_ptr(),
                                squash_in.as_ptr(),
                                tbl.as_ptr(),
                                dec_ref as *mut crate::arith::Decoder<'_>,
                            )
                        }
                    } else {
                        unsafe {
                            crate::x86simd::mixer_small_decode_update::<false>(
                                p1,
                                p3,
                                mout_row,
                                p_pred,
                                view.as_ptr(),
                                ext_logits.as_ptr(),
                                squash_in.as_ptr(),
                                tbl.as_ptr(),
                                dec_ref as *mut crate::arith::Decoder<'_>,
                            )
                        }
                    }
                } else {
                    Mixer::decode_update_two_n16_n5::<BP>(
                        p1,
                        p3,
                        mout_row,
                        p_pred,
                        view,
                        &ext_logits,
                        tbl,
                        squash,
                        self.flat_squash_center,
                        self.flat_gate_logit_center,
                        dec_ref,
                        rm_cache,
                        self as *const Self as *const usize,
                    )
                };
                #[cfg(not(target_arch = "x86_64"))]
                let bit = Mixer::decode_update_two_n16_n5::<BP>(
                    p1,
                    p3,
                    mout_row,
                    p_pred,
                    view,
                    &ext_logits,
                    tbl,
                    squash,
                    self.flat_squash_center,
                    self.flat_gate_logit_center,
                    dec_ref,
                    rm_cache,
                    self as *const Self as *const usize,
                );
                let nx = (prefix << 1) | bit;
                self.update_flat_contexts::<SMALL, EXTRA, BP, EXT, false, true, AVX, CACHE_RM>(
                    bit,
                    bitpos,
                    nx,
                    res_idx_cur,
                    res_raw_cur,
                    pd_idx_cur,
                    res_slots,
                    res_upd,
                    state,
                    ptrs,
                    rm_cache,
                    sched,
                );
                bit as i32
                }
                #[cfg(not(feature = "decoder"))]
                {
                    unreachable!()
                }
            } else {
                let (pr_a, pr_b) = if FUSED {
                    Mixer::predict_update_two_n16_raw(
                        p1, p3, view, enc_bit, squash,
                    )
                } else {
                    let mixer3 = unsafe { self.mixer3.as_mut().unwrap_unchecked() };
                    Mixer::predict_two_n16_raw(
                        &mut self.mixer,
                        mixer3,
                        p1,
                        p3,
                        view,
                        squash,
                    )
                };
                if FUSED {
                    let l0 = st!(pr_a);
                    let l1 = st!(pr_b);
                    if bitpos >= 4 {
                        let p_pred = if cached_ptrs {
                            unsafe { mix_cache.m2_row.add((prefix as usize) * 8) }
                        } else {
                            let prow = small_pred_base_row(self.mix_gate, self.src_cache.med) | (prefix as usize & 255);
                            unsafe {
                                self.mixer_pred.as_mut().unwrap_unchecked().row_ptr_mut(prow, 8)
                            }
                        };
                        Mixer::predict_update_n5_dual_raw(
                            mout_row, p_pred, l0, l1, ext_logits[0], ext_logits[1],
                            ext_logits[2], enc_bit, squash,
                        )
                    } else {
                        Mixer::predict_update_n5_lo2_raw(
                            mout_row, l0, l1, enc_bit, squash,
                        )
                    }
                } else if bitpos >= 4 {
                    unsafe {
                        let lp = self.flat_logits.as_mut_ptr();
                        *lp = st!(pr_a);
                        *lp.add(1) = st!(pr_b);
                        *lp.add(2) = ext_logits[0];
                        *lp.add(3) = ext_logits[1];
                        *lp.add(4) = ext_logits[2];
                        let prow = small_pred_base_row(self.mix_gate, self.src_cache.med) | (prefix as usize & 255);
                        let p_pred = self.mixer_pred.as_mut().unwrap_unchecked()
                            .row_ptr_mut(prow, 8);
                        self.m2_row = p_pred;
                        let logits = std::slice::from_raw_parts(lp, 5);
                        self.mixer_out.as_mut().unwrap_unchecked()
                            .predict_n5_dual_at(mout_row, p_pred, logits, squash)
                    }
                } else {
                    unsafe {
                        let lp = self.flat_logits.as_mut_ptr();
                        *lp = st!(pr_a);
                        *lp.add(1) = st!(pr_b);
                        let logits = std::slice::from_raw_parts(lp, 2);
                        self.mixer_out.as_mut().unwrap_unchecked()
                            .predict_n5_lo2_at(mout_row, logits, squash)
                    }
                }
            }
        } else {
            let squash = squash_in;
            let cached_large = CACHED || FUSED;
            let p1 = if cached_large {
                unsafe { mix_cache.m1_base }
            } else if BP == 0 {
                self.mixer.row_ptr_mut(sel, 20)
            } else if BP < 8 {
                self.m1_row
            } else {
                self.mixer.row_ptr_mut(sel, 20)
            };
            let p2 = if cached_large {
                unsafe { mix_cache.m2_row.add(BP * 20) }
            } else if BP == 0 {
                let p = unsafe {
                    self.mixer_pred.as_mut().unwrap_unchecked().row_ptr_mut(sel2, 20)
                };
                if FUSED { mix_cache.m2_row = p; } else { self.m2_row = p; }
                p
            } else if BP < 8 {
                let p = unsafe {
                    if FUSED {
                        mix_cache.m2_row.add(20)
                    } else {
                        self.m2_row.add(20)
                    }
                };
                if FUSED {
                    if BP < 7 { mix_cache.m2_row = p; }
                } else {
                    self.m2_row = p;
                }
                p
            } else {
                let p = unsafe {
                    self.mixer_pred.as_mut().unwrap_unchecked().row_ptr_mut(sel2, 20)
                };
                if !FUSED { self.m2_row = p; }
                p
            };
            let p3 = if FUSED || CACHED {
                unsafe { mix_cache.m3_base.add((prefix as usize) * 20) }
            } else {
                unsafe {
                    self.mixer3.as_mut().unwrap_unchecked().row_ptr_mut(sel3, 20)
                }
            };
            #[cfg(target_arch = "aarch64")]
            let store_m1 = !FUSED && !(CACHE_RM && !SMALL && !EXT);
            #[cfg(not(target_arch = "aarch64"))]
            let store_m1 = true;
            if !CACHED && store_m1 && (BP == 0 || BP >= 8) {
                self.m1_row = p1;
            }
            if !FUSED && !CACHED {
                self.m3_row = p3;
            }
            let mout_row = if FUSED || CACHED {
                unsafe { mix_cache.mout_base.add((prefix as usize) * 4) }
            } else {
                unsafe {
                    self.mixer_out.as_mut().unwrap_unchecked().row_ptr_mut(out_sel, 4)
                }
            };
            if !FUSED && !CACHED {
                self.mout_row = mout_row;
            }
            #[cfg(target_arch = "x86_64")]
            if BP < 7 && FUSED {
                unsafe {
                    let np = next_prefix as usize;
                    let p3n = mix_cache.m3_base.add(np * 20);
                    let pon = mix_cache.mout_base.add(np * 4);
                    crate::tables::prefetch_l1_ptr_nomem(p3n as *const u32);
                    crate::tables::prefetch_l1_ptr_nomem(p3n.add(16) as *const u32);
                    crate::tables::prefetch_l1_ptr_nomem(pon as *const u32);
                }
            }
            if FUSED {
                self.update_flat_contexts::<SMALL, EXTRA, BP, EXT, FUSED, false, AVX, CACHE_RM>(
                    enc_bit,
                    bitpos,
                    next_prefix,
                    res_idx_cur,
                    res_raw_cur,
                    pd_idx_cur,
                    res_slots,
                    res_upd,
                    state,
                    ptrs,
                    rm_cache,
                    sched,
                );
            }
            let view = unsafe { self.inputs.get_unchecked(..20usize) };
            #[cfg(target_arch = "x86_64")]
            if FUSED && AVX {
                let s2 = mix_cache.large_s2;
                return if bitpos >= 4 {
                    unsafe {
                        crate::x86simd::mixer_large_fused::<true>(
                            p1,
                            p2,
                            p3,
                            mout_row,
                            view.as_ptr(),
                            enc_bit,
                            s2,
                            squash_in.as_ptr(),
                            tbl.as_ptr(),
                        )
                    }
                } else {
                    unsafe {
                        crate::x86simd::mixer_large_fused::<false>(
                            p1,
                            p2,
                            p3,
                            mout_row,
                            view.as_ptr(),
                            enc_bit,
                            s2,
                            squash_in.as_ptr(),
                            tbl.as_ptr(),
                        )
                    }
                };
            }
            if CACHED {
                #[cfg(feature = "decoder")]
                {
                let s2 = mix_cache.large_s2;
                let l3_clamp = if BP >= 4 {
                    self.flat_l3_448_center
                } else {
                    self.flat_l3_640_center
                };
                let _ = l3_clamp;
                let dec_ref = unsafe { dec.unwrap_unchecked() };
                #[cfg(target_arch = "x86_64")]
                let bit = if AVX {
                    if bitpos >= 4 {
                        unsafe {
                            crate::x86simd::mixer_large_decode_update::<true>(
                                p1,
                                p2,
                                p3,
                                mout_row,
                                view.as_ptr(),
                                s2,
                                squash_in.as_ptr(),
                                tbl.as_ptr(),
                                dec_ref as *mut crate::arith::Decoder<'_>,
                            )
                        }
                    } else {
                        unsafe {
                            crate::x86simd::mixer_large_decode_update::<false>(
                                p1,
                                p2,
                                p3,
                                mout_row,
                                view.as_ptr(),
                                s2,
                                squash_in.as_ptr(),
                                tbl.as_ptr(),
                                dec_ref as *mut crate::arith::Decoder<'_>,
                            )
                        }
                    }
                } else {
                    Mixer::decode_update_three_n24_n8::<BP, EXT>(
                        p1,
                        p2,
                        p3,
                        mout_row,
                        view,
                        tbl,
                        squash,
                        self.flat_squash_center,
                        self.flat_gate_logit_center,
                        l3_clamp,
                        s2,
                        &mut mix_cache.pa,
                        dec_ref,
                        rm_cache,
                        self as *const Self as *const usize,
                    )
                };
                #[cfg(not(target_arch = "x86_64"))]
                let bit = Mixer::decode_update_three_n24_n8::<BP, EXT>(
                    p1,
                    p2,
                    p3,
                    mout_row,
                    view,
                    tbl,
                    squash,
                    self.flat_squash_center,
                    self.flat_gate_logit_center,
                    l3_clamp,
                    s2,
                    &mut mix_cache.pa,
                    dec_ref,
                    rm_cache,
                    self as *const Self as *const usize,
                );
                let nx = (prefix << 1) | bit;
                #[cfg(target_arch = "x86_64")]
                if BP < 7 {
                    unsafe {
                        let np = nx as usize;
                        let p3n = mix_cache.m3_base.add(np * 20);
                        let pon = mix_cache.mout_base.add(np * 4);
                        crate::tables::prefetch_l1_ptr_nomem(p3n as *const u32);
                        crate::tables::prefetch_l1_ptr_nomem(p3n.add(16) as *const u32);
                        crate::tables::prefetch_l1_ptr_nomem(pon as *const u32);
                    }
                }
                self.update_flat_contexts::<SMALL, EXTRA, BP, EXT, false, true, AVX, CACHE_RM>(
                    bit,
                    bitpos,
                    nx,
                    res_idx_cur,
                    res_raw_cur,
                    pd_idx_cur,
                    res_slots,
                    res_upd,
                    state,
                    ptrs,
                    rm_cache,
                    sched,
                );
                bit as i32
                }
                #[cfg(not(feature = "decoder"))]
                {
                    unreachable!()
                }
            } else {
                let mixer_pred = unsafe { self.mixer_pred.as_mut().unwrap_unchecked() };
                let mixer3 = unsafe { self.mixer3.as_mut().unwrap_unchecked() };
                let (pr_a, pr_b, pr_c) = if FUSED {
                    let s2 = mix_cache.large_s2;
                    #[cfg(target_arch = "aarch64")]
                    {
                        Mixer::predict_update_three_n24_cached_a(
                            &mut mix_cache.pa, p2, p3, view, enc_bit, s2, squash,
                        )
                    }
                    #[cfg(not(target_arch = "aarch64"))]
                    {
                        Mixer::predict_update_three_n24_raw(
                            p1, p2, p3, view, enc_bit, s2, squash,
                        )
                    }
                } else {
                    #[cfg(target_arch = "aarch64")]
                    {
                        if FUSE_MIX {
                            let s2_base = mixer_pred.bump_use_count_lr_large();
                            let s2 = if !EXT && flat_act0 != 0 && s2_base >= 12 {
                                s2_base - 1
                            } else {
                                s2_base
                            };
                            Mixer::predict_update_three_n24_floor_cached_a(
                                &mut self.mixer,
                                mixer_pred,
                                mixer3,
                                &mut mix_cache.pa,
                                p2,
                                p3,
                                view,
                                enc_bit,
                                s2,
                                squash,
                            )
                        } else {
                            Mixer::predict_three_n24_cached_a(
                                &mut self.mixer,
                                mixer_pred,
                                mixer3,
                                &mix_cache.pa,
                                p2,
                                p3,
                                view,
                                squash,
                            )
                        }
                    }
                    #[cfg(target_arch = "x86_64")]
                    {
                        let r = if AVX {
                            unsafe {
                                crate::x86simd::mixer_predict_three_n24_raw(
                                    p1,
                                    p2,
                                    p3,
                                    view.as_ptr(),
                                    squash.as_ptr(),
                                )
                            }
                        } else {
                            let _ = &mix_cache;
                            Mixer::predict_three_n24_raw(
                                &mut self.mixer,
                                mixer_pred,
                                mixer3,
                                p1,
                                p2,
                                p3,
                                view,
                                squash,
                            )
                        };
                        self.mixer.pr = r.0;
                        mixer_pred.pr = r.1;
                        mixer3.pr = r.2;
                        r
                    }
                    #[cfg(all(
                        not(target_arch = "aarch64"),
                        not(target_arch = "x86_64")
                    ))]
                    {
                        let _ = &mix_cache;
                        Mixer::predict_three_n24_raw(
                            &mut self.mixer,
                            mixer_pred,
                            mixer3,
                            p1,
                            p2,
                            p3,
                            view,
                            squash,
                        )
                    }
                };
                let l3 = st!(pr_c);
                let l0 = st!(pr_a);
                let l1 = st!(pr_b);
                if FUSED {
                    let l3_clamp = if bitpos >= 4 {
                        self.flat_l3_448_center
                    } else {
                        self.flat_l3_640_center
                    };
                    if bitpos >= 4 {
                        Mixer::predict_update_n8_raw(
                            mout_row, l0, l1, l3, l3_clamp, enc_bit, squash,
                        )
                    } else {
                        Mixer::predict_update_n8_lo4_raw(
                            mout_row, l0, l1, l3, l3_clamp, enc_bit, squash,
                        )
                    }
                } else {
                    // Select the bit-position clamp without branching on the
                    // outlined loop's runtime bit position.
                    let limit = if bitpos >= 4 { 448 } else { 640 };
                    unsafe {
                        let lp = self.flat_logits.as_mut_ptr();
                        *lp = l0;
                        *lp.add(1) = l1;
                        *lp.add(2) = l3;
                        *lp.add(3) = ((3 * l0 + l1 - l3) / 2).clamp(-limit, limit);
                        let logits = std::slice::from_raw_parts(lp, 4);
                        self.mixer_out.as_mut().unwrap_unchecked()
                            .predict_n4_squash_at(mout_row, logits, squash)
                    }
                }
            }
        }
    }

    #[inline(always)]
    fn update_flat_contexts<
        const SMALL: bool,
        const EXTRA: bool,
        const BP: usize,
        const EXT: bool,
        const FUSED: bool,
        const CACHED: bool,
        const AVX: bool,
        const CACHE_RM: bool,
    >(
        &mut self,
        bit: u32,
        bitpos: u32,
        next_prefix: u32,
        res_idx: usize,
        res_raw: u32,
        pd_idx_a: usize,
        res_slots: *mut u32,
        res_upd: *const u32,
        state: &mut FlatBitState,
        ptrs: &FlatTablePtrs,
        rm_cache: &mut FlatRmCache,
        sched: &'static [u8; 16],
    ) {
        let target = bit as i32 * 65535;
        let ext = EXT;
        let extra_on = EXTRA;
        let mut next_state = *state;
        if !CACHED || SMALL {
        if bitpos < 7 {
            let pb = next_prefix & 255;
            let ps = unsafe { *self.salts.get_unchecked(pb as usize) } as u32;
            let raw = ptrs.direct_base | (pb << 8);
            let next_bit = bitpos + 1;
            if SMALL {
                let mask0 = ptrs.mask0;
                unsafe {
                    macro_rules! pf_ptr {
                        ($p:expr, $idx:expr) => {{
                            if !CACHED && !FUSED {
                                let ptr = ($p as *const u16).add($idx) as *const u32;
                                crate::tables::prefetch_l1_ptr(ptr);
                            }
                        }};
                    }
                    let idx0 = if CACHED && cfg!(target_arch = "aarch64") {
                        (((pb as u32) << 8) & mask0) as usize
                    } else {
                        ((raw as u32) & mask0) as usize
                    };
                    next_state.idx[0] = idx0 as u32;
                    let i4 = (ptrs.dense_h13 ^ ps) as usize;
                    next_state.idx[4] = i4 as u32;
                    pf_ptr!(*ptrs.ct.get_unchecked(4), i4);
                    if next_bit >= 4 {
                        #[cfg(target_arch = "aarch64")]
                        {
                            use std::arch::aarch64::*;
                            let vps = vdupq_n_u32(ps);
                            let h = ptrs.flat_ext_hashes_v;
                            let ix = veorq_u32(h, vps);
                            vst1q_u32(next_state.ext_idx.as_mut_ptr(), ix);
                            pf_ptr!(
                                *ptrs.ext.get_unchecked(0),
                                vgetq_lane_u32::<0>(ix) as usize
                            );
                            pf_ptr!(
                                *ptrs.ext.get_unchecked(1),
                                vgetq_lane_u32::<1>(ix) as usize
                            );
                            pf_ptr!(
                                *ptrs.ext.get_unchecked(2),
                                vgetq_lane_u32::<2>(ix) as usize
                            );
                        }
                        #[cfg(not(target_arch = "aarch64"))]
                        {
                            macro_rules! pf_ext16 {
                                ($e:expr) => {{
                                    let idx =
                                        (*self.flat_ext_hashes.get_unchecked($e) ^ ps) as usize;
                                    next_state.ext_idx[$e] = idx as u32;
                                    pf_ptr!(*ptrs.ext.get_unchecked($e), idx);
                                }};
                            }
                            pf_ext16!(0);
                            pf_ext16!(1);
                            pf_ext16!(2);
                        }
                    }
                    if EXTRA {
                        let idx = (ptrs.extra_hash1 ^ ps) as usize;
                        next_state.extra_idx[0] = idx as u32;
                        pf_ptr!(*ptrs.extra.get_unchecked(0), idx);
                    }
                }
            } else {
                unsafe {
                    macro_rules! pf_slot {
                        ($p:expr, $idx:expr) => {{
                            if !CACHED
                                && !FUSED
                                && !(CACHE_RM
                                    && !SMALL
                                    && !EXT
                                    && cfg!(target_arch = "aarch64"))
                            {
                                let ptr = ($p as *const u16).add($idx) as *const u32;
                                crate::tables::prefetch_l1_ptr_nomem(ptr);
                            }
                        }};
                    }
                    #[cfg(target_arch = "aarch64")]
                    let vps = {
                        use std::arch::aarch64::*;
                        vdupq_n_u32(ps)
                    };
                    #[cfg(target_arch = "aarch64")]
                    {
                        use std::arch::aarch64::*;
                        macro_rules! pf_ptr {
                            ($p:expr, $idx:expr) => {{
                                let ptr = ($p as *const u16).add($idx) as *const u32;
                                crate::tables::prefetch_l1_ptr_nomem(ptr);
                            }};
                        }
                        next_state.idx[0] = raw;
                        let i0 = veorq_u32(ptrs.dense_large_v, vps);
                        vst1q_u32(next_state.idx.as_mut_ptr().add(1), i0);
                        let i5 = ptrs.dense_h13 ^ ps;
                        next_state.idx[5] = i5 as u32;
                        pf_slot!(*ptrs.ct.get_unchecked(1), vgetq_lane_u32::<0>(i0) as usize);
                        pf_slot!(*ptrs.ct.get_unchecked(2), vgetq_lane_u32::<1>(i0) as usize);
                        pf_slot!(*ptrs.ct.get_unchecked(3), vgetq_lane_u32::<2>(i0) as usize);
                        pf_slot!(*ptrs.ct.get_unchecked(4), vgetq_lane_u32::<3>(i0) as usize);
                        pf_slot!(*ptrs.ct.get_unchecked(5), i5 as usize);
                    }
                    #[cfg(not(target_arch = "aarch64"))]
                    {
                        next_state.idx[0] = raw;
                        for a in 1..6usize {
                            let idx = (self.dense_hashes[a] ^ ps) as usize;
                            next_state.idx[a] = idx as u32;
                            pf_slot!(*ptrs.ct.get_unchecked(a), idx);
                        }
                    }
                    if EXTRA {
                        let idx = (ptrs.extra_hash2 ^ ps) as usize;
                        next_state.extra_idx[2] = idx as u32;
                        pf_slot!(*ptrs.extra.get_unchecked(2), idx);
                    }
                }
            }
        }
        }


        {
            let idx = state.idx.as_ptr();
            let target12 = (bit * 4095) as u16;
            if SMALL {
                let ct0 = ptrs.ct[0];
                let ct4 = ptrs.ct[4];
                let i0 = state.idx[0] as usize;
                let i4 = state.idx[4] as usize;
                let ext = ptrs.ext.as_ptr();
                let extra = ptrs.extra[0];
                let ix = state.extra_idx[0] as usize;
                unsafe {
                    if bitpos >= 4 {
                        if extra_on {
                            #[cfg(target_arch = "x86_64")]
                            if AVX {
                                crate::x86simd::compact_update_small_high6(
                                    ptrs.ct.as_ptr(),
                                    i0,
                                    i4,
                                    ext,
                                    state.ext_idx.as_ptr(),
                                    extra,
                                    ix,
                                    target12,
                                    sched.as_ptr(),
                                );
                            } else {
                                Compact16::update_alt2_small_high6::<CACHED>(
                                    ct0,
                                    i0,
                                    ct4,
                                    i4,
                                    ext,
                                    state.ext_idx.as_ptr(),
                                    extra,
                                    ix,
                                    target12,
                                    sched,
                                );
                            }
                            #[cfg(not(target_arch = "x86_64"))]
                            Compact16::update_alt2_small_high6::<CACHED>(
                                ct0,
                                i0,
                                ct4,
                                i4,
                                ext,
                                state.ext_idx.as_ptr(),
                                extra,
                                ix,
                                target12,
                                sched,
                            );
                        } else {
                            #[cfg(target_arch = "x86_64")]
                            if AVX {
                                crate::x86simd::compact_update_small_high5(
                                    ptrs.ct.as_ptr(),
                                    i0,
                                    i4,
                                    ext,
                                    state.ext_idx.as_ptr(),
                                    target12,
                                    sched.as_ptr(),
                                );
                            } else {
                                Compact16::update_alt2_small_high5::<CACHED>(
                                    ct0,
                                    i0,
                                    ct4,
                                    i4,
                                    ext,
                                    state.ext_idx.as_ptr(),
                                    target12,
                                    sched,
                                );
                            }
                            #[cfg(not(target_arch = "x86_64"))]
                            Compact16::update_alt2_small_high5::<CACHED>(
                                ct0,
                                i0,
                                ct4,
                                i4,
                                ext,
                                state.ext_idx.as_ptr(),
                                target12,
                                sched,
                            );
                        }
                    } else if extra_on {
                        Compact16::update_alt2_small_low3::<CACHED>(
                            ct0, i0, ct4, i4, extra, ix, target12, sched,
                        );
                    } else {
                        Compact16::update_alt2_small_low2::<CACHED>(
                            ct0, i0, ct4, i4, target12, sched,
                        );
                    }
                }
            } else if ext {
                let ct = ptrs.ct.as_ptr();
                let ctxa = ptrs.ctxa;
                if extra_on {
                    unsafe {
                        #[cfg(target_arch = "x86_64")]
                        if AVX {
                            crate::x86simd::compact_update_eight_ptrs(
                                ct,
                                ctxa,
                                *ptrs.extra.get_unchecked(2),
                                idx,
                                pd_idx_a,
                                *state.extra_idx.get_unchecked(2) as usize,
                                target12,
                                sched.as_ptr(),
                            );
                        } else {
                            Compact16::update_alt2_eight_ptrs::<CACHED>(
                                ct,
                                ctxa,
                                *ptrs.extra.get_unchecked(2),
                                idx,
                                pd_idx_a,
                                *state.extra_idx.get_unchecked(2) as usize,
                                target12,
                                sched,
                            );
                        }
                        #[cfg(not(target_arch = "x86_64"))]
                        Compact16::update_alt2_eight_ptrs::<CACHED>(
                            ct,
                            ctxa,
                            *ptrs.extra.get_unchecked(2),
                            idx,
                            pd_idx_a,
                            *state.extra_idx.get_unchecked(2) as usize,
                            target12,
                            sched,
                        );
                    }
                } else {
                    unsafe {
                        #[cfg(target_arch = "x86_64")]
                        if AVX {
                            crate::x86simd::compact_update_seven_ptrs(
                                ct,
                                ctxa,
                                idx,
                                pd_idx_a,
                                target12,
                                sched.as_ptr(),
                            );
                        } else {
                            Compact16::update_alt2_seven_ptrs::<CACHED>(
                                ct,
                                ctxa,
                                idx,
                                pd_idx_a,
                                target12,
                                sched,
                            );
                        }
                        #[cfg(not(target_arch = "x86_64"))]
                        Compact16::update_alt2_seven_ptrs::<CACHED>(
                            ct,
                            ctxa,
                            idx,
                            pd_idx_a,
                            target12,
                            sched,
                        );
                    }
                }
            } else if extra_on {
                // Fold the extra context into the same seven-lane compact
                // update instead of running a second single-lane update.
                unsafe {
                    let extra = *ptrs.extra.get_unchecked(2);
                    let idxe = *state.extra_idx.get_unchecked(2) as usize;
                    #[cfg(target_arch = "x86_64")]
                    if AVX {
                        crate::x86simd::compact_update_seven_ptrs(
                            ptrs.ct.as_ptr(),
                            extra,
                            idx,
                            idxe,
                            target12,
                            sched.as_ptr(),
                        );
                    } else {
                        Compact16::update_alt2_seven_ptrs::<CACHED>(
                            ptrs.ct.as_ptr(),
                            extra,
                            idx,
                            idxe,
                            target12,
                            sched,
                        );
                    }
                    #[cfg(not(target_arch = "x86_64"))]
                    Compact16::update_alt2_seven_ptrs::<CACHED>(
                        ptrs.ct.as_ptr(),
                        extra,
                        idx,
                        idxe,
                        target12,
                        sched,
                    );
                }
            } else {
                unsafe {
                    #[cfg(target_arch = "x86_64")]
                    if AVX {
                        crate::x86simd::compact_update_six_ptrs(
                            ptrs.ct.as_ptr(),
                            ptrs.ct.as_ptr().add(3),
                            idx,
                            idx.add(3),
                            target12,
                            sched.as_ptr(),
                        );
                    } else {
                        Compact16::update_alt2_six_ptrs::<CACHED>(
                            ptrs.ct.as_ptr(),
                            ptrs.ct.as_ptr().add(3),
                            idx,
                            idx.add(3),
                            target12,
                            sched,
                        );
                    }
                    #[cfg(not(target_arch = "x86_64"))]
                    Compact16::update_alt2_six_ptrs::<CACHED>(
                        ptrs.ct.as_ptr(),
                        ptrs.ct.as_ptr().add(3),
                        idx,
                        idx.add(3),
                        target12,
                        sched,
                    );
                }
            }
        }
        let _ = target;
        if !SMALL {
            unsafe {
                let idx = res_idx;
                let s = if FUSED || CACHED { res_raw } else { *res_slots.add(idx) };
                let p = (s & 0xffff) as i32;
                let n = s >> 16;
                let word = *res_upd.add(n as usize);
                let shift = (word & 0xff) as i32;
                let d = (target - p) >> shift;
                let carry = word & 0x0001_0000;
                *res_slots.add(idx) = s.wrapping_add(d as u32).wrapping_add(carry);
            }
        }
        #[cfg(target_arch = "aarch64")]
        if !FUSED && !CACHED {
            if CACHE_RM && !SMALL && !EXT {
                unsafe {
                    flat_rm_large_mass_update::<false>(rm_cache, bit);
                }
            } else {
                unsafe {
                    use std::arch::aarch64::*;
                    {
                        let up = self.flat_rm_upper.as_ptr();
                        let ulo = vld1q_u16(up);
                        let u0 = vmovl_u16(vget_low_u16(ulo));
                        let u1 = vmovl_u16(vget_high_u16(ulo));
                        let m0 = vld1q_u32(self.flat_rm_mass.as_ptr());
                        let m1 = vld1q_u32(self.flat_rm_mass.as_ptr().add(4));
                        let d0 = vsubq_u32(m0, u0);
                        let d1 = vsubq_u32(m1, u1);
                        let mask = vdupq_n_u32(0u32.wrapping_sub(bit));
                        let n0 = vbslq_u32(mask, u0, d0);
                        let n1 = vbslq_u32(mask, u1, d1);
                        vst1q_u32(self.flat_rm_mass.as_mut_ptr(), n0);
                        vst1q_u32(self.flat_rm_mass.as_mut_ptr().add(4), n1);
                        if ext {
                            let off = 8usize;
                            let u2 = vmovl_u16(vget_low_u16(vld1q_u16(up.add(off))));
                            let m2 = vld1q_u32(self.flat_rm_mass.as_ptr().add(off));
                            let d2 = vsubq_u32(m2, u2);
                            let n2 = vbslq_u32(mask, u2, d2);
                            vst1q_u32(self.flat_rm_mass.as_mut_ptr().add(off), n2);
                        }
                    }
                }
            }
        }
        #[cfg(not(target_arch = "aarch64"))]
        if CACHED {
            if BP < 7 {
                unsafe {
                    #[cfg(target_arch = "x86_64")]
                    if AVX {
                        let cache = &mut *rm_cache;
                        if SMALL || ext {
                            // Combined with the RM interval advance below.
                        } else {
                            crate::x86simd::rm_mass_update::<8>(
                                cache.mass.as_mut_ptr(),
                                cache.upper.as_ptr(),
                                bit,
                            );
                        }
                    } else {
                        let rm_maps = if SMALL { 6usize } else { 8usize };
                        let cache = &mut *rm_cache;
                        for a in 0..rm_maps {
                            let upper = *cache.upper.get_unchecked(a) as u32;
                            let old = *cache.mass.get_unchecked(a);
                            *cache.mass.get_unchecked_mut(a) = if bit != 0 {
                                upper
                            } else {
                                old - upper
                            };
                        }
                    }
                    #[cfg(not(target_arch = "x86_64"))]
                    {
                        let rm_maps = if SMALL { 6usize } else { 8usize };
                        let cache = &mut *rm_cache;
                        for a in 0..rm_maps {
                            let upper = *cache.upper.get_unchecked(a) as u32;
                            let old = *cache.mass.get_unchecked(a);
                            *cache.mass.get_unchecked_mut(a) = if bit != 0 {
                                upper
                            } else {
                                old - upper
                            };
                        }
                    }
                }
            }
        } else {
            unsafe {
                #[cfg(target_arch = "x86_64")]
                if AVX {
                    if FUSED && !CACHED && (SMALL || ext) {
                        // Combined with fused RM prediction/update.
                    } else if SMALL {
                        crate::x86simd::rm_mass_update::<6>(
                            self.flat_rm_mass.as_mut_ptr(),
                            self.flat_rm_upper.as_ptr(),
                            bit,
                        );
                    } else if ext {
                        crate::x86simd::rm_mass_update::<8>(
                            self.flat_rm_mass.as_mut_ptr(),
                            self.flat_rm_upper.as_ptr(),
                            bit,
                        );
                    } else {
                        crate::x86simd::rm_mass_update::<8>(
                            self.flat_rm_mass.as_mut_ptr(),
                            self.flat_rm_upper.as_ptr(),
                            bit,
                        );
                    }
                } else {
                    let rm_maps = if SMALL { 6usize } else { 8usize };
                    for a in 0..rm_maps {
                        let upper = *self.flat_rm_upper.get_unchecked(a) as u32;
                        let old = *self.flat_rm_mass.get_unchecked(a);
                        *self.flat_rm_mass.get_unchecked_mut(a) = if bit != 0 {
                            upper
                        } else {
                            old - upper
                        };
                    }
                }
                #[cfg(not(target_arch = "x86_64"))]
                {
                    let rm_maps = if SMALL { 6usize } else { 8usize };
                    for a in 0..rm_maps {
                        let upper = *self.flat_rm_upper.get_unchecked(a) as u32;
                        let old = *self.flat_rm_mass.get_unchecked(a);
                        *self.flat_rm_mass.get_unchecked_mut(a) = if bit != 0 {
                            upper
                        } else {
                            old - upper
                        };
                    }
                }
            }
        }
        #[cfg(target_arch = "x86_64")]
        if AVX
            && (FUSED || CACHED)
            && BP < 7
            && (SMALL || ext)
            && !(
                ((SMALL || ext) && FUSED && !CACHED)
                    || ((SMALL || ext) && CACHED && !FUSED)
            )
        {
            unsafe {
                let rows = (self as *const Self as *const usize).add(32);
                let h = 64u16 >> BP;
                let rm_ptr = &mut rm_cache.rm
                    as *mut crate::x86simd::RmCacheState;
                let (mass_ptr, upper_ptr) = if CACHED {
                    (
                        rm_cache.mass.as_mut_ptr(),
                        rm_cache.upper.as_ptr(),
                    )
                } else {
                    (
                        self.flat_rm_mass.as_mut_ptr(),
                        self.flat_rm_upper.as_ptr(),
                    )
                };
                if SMALL {
                    crate::x86simd::rm_mass_advance_small(
                        mass_ptr, upper_ptr, rm_ptr, rows, bit, h,
                    );
                } else {
                    crate::x86simd::rm_mass_advance_large_ext(
                        mass_ptr, upper_ptr, rm_ptr, rows, bit, h,
                    );
                }
            }
        }
        if CACHED && !SMALL {
            if bitpos < 7 {
                let pb = next_prefix & 255;
                let ps = unsafe { *self.salts.get_unchecked(pb as usize) } as u32;
                #[cfg(not(target_arch = "aarch64"))]
                let raw = ptrs.direct_base | (pb << 8);

                unsafe {
                    macro_rules! pf_slot {
                        ($p:expr, $idx:expr) => {{
                            if !CACHED
                                && !FUSED
                                && !(CACHE_RM
                                    && !SMALL
                                    && !EXT
                                    && cfg!(target_arch = "aarch64"))
                            {
                                let ptr = ($p as *const u16).add($idx) as *const u32;
                                crate::tables::prefetch_l1_ptr_nomem(ptr);
                            }
                        }};
                    }
                    #[cfg(target_arch = "aarch64")]
                    let vps = {
                        use std::arch::aarch64::*;
                        vdupq_n_u32(ps)
                    };
                    #[cfg(target_arch = "aarch64")]
                    {
                        use std::arch::aarch64::*;
                        macro_rules! pf_ptr {
                            ($p:expr, $idx:expr) => {{
                                let ptr = ($p as *const u16).add($idx) as *const u32;
                                crate::tables::prefetch_l1_ptr_nomem(ptr);
                            }};
                        }
                        state.idx[0] = pb << 8;
                        let i0 = veorq_u32(ptrs.dense_large_v, vps);
                        vst1q_u32(state.idx.as_mut_ptr().add(1), i0);
                        let i5 = ptrs.dense_h13 ^ ps;
                        state.idx[5] = i5 as u32;
                        pf_slot!(*ptrs.ct.get_unchecked(1), vgetq_lane_u32::<0>(i0) as usize);
                        pf_slot!(*ptrs.ct.get_unchecked(2), vgetq_lane_u32::<1>(i0) as usize);
                        pf_slot!(*ptrs.ct.get_unchecked(3), vgetq_lane_u32::<2>(i0) as usize);
                        pf_slot!(*ptrs.ct.get_unchecked(4), vgetq_lane_u32::<3>(i0) as usize);
                        pf_slot!(*ptrs.ct.get_unchecked(5), i5 as usize);
                    }
                    #[cfg(not(target_arch = "aarch64"))]
                    {
                        state.idx[0] = raw;
                        for a in 1..6usize {
                            let idx = (self.dense_hashes[a] ^ ps) as usize;
                            state.idx[a] = idx as u32;
                            pf_slot!(*ptrs.ct.get_unchecked(a), idx);
                        }
                    }
                    if EXTRA {
                        let idx = (ptrs.extra_hash2 ^ ps) as usize;
                        state.extra_idx[2] = idx as u32;
                        pf_slot!(*ptrs.extra.get_unchecked(2), idx);
                    }
                }

            }
        }
        if !CACHED || SMALL {
            *state = next_state;
        }
    }

    #[inline(always)]
    fn update_flat_top5<
        const SMALL: bool,
        const EXTRA: bool,
        const BP: usize,
        const EXT: bool,
        const FUSED: bool,
        const AVX: bool,
    >(
        &mut self,
        bit: u32,
        sched: &'static [u8; 16],
    ) {
        let bitpos = if BP < 8 { BP as u32 } else { self.bitpos };
        if !FUSED {
            let next_prefix = (self.prefix << 1) | bit;
            let ptrs = self.flat_table_ptrs::<SMALL>();
            let mut state = self.flat_bit_state();
            let mut rm_cache = FlatRmCache::zero();
            self.update_flat_contexts::<SMALL, EXTRA, BP, EXT, false, false, AVX, false>(
                bit,
                bitpos,
                next_prefix,
                self.flat_res_idx,
                0,
                self.pd_idx_a,
                self.res_slots_ptr,
                self.res_update_row,
                &mut state,
                &ptrs,
                &mut rm_cache,
                sched,
            );
            self.store_flat_bit_state(&state);
            self.prefix = next_prefix;
            self.bitpos = bitpos + 1;
        }
        let n_mix = if SMALL { 8usize } else { 20usize };
        let view = unsafe { self.inputs.get_unchecked(..n_mix) };
        let flat_act0 = self.flat_act;
        let m1 = &mut self.mixer;
        let _ = n_mix;
        if SMALL {
            if !FUSED {
                let p1 = self.m1_row;
                let p3 = self.m3_row;
                let pr_a = m1.pr;
                let pr_b = unsafe { self.mixer3.as_ref().unwrap_unchecked().pr };
                let s1 = m1.bump_use_count_lr_exp_small();
                let m3 = unsafe { self.mixer3.as_mut().unwrap_unchecked() };
                let s3 = m3.bump_use_count_lr_exp_small();
                Mixer::update_two_n16_shift_raw(p1, p3, pr_a, pr_b, bit, view, s1, s3);
            }
        } else if FUSED {
            // Mixer weights were updated in the fused prediction step.
        } else {
            let _s1 = 11;
            let m2 = unsafe { self.mixer_pred.as_mut().unwrap_unchecked() };
            let s2_base = m2.bump_use_count_lr_large();
            let s2 = if !EXT && flat_act0 != 0 && s2_base >= 12 {
                s2_base - 1
            } else {
                s2_base
            };
            let pr_a = m1.pr;
            let pr_b = m2.pr;
            let pr_c = unsafe { self.mixer3.as_ref().unwrap_unchecked().pr };
            let p1 = self.m1_row;
            let p2 = self.m2_row;
            let p3 = self.m3_row;
            #[cfg(target_arch = "x86_64")]
            if AVX {
                unsafe {
                    crate::x86simd::mixer_update_three_n24_large_shift_raw(
                        p1,
                        p2,
                        p3,
                        pr_a,
                        pr_b,
                        pr_c,
                        bit,
                        view.as_ptr(),
                        s2,
                    );
                }
            } else {
                Mixer::update_three_n24_large_shift_raw(
                    p1, p2, p3, pr_a, pr_b, pr_c, bit, view, s2,
                );
            }
            #[cfg(not(target_arch = "x86_64"))]
            Mixer::update_three_n24_large_shift_raw(
                p1, p2, p3, pr_a, pr_b, pr_c, bit, view, s2,
            );
        }
        if !FUSED {
            let logits = self.flat_logits.as_ptr();
            let mout = unsafe { self.mixer_out.as_mut().unwrap_unchecked() };
            let sh = if SMALL {
                let uses = mout.bump_use_count_sel();
                if uses <= 2048 { 12 } else { 13 }
            } else {
                13
            };
            if SMALL {
                let wp = self.mout_row;
                if bitpos >= 4 {
                    let slice = unsafe { std::slice::from_raw_parts(logits, 5) };
                    let wq = self.m2_row;
                    mout.update_n5_dual_shift_at(wp, wq, bit, slice, sh);
                } else {
                    let slice = unsafe { std::slice::from_raw_parts(logits, 2) };
                    mout.update_n5_lo2_shift_at(wp, bit, slice, sh);
                }
            } else {
                let slice = unsafe { std::slice::from_raw_parts(logits, 4) };
                let wp = self.mout_row;
                mout.update_n4_shift_at(wp, bit, slice, sh);
            }
        }
    }

    /// True when the full flat-top5 model can take the fused encode path.
    #[inline(always)]
    #[cfg(feature = "encoder")]
pub fn flat_full_fast(&self) -> bool {
        true
    }

    #[inline(always)]
    fn flat_table_ptrs<const SMALL: bool>(&self) -> FlatTablePtrs {
        FlatTablePtrs {
            ct: self.ct_mut_ptrs,
            ext: self.ext_mut_ptrs,
            extra: self.extra_mut_ptrs,
            ctxa: self.ctx_a_slots_mut,
            direct_base: self.direct_base,
            mask0: self.flat_masks[0],
            extra_hash1: self.extra_hashes[1],
            extra_hash2: self.extra_hashes[2],
            #[cfg(target_arch = "aarch64")]
            flat_ext_hashes_v: unsafe {
                std::arch::aarch64::vld1q_u32(self.flat_ext_hashes.as_ptr())
            },
            #[cfg(target_arch = "aarch64")]
            dense_large_v: unsafe {
                std::arch::aarch64::vld1q_u32(self.dense_hashes.as_ptr().add(1))
            },
            dense_h13: if SMALL {
                self.dense_hashes[4]
            } else {
                self.dense_hashes[5]
            },
        }
    }

    #[inline(always)]
    fn load_flat_mixer_cache(&self) -> FlatMixerCache {
        #[cfg(target_arch = "aarch64")]
        unsafe {
            use std::arch::aarch64::*;
            let p = self.mixer.row_ptr(self.mix_gate, 20);
            let (pa0, pa1, pa2, pa3) = load_mixer_quad_v4(p);
            let mix_ch = self.ch.min(2);
            let ch_shift_m3 = mix_ch * (256 * 9);
            let ch_shift_out = mix_ch << 15;
            let left_hi = self.sel3_base;
            let tile_q = self.flat_out_q as usize;
            FlatMixerCache {
                pa: [pa0, pa1, pa2, pa3, vld1q_s32(p.add(16))],
                m1_base: std::ptr::null_mut(),
                m2_row: std::ptr::null_mut(),
                m3_base: self
                    .mixer3
                    .as_ref()
                    .unwrap_unchecked()
                    .row_base_ptr()
                    .add((ch_shift_m3 + left_hi * 256) * 20),
                mout_base: self
                    .mixer_out
                    .as_ref()
                    .unwrap_unchecked()
                    .row_base_ptr()
                    .add((ch_shift_out + tile_q * 256) * 4),
                uses2: std::ptr::null_mut(),
                small_out_base: 0,
                large_s2: 0,
            }
        }
        #[cfg(not(target_arch = "aarch64"))]
        unsafe {
            let mix_ch = self.ch.min(2);
            let ch_shift_m3 = mix_ch * (256 * 9);
            let ch_shift_out = mix_ch << 15;
            let left_hi = self.sel3_base;
            let tile_q = self.flat_out_q as usize;
            FlatMixerCache {
                pa: [0; 1],
                m1_base: std::ptr::null_mut(),
                m2_row: std::ptr::null_mut(),
                m3_base: self
                    .mixer3
                    .as_ref()
                    .unwrap_unchecked()
                    .row_base_ptr()
                    .add((ch_shift_m3 + left_hi * 256) * 20),
                mout_base: self
                    .mixer_out
                    .as_ref()
                    .unwrap_unchecked()
                    .row_base_ptr()
                    .add((ch_shift_out + tile_q * 256) * 4),
                uses2: std::ptr::null_mut(),
                small_out_base: 0,
                large_s2: 0,
            }
        }
    }

    #[inline(always)]
    #[cfg(feature = "decoder")]
fn load_flat_decode_mixer_cache<const SMALL: bool>(&mut self) -> FlatMixerCache {
        let mut cache = FlatMixerCache::zero();
        unsafe {
            if SMALL {
                cache.m1_base = self
                    .mixer
                    .row_base_ptr()
                    .add(small_main_row_base(self.mix_gate, self.src_cache.med) * 8);
                cache.m3_base = self
                    .mixer3
                    .as_ref()
                    .unwrap_unchecked()
                    .row_base_ptr()
                    .add(self.sel3_base * 8);
                cache.mout_base = self
                    .mixer_out
                    .as_ref()
                    .unwrap_unchecked()
                    .row_base_ptr();
            } else {
                cache.m1_base = self.mixer.row_base_ptr();
                #[cfg(not(target_arch = "aarch64"))]
                {
                    cache.m1_base = self.mixer.row_ptr_mut(self.mix_gate, 20);
                }
                let mp = self.mixer_pred.as_ref().unwrap_unchecked();
                cache.uses2 = mp.uses_raw_ptr();
                cache.m2_row = mp
                    .row_base_ptr()
                    .add(self.sel2_base * 20);
                #[cfg(target_arch = "aarch64")]
                {
                    use std::arch::aarch64::*;
                    let p = self.mixer.row_ptr(self.mix_gate, 20);
                    let (pa0, pa1, pa2, pa3) = load_mixer_quad_v4(p);
                    cache.pa = [pa0, pa1, pa2, pa3, vld1q_s32(p.add(16))];
                }
                let mix_ch = self.ch.min(2);
                let ch_shift_m3 = mix_ch * (256 * 9);
                let ch_shift_out = mix_ch << 15;
                let left_hi = self.sel3_base;
                let tile_q = self.flat_out_q as usize;
                cache.m3_base = self
                    .mixer3
                    .as_ref()
                    .unwrap_unchecked()
                    .row_base_ptr()
                    .add((ch_shift_m3 + left_hi * 256) * 20);
                cache.mout_base = self
                    .mixer_out
                    .as_ref()
                    .unwrap_unchecked()
                    .row_base_ptr()
                    .add((ch_shift_out + tile_q * 256) * 4);
                cache.large_s2 = self
                    .mixer_pred
                    .as_mut()
                    .unwrap_unchecked()
                    .bump_use_count_lr_large_block(self.sel2_base);
            }
        }
        cache
    }

    #[inline(always)]
    #[cfg(feature = "encoder")]
fn load_flat_large_encoded_mixer_cache(&mut self) -> FlatMixerCache {
        let mut cache = self.load_flat_mixer_cache();
        unsafe {
            cache.m1_base = self.mixer.row_base_ptr();
            #[cfg(not(target_arch = "aarch64"))]
            {
                cache.m1_base = self.mixer.row_ptr_mut(self.mix_gate, 20);
            }
            cache.m2_row = self
                .mixer_pred
                .as_ref()
                .unwrap_unchecked()
                .row_base_ptr()
                .add(self.sel2_base * 20);
        }
        cache.large_s2 = unsafe {
            self.mixer_pred
                .as_mut()
                .unwrap_unchecked()
                .bump_use_count_lr_large_block(self.sel2_base)
        };
        cache
    }

    #[inline(always)]
    fn load_flat_small_fused_mixer_cache(&mut self) -> FlatMixerCache {
        let mut cache = FlatMixerCache::zero();
        unsafe {
            cache.m1_base = self.mixer.row_base_ptr().add(small_main_row_base(self.mix_gate, self.src_cache.med) * 8);
            cache.m3_base = self
                .mixer3
                .as_ref()
                .unwrap_unchecked()
                .row_base_ptr()
                .add((self.sel3_base >> 3) * (256 * 8));
            cache.mout_base = self.mixer_out.as_ref().unwrap_unchecked().row_base_ptr();
            cache.m2_row = self.mixer_pred.as_ref().unwrap_unchecked().row_base_ptr()
                .add(small_pred_base_row(self.mix_gate, self.src_cache.med) * 8);
        }
        let mout = unsafe { self.mixer_out.as_mut().unwrap_unchecked() };
        let out_base = mout.backoff_sel_small_block(self.out_fine_base, self.out_coarse_base);
        cache.small_out_base = out_base;
        cache
    }

    #[inline(always)]
    fn load_flat_rm_cache_small(&self) -> FlatRmCache {
        #[cfg(target_arch = "aarch64")]
        unsafe {
            use std::arch::aarch64::*;
            let m0 = vld1q_u32(self.flat_rm_mass.as_ptr());
            let m1 = vld1q_u32(self.flat_rm_mass.as_ptr().add(4));
            let m2 = vld1q_u32(self.flat_rm_mass.as_ptr().add(8));
            FlatRmCache {
                mass: [m0, m1, m2],
                mass_lo: vdupq_n_u16(0),
                preds: [
                    vld1q_u32(self.flat_rm_preds.as_ptr() as *const u32),
                    vld1q_u32(self.flat_rm_preds.as_ptr().add(4) as *const u32),
                    vld1q_u32(self.flat_rm_preds.as_ptr().add(8) as *const u32),
                ],
                r0v_lo: vcombine_u16(vmovn_u32(m0), vmovn_u32(m1)),
                r0v_hi: vcombine_u16(vmovn_u32(m2), vmovn_u32(vdupq_n_u32(0))),
                upper_lo: vdupq_n_u16(0),
                upper_hi: vdupq_n_u16(0),
                s: vdupq_n_s16(0),
                l: vdupq_n_u16(0),
                r: vdupq_n_u16(0),
                r0: vdupq_n_u16(0),
                s_hi: vdupq_n_s16(0),
                l_hi: vdupq_n_u16(0),
                r_hi: vdupq_n_u16(0),
                r0_hi: vdupq_n_u16(0),
            }
        }
        #[cfg(not(target_arch = "aarch64"))]
        {
            let mut preds = [0u32; 16];
            for i in 0..16usize {
                preds[i] = self.flat_rm_preds[i] as u32;
            }
            FlatRmCache {
                mass: self.flat_rm_mass,
                preds,
                upper: [0; 16],
                rm: crate::x86simd::RmCacheState::zero(),
            }
        }
    }

    #[inline(always)]
    fn load_flat_rm_r0_only(&self) -> FlatRmCache {
        #[cfg(target_arch = "aarch64")]
        unsafe {
            use std::arch::aarch64::*;
            let z = vdupq_n_u32(0);
            let m0 = vld1q_u32(self.flat_rm_mass.as_ptr());
            let m1 = vld1q_u32(self.flat_rm_mass.as_ptr().add(4));
            let m2 = vld1q_u32(self.flat_rm_mass.as_ptr().add(8));
            FlatRmCache {
                mass: [m0, m1, m2],
                mass_lo: vdupq_n_u16(0),
                preds: [z; 3],
                r0v_lo: vcombine_u16(vmovn_u32(m0), vmovn_u32(m1)),
                r0v_hi: vcombine_u16(vmovn_u32(m2), vmovn_u32(z)),
                upper_lo: vdupq_n_u16(0),
                upper_hi: vdupq_n_u16(0),
                s: vdupq_n_s16(0),
                l: vdupq_n_u16(0),
                r: vdupq_n_u16(0),
                r0: vdupq_n_u16(0),
                s_hi: vdupq_n_s16(0),
                l_hi: vdupq_n_u16(0),
                r_hi: vdupq_n_u16(0),
                r0_hi: vdupq_n_u16(0),
            }
        }
        #[cfg(not(target_arch = "aarch64"))]
        {
            FlatRmCache {
                mass: [0; 16],
                preds: [0; 16],
                upper: [0; 16],
                rm: crate::x86simd::RmCacheState::zero(),
            }
        }
    }

    #[inline(always)]
    #[cfg(any(feature = "encoder", feature = "decoder"))]
fn load_flat_rm_cache_decode<const SMALL: bool>(&self) -> FlatRmCache {
        #[cfg(target_arch = "aarch64")]
        unsafe {
            use std::arch::aarch64::*;
            let z = vdupq_n_u32(0);
            let m0 = vld1q_u32(self.flat_rm_mass.as_ptr());
            let m1 = vld1q_u32(self.flat_rm_mass.as_ptr().add(4));
            let m2 = if SMALL {
                z
            } else {
                vld1q_u32(self.flat_rm_mass.as_ptr().add(8))
            };
            FlatRmCache {
                mass: [m0, m1, m2],
                mass_lo: if SMALL {
                    vcombine_u16(vmovn_u32(m0), vmovn_u32(m1))
                } else {
                    vdupq_n_u16(0)
                },
                preds: if SMALL {
                    [
                        vld1q_u32(self.flat_rm_preds.as_ptr() as *const u32),
                        vld1q_u32(self.flat_rm_preds.as_ptr().add(4) as *const u32),
                        vld1q_u32(self.flat_rm_preds.as_ptr().add(8) as *const u32),
                    ]
                } else {
                    [z; 3]
                },
                r0v_lo: vcombine_u16(vmovn_u32(m0), vmovn_u32(m1)),
                r0v_hi: vcombine_u16(vmovn_u32(m2), vmovn_u32(z)),
                upper_lo: vdupq_n_u16(0),
                upper_hi: vdupq_n_u16(0),
                s: vdupq_n_s16(0),
                l: vdupq_n_u16(0),
                r: vdupq_n_u16(0),
                r0: vdupq_n_u16(0),
                s_hi: vdupq_n_s16(0),
                l_hi: vdupq_n_u16(0),
                r_hi: vdupq_n_u16(0),
                r0_hi: vdupq_n_u16(0),
            }
        }
        #[cfg(not(target_arch = "aarch64"))]
        {
            let mut preds = [0u32; 16];
            if SMALL {
                for i in 0..16usize {
                    preds[i] = self.flat_rm_preds[i] as u32;
                }
            }
            FlatRmCache {
                mass: self.flat_rm_mass,
                preds,
                upper: [0; 16],
                rm: crate::x86simd::RmCacheState::zero(),
            }
        }
    }

    #[inline(always)]
    fn store_flat_mixer_cache(&mut self, cache: &FlatMixerCache) {
        #[cfg(target_arch = "aarch64")]
        unsafe {
            use std::arch::aarch64::*;
            let p = self.mixer.row_ptr_mut(self.mix_gate, 20);
            vst1q_s32_x4(
                p,
                int32x4x4_t(cache.pa[0], cache.pa[1], cache.pa[2], cache.pa[3]),
            );
            vst1q_s32(p.add(16), cache.pa[4]);
        }
        #[cfg(not(target_arch = "aarch64"))]
        {
            let _ = cache;
        }
    }

    #[inline(always)]
    fn flat_bit_state(&self) -> FlatBitState {
        FlatBitState {
            idx: self.idx,
            ext_idx: self.flat_ext_idx,
            extra_idx: self.extra_idx,
        }
    }

    #[inline(always)]
    fn store_flat_bit_state(&mut self, state: &FlatBitState) {
        self.idx = state.idx;
        self.flat_ext_idx = state.ext_idx;
        self.extra_idx = state.extra_idx;
    }

    #[inline(always)]
    #[cfg(feature = "decoder")]
fn decode_flat_full_byte_impl<
    const SMALL: bool,
    const EXT: bool,
    const EXTRA: bool,
    const DEFAULT_SCHED: bool,
    const AVX: bool,
>(
        &mut self,
        dec: &mut crate::arith::Decoder<'_>,
    ) -> u8 {
        let mut prefix = 1u32;
        let tblp: *const i16 = self.stretch_tbl.as_ptr();
        let tbl = self.stretch_tbl;
        let squash_tbl = self.mixer.squash_table();
        let res_pbyte = self.flat_res_pbyte;
        let res_bin = self.flat_bin_table;
        let res_base = self.flat_res_base;
        let res_slots = unsafe { self.res_slots_ptr.add(res_base) };
        let res_upd = self.res_update_row;
        let pd_base = (self.ch << 16) | self.pd_ctx_a as usize;
        let ch_shift = self.ch.min(2) << 15;
        let left_hi = self.sel3_base;
        let tile_q = self.flat_out_q as usize;
        let sel2_base = self.sel2_base;
        #[allow(unused_mut)]
        let mut ptrs = self.flat_table_ptrs::<SMALL>();
        // The high three bits of the decoded byte select the dense-table
        // salt group used from bit 5 onward. Predict them from the tile
        // predictor so the group's cache lines arrive before the serial
        // bit loop reaches them.
        let pred_group = 1 + ((self.flat_tile_pred >> 5) as u32);
        self.prefetch_flat_group::<SMALL, EXTRA, EXT>(pred_group << 5, &ptrs);
        #[cfg(target_arch = "aarch64")]
        if !SMALL {
            ptrs.ct[0] = unsafe { ptrs.ct[0].add(ptrs.direct_base as usize) };
        }
        #[cfg(target_arch = "aarch64")]
        if SMALL {
            let direct_masked = (ptrs.direct_base & ptrs.mask0) as usize;
            ptrs.ct[0] = unsafe { ptrs.ct[0].add(direct_masked) };
        }
        let mut state = self.flat_bit_state();
        #[cfg(target_arch = "aarch64")]
        if !SMALL {
            state.idx[0] = state.idx[0].wrapping_sub(ptrs.direct_base);
        }
        #[cfg(target_arch = "aarch64")]
        if SMALL {
            let direct_masked = ptrs.direct_base & ptrs.mask0;
            state.idx[0] = state.idx[0].wrapping_sub(direct_masked);
        }
        let mut mix_cache = if SMALL {
            self.load_flat_small_fused_mixer_cache()
        } else {
            self.load_flat_decode_mixer_cache::<false>()
        };
        let mut rm_cache = self.load_flat_rm_cache_decode::<SMALL>();
        let sched = if DEFAULT_SCHED {
            if SMALL { &crate::compact::SCHED_SMALL } else { &crate::compact::SCHED_LARGE }
        } else {
            self.active_sched
        };
        let mut prev_bit = 0u32;
        macro_rules! bit_step {
            ($k:expr) => {{
                let bit = self.predict_flat_top5::<SMALL, EXTRA, $k, EXT, false, true, AVX, false, false>(
                    prev_bit, prefix, 0, tblp, tbl, squash_tbl,
                    res_pbyte, res_bin, res_base, res_slots, res_upd,
                    pd_base, ch_shift, left_hi, tile_q, sel2_base,
                    &mut state, &ptrs, &mut mix_cache, &mut rm_cache,
                    sched, Some(&mut *dec),
                ) as u32;
                prefix = (prefix << 1) | bit;
                prev_bit = bit;
            }};
        }
        bit_step!(0);
        bit_step!(1);
        bit_step!(2);
        bit_step!(3);
        bit_step!(4);
        bit_step!(5);
        bit_step!(6);
        bit_step!(7);
        if !SMALL {
            self.store_flat_mixer_cache(&mix_cache);
        }
        (prefix & 0xff) as u8
    }

    #[inline(always)]
    #[cfg(feature = "decoder")]
pub fn decode_flat_full_byte<
    const SMALL: bool,
    const EXT: bool,
    const EXTRA: bool,
    const DEFAULT_SCHED: bool,
>(
        &mut self,
        dec: &mut crate::arith::Decoder<'_>,
    ) -> u8 {
        #[cfg(target_arch = "x86_64")]
        if self.avx2 {
            // SAFETY: runtime dispatch above confirmed AVX2 support.
            return unsafe {
                self.decode_flat_full_byte_avx2::<SMALL, EXT, EXTRA, DEFAULT_SCHED>(dec)
            };
        }
        self.decode_flat_full_byte_impl::<SMALL, EXT, EXTRA, DEFAULT_SCHED, false>(dec)
    }

    #[inline(never)]
    #[cfg(feature = "decoder")]
pub fn decode_flat_full_byte_outlined<
    const SMALL: bool,
    const EXT: bool,
    const EXTRA: bool,
    const DEFAULT_SCHED: bool,
>(
        &mut self,
        dec: &mut crate::arith::Decoder<'_>,
    ) -> u8 {
        #[cfg(target_arch = "x86_64")]
        if self.avx2 {
            // SAFETY: runtime dispatch above confirmed AVX2 support.
            return unsafe {
                self.decode_flat_full_byte_avx2::<SMALL, EXT, EXTRA, DEFAULT_SCHED>(dec)
            };
        }
        self.decode_flat_full_byte_impl::<SMALL, EXT, EXTRA, DEFAULT_SCHED, false>(dec)
    }

    #[cfg(all(target_arch = "x86_64", feature = "decoder"))]
    #[inline]
    #[target_feature(enable = "avx2")]
    unsafe fn decode_flat_full_byte_avx2<
        const SMALL: bool,
        const EXT: bool,
        const EXTRA: bool,
        const DEFAULT_SCHED: bool,
    >(
        &mut self,
        dec: &mut crate::arith::Decoder<'_>,
    ) -> u8 {
        self.decode_flat_full_byte_impl::<SMALL, EXT, EXTRA, DEFAULT_SCHED, true>(dec)
    }

    #[inline]
    #[cfg(feature = "encoder")]
pub fn encode_flat_full_byte_fast<
    const SMALL: bool,
    const EXT: bool,
    const EXTRA: bool,
    const DEFAULT_SCHED: bool,
>(
        &mut self,
        enc: &mut crate::arith::Encoder,
        byte: u8,
    ) {
        #[cfg(target_arch = "x86_64")]
        if self.avx2 {
            // SAFETY: runtime dispatch above confirmed AVX2 support.
            unsafe {
                self.encode_flat_full_byte_fast_avx2::<SMALL, EXT, EXTRA, DEFAULT_SCHED>(
                    enc, byte,
                );
            }
            return;
        }
        self.encode_flat_full_byte_fast_impl::<SMALL, EXT, EXTRA, DEFAULT_SCHED, false>(
            enc, byte,
        );
    }

    #[cfg(all(target_arch = "x86_64", feature = "encoder"))]
    #[inline]
    #[target_feature(enable = "avx2")]
    unsafe fn encode_flat_full_byte_fast_avx2<
        const SMALL: bool,
        const EXT: bool,
        const EXTRA: bool,
        const DEFAULT_SCHED: bool,
    >(
        &mut self,
        enc: &mut crate::arith::Encoder,
        byte: u8,
    ) {
        self.encode_flat_full_byte_fast_impl::<SMALL, EXT, EXTRA, DEFAULT_SCHED, true>(
            enc, byte,
        );
    }

    #[inline(always)]
    #[cfg(feature = "encoder")]
fn encode_flat_full_byte_fast_impl<
    const SMALL: bool,
    const EXT: bool,
    const EXTRA: bool,
    const DEFAULT_SCHED: bool,
    const AVX: bool,
>(
        &mut self,
        enc: &mut crate::arith::Encoder,
        byte: u8,
    ) {
        let mut probs = [0u16; 8];
        let mut prefix = 1;
        let tblp: *const i16 = if SMALL { self.stretch_tbl.as_ptr() } else { self.stretch_slot };
        let tbl = self.stretch_tbl;
        let squash_tbl = self.mixer.squash_table();
        let res_pbyte = self.flat_res_pbyte;
        let res_bin = self.flat_bin_table;
        let res_base = self.flat_res_base;
        let res_slots = self.res_slots_ptr;
        let res_upd = self.res_update_row;
        let pd_base = (self.ch << 16) | self.pd_ctx_a as usize;
        let ch_shift = self.ch.min(2) << 15;
        let left_hi = self.sel3_base;
        let tile_q = self.flat_out_q as usize;
        let sel2_base = self.sel2_base;
        let ptrs = self.flat_table_ptrs::<SMALL>();
        let mut state = self.flat_bit_state();
        let mut mix_cache = if SMALL {
            self.load_flat_small_fused_mixer_cache()
        } else {
            self.load_flat_large_encoded_mixer_cache()
        };
        let mut rm_cache = if SMALL {
            self.load_flat_rm_cache_small()
        } else {
            self.load_flat_rm_r0_only()
        };
        let sched = if DEFAULT_SCHED {
            if SMALL { &crate::compact::SCHED_SMALL } else { &crate::compact::SCHED_LARGE }
        } else {
            self.active_sched
        };
        self.prefetch_flat_byte::<SMALL, EXTRA, EXT>(byte, &ptrs);
        macro_rules! bit_step {
            ($k:expr) => {{
                let bit = ((byte >> (7 - $k)) & 1) as u32;
                let next_prefix = (prefix << 1) | bit;
                probs[$k] = self
                    .predict_flat_top5::<SMALL, EXTRA, $k, EXT, true, false, AVX, false, false>(
                        bit, prefix, next_prefix, tblp, tbl, squash_tbl,
                        res_pbyte, res_bin, res_base, res_slots, res_upd,
                        pd_base, ch_shift, left_hi, tile_q, sel2_base,
                        &mut state, &ptrs, &mut mix_cache, &mut rm_cache, sched, None,
                    ) as u16;
                self.update_flat_top5::<SMALL, EXTRA, $k, EXT, true, AVX>(bit, sched);
                prefix = next_prefix;
            }};
        }
        bit_step!(0);
        bit_step!(1);
        bit_step!(2);
        bit_step!(3);
        bit_step!(4);
        bit_step!(5);
        bit_step!(6);
        bit_step!(7);
        if !SMALL {
            self.store_flat_mixer_cache(&mix_cache);
            #[cfg(target_arch = "aarch64")]
            unsafe {
                use std::arch::aarch64::*;
                vst1q_u32(self.flat_rm_mass.as_mut_ptr(), rm_cache.mass[0]);
                vst1q_u32(self.flat_rm_mass.as_mut_ptr().add(4), rm_cache.mass[1]);
            }
        }
        enc.encode_byte_probs(byte, &probs);
    }

    /// Fused eight-bit encode for the flat-top5 path. Mirrors the codec bit
    /// loop exactly, including the optional forced terminal bit.
    #[inline]
    #[cfg(feature = "encoder")]
pub fn encode_flat_full_byte<const SMALL: bool, const EXT: bool, const EXTRA: bool>(
        &mut self,
        enc: &mut crate::arith::Encoder,
        byte: u8,
    ) {
        #[cfg(target_arch = "x86_64")]
        if self.avx2 {
            // SAFETY: runtime dispatch above confirmed AVX2 support.
            unsafe {
                self.encode_flat_full_byte_avx2::<SMALL, EXT, EXTRA>(enc, byte);
            }
            return;
        }
        self.encode_flat_full_byte_impl::<SMALL, EXT, EXTRA, false>(enc, byte);
    }

    #[cfg(all(target_arch = "x86_64", feature = "encoder"))]
    #[inline]
    #[target_feature(enable = "avx2")]
    unsafe fn encode_flat_full_byte_avx2<const SMALL: bool, const EXT: bool, const EXTRA: bool>(
        &mut self,
        enc: &mut crate::arith::Encoder,
        byte: u8,
    ) {
        self.encode_flat_full_byte_impl::<SMALL, EXT, EXTRA, true>(enc, byte);
    }

    #[inline(always)]
    #[cfg(feature = "encoder")]
fn encode_flat_full_byte_impl<const SMALL: bool, const EXT: bool, const EXTRA: bool, const AVX: bool>(
        &mut self,
        enc: &mut crate::arith::Encoder,
        byte: u8,
    ) {
        let mut prefix = self.prefix;
        let tblp: *const i16 = if SMALL { self.stretch_tbl.as_ptr() } else { self.stretch_slot };
        let tbl = self.stretch_tbl;
        let squash_tbl = self.mixer.squash_table();
        let res_pbyte = self.flat_res_pbyte;
        let res_bin = self.flat_bin_table;
        let res_base = self.flat_res_base;
        let res_slots = self.res_slots_ptr;
        let res_upd = self.res_update_row;
        let pd_base = (self.ch << 16) | self.pd_ctx_a as usize;
        let ch_shift = self.ch.min(2) << 15;
        let left_hi = self.sel3_base;
        let tile_q = self.flat_out_q as usize;
        let sel2_base = self.sel2_base;
        let ptrs = self.flat_table_ptrs::<SMALL>();
        let mut state = self.flat_bit_state();
        let mut mix_cache = if SMALL {
            self.load_flat_small_fused_mixer_cache()
        } else {
            self.load_flat_large_encoded_mixer_cache()
        };
        let mut rm_cache = if SMALL {
            self.load_flat_rm_cache_small()
        } else {
            self.load_flat_rm_r0_only()
        };
        let sched = self.active_sched;
        self.prefetch_flat_byte::<SMALL, EXTRA, EXT>(byte, &ptrs);
        macro_rules! bit_step {
            ($k:expr) => {{
                let bit = ((byte >> (7 - $k)) & 1) as u32;
                let next_prefix = (prefix << 1) | bit;
                let p = self.predict_flat_top5::<SMALL, EXTRA, $k, EXT, true, false, AVX, false, false>(
                    bit, prefix, next_prefix, tblp, tbl, squash_tbl,
                    res_pbyte, res_bin, res_base, res_slots, res_upd,
                    pd_base, ch_shift, left_hi, tile_q, sel2_base,
                    &mut state, &ptrs, &mut mix_cache, &mut rm_cache, sched, None,
                ) as u32;
                self.update_flat_top5::<SMALL, EXTRA, $k, EXT, true, AVX>(bit, sched);
                prefix = next_prefix;
                enc.encode(bit, p);
            }};
        }
        bit_step!(0);
        bit_step!(1);
        bit_step!(2);
        bit_step!(3);
        bit_step!(4);
        bit_step!(5);
        bit_step!(6);
        bit_step!(7);
        if !SMALL {
            self.store_flat_mixer_cache(&mix_cache);
            #[cfg(target_arch = "aarch64")]
            unsafe {
                use std::arch::aarch64::*;
                vst1q_u32(self.flat_rm_mass.as_mut_ptr(), rm_cache.mass[0]);
                vst1q_u32(self.flat_rm_mass.as_mut_ptr().add(4), rm_cache.mass[1]);
            }
        }
    }

    #[inline(always)]
    fn end_byte_flat_top5<
        const SMALL: bool,
        const EXT: bool,
        const FULL: bool,
        const C: usize,
        const RGB3: bool,
    >(
        &mut self,
        byte: u8,
        x_cur: usize,
    ) {
        {
            let ac = if C < 3 { C } else { self.cur_c as usize };
            if !SMALL && (!EXT || ac == 0) {
                // Large profile uses the adaptive predictor only on the
                // confidence lanes of green and blue.
            } else {
            let byte_i = byte as i32;
            let e_base = flat_s(byte_i - self.flat_tile_pred as i32);
            self.ap_err_cur[self.ap_idx] = e_base as i8;
            let e = flat_s(byte_i - self.adapt_pred as i32);
            let chi = self.ap_c as usize;
            #[cfg(target_arch = "aarch64")]
            unsafe {
                use std::arch::aarch64::*;
                let f0 = vld1q_s32(self.ap_feat.as_ptr());
                let wp = self.ap_w[chi].as_mut_ptr();
                let ev = vdupq_n_s32(e);
                let d0 = vmulq_s32(ev, f0);
                let d0 = if SMALL { d0 } else { vshlq_n_s32::<3>(d0) };
                let w0 = vld1q_s32(wp);
                let lim = if SMALL { 1 << 16 } else { 2 << 16 };
                let vlim = vdupq_n_s32(lim);
                let vnlim = vdupq_n_s32(-lim);
                let n0 = vminq_s32(vmaxq_s32(vaddq_s32(w0, d0), vnlim), vlim);
                vst1q_s32(wp, n0);
            }
            #[cfg(not(target_arch = "aarch64"))]
            {
                let mut w = self.ap_w[chi];
                for i in 0..4usize {
                    let delta = e * self.ap_feat[i];
                    let nw = if SMALL { w[i] + delta } else { w[i] + (delta << 3) };
                    w[i] = if SMALL {
                        nw.clamp(-(1 << 16), 1 << 16)
                    } else {
                        nw.clamp(-(2 << 16), 2 << 16)
                    };
                }
                self.ap_w[chi] = w;
            }
            }
        }
        if FULL || (!self.flat_rm_bypass && !self.flat_rm_cdf.is_empty()) {
            let ext = EXT;
            let maps = if ext { 11usize } else { 8usize };
            let upd_maps = if SMALL { 6usize } else { maps };
            let lanes = if RGB3 { 3usize } else { self.layout_channels.max(1) as usize };
            let x = x_cur;
            let c = if C < 3 { C } else { self.cur_c as usize };
            let preds = self.flat_rm_preds.as_ptr();
            let preds8 = self.flat_rm_preds8.as_ptr();
            let bases = self as *const Self as *const usize;
            let byte_i = byte as i32;
            let do_update = if SMALL {
                (self.flat_rm_bytes & 4) == 0
            } else {
                true
            };
            let odd_byte = (self.flat_rm_bytes & 1) != 0;
            let half_upd = if SMALL { false } else { !odd_byte };
            let half_odd_upd = if SMALL { false } else { odd_byte };
            let idx0 = (x * lanes + c) * maps;
            let dst = unsafe { self.flat_rm_err_cur.as_mut_ptr().add(idx0) };
            if SMALL {
                #[cfg(target_arch = "aarch64")]
                unsafe {
                    use std::arch::aarch64::*;
                    let bv = vdupq_n_u8(byte);
                    let pv = vld1q_u8(preds8);
                    let errv = vsubq_u8(bv, pv);
                    let abs8 = vabsq_s8(vreinterpretq_s8_u8(errv));
                    vst1_u8(dst, vget_low_u8(vreinterpretq_u8_s8(abs8)));
                    if do_update {
                        let (b0, b1) = load_row_pair!(bases, "256");
                        let b2 = *bases.add(34) as *const u16;
                        let b3 = *bases.add(35) as *const u16;
                        let (b4, b5) = load_row_pair!(bases, "288");
                        macro_rules! rm_upd_small_row {
                            ($row:expr, $r:expr) => {{
                                let row = std::slice::from_raw_parts_mut(
                                    $row as *mut u16, FLAT_RM_ROW,
                                );
                                flat_rm_cdf_add::<true>(row, $r as usize + 1);
                            }};
                        }
                        rm_upd_small_row!(b0, vgetq_lane_u8::<0>(errv) as u32);
                        rm_upd_small_row!(b1, vgetq_lane_u8::<1>(errv) as u32);
                        rm_upd_small_row!(b2, vgetq_lane_u8::<2>(errv) as u32);
                        rm_upd_small_row!(b3, vgetq_lane_u8::<3>(errv) as u32);
                        rm_upd_small_row!(b4, vgetq_lane_u8::<4>(errv) as u32);
                        rm_upd_small_row!(b5, vgetq_lane_u8::<6>(errv) as u32);
                    }
                }
                #[cfg(not(target_arch = "aarch64"))]
                {
                    macro_rules! rm_end_small {
                        ($a:expr, $dstidx:expr, $update:literal) => {{
                            unsafe {
                                let pred = (*preds.add($a) & 255) as usize;
                                if $update {
                                    let r = (byte as usize + 256 - pred) & 255;
                                    let row_ptr = *bases.add(32 + $a) as *mut u16;
                                    let row = std::slice::from_raw_parts_mut(row_ptr, FLAT_RM_ROW);
                                    flat_rm_cdf_add::<true>(row, r + 1);
                                }
                                *dst.add($dstidx) =
                                    flat_s(byte_i - pred as i32).unsigned_abs().min(255) as u8;
                            }
                        }};
                    }
                    macro_rules! rm_end_small_all {
                        () => {{
                            if do_update {
                                rm_end_small!(0, 0, true);
                                rm_end_small!(1, 1, true);
                                rm_end_small!(2, 2, true);
                                rm_end_small!(3, 3, true);
                                rm_end_small!(4, 4, true);
                                rm_end_small!(5, 6, true);
                            } else {
                                rm_end_small!(0, 0, false);
                                rm_end_small!(1, 1, false);
                                rm_end_small!(2, 2, false);
                                rm_end_small!(3, 3, false);
                                rm_end_small!(4, 4, false);
                                rm_end_small!(5, 6, false);
                            }
                            unsafe {
                                *dst.add(5) = 0;
                                *dst.add(7) = 0;
                            }
                        }};
                    }
                    #[cfg(target_arch = "x86_64")]
                    if self.avx2 {
                        unsafe {
                            macro_rules! small_dst {
                                ($a:expr, $dstidx:expr) => {{
                                    let pred = (*preds.add($a) & 255) as usize;
                                    *dst.add($dstidx) = flat_s(byte_i - pred as i32)
                                        .unsigned_abs()
                                        .min(255) as u8;
                                }};
                            }
                            small_dst!(0, 0);
                            small_dst!(1, 1);
                            small_dst!(2, 2);
                            small_dst!(3, 3);
                            small_dst!(4, 4);
                            small_dst!(5, 6);
                            *dst.add(5) = 0;
                            *dst.add(7) = 0;
                            if do_update {
                                crate::x86simd::rm_cdf_update_small5_avx2(
                                    bases.add(32),
                                    preds,
                                    byte,
                                );
                            }
                        }
                    } else {
                        rm_end_small_all!();
                    }
                    #[cfg(not(target_arch = "x86_64"))]
                    {
                        rm_end_small_all!();
                    }
                }
            } else if ext {
                #[cfg(target_arch = "aarch64")]
                unsafe {
                    use std::arch::aarch64::*;
                    // The large EXT error record is 11 bytes, not a whole
                    // vector: a 16-byte store would clobber maps 0..4 of the
                    // next sample, which can remain visible in skipped
                    // region-copy pixels and leak into the next row's RM
                    // activity. Match the scalar record layout exactly.
                    let bv = vdupq_n_u8(byte);
                    let err = vsubq_u8(bv, vld1q_u8(preds8));
                    let hi = vget_high_u8(err);
                    vst1_u8(dst, vget_low_u8(err));
                    vst1_lane_u8::<0>(dst.add(8), hi);
                    vst1_lane_u8::<1>(dst.add(9), hi);
                    vst1_lane_u8::<2>(dst.add(10), hi);
                    *dst.add(6) = 0;
                }
                #[cfg(target_arch = "x86_64")]
                if self.avx2 {
                    unsafe {
                        crate::x86simd::rm_cdf_update_large_ext_avx2(
                            bases.add(32),
                            preds8,
                            byte,
                            dst,
                        );
                    }
                } else {
                    unsafe {
                        for a in 0..11usize {
                            if a == 6 {
                                *dst.add(a) = 0;
                            } else {
                                let pred = *preds8.add(a) as usize;
                                *dst.add(a) =
                                    ((byte as usize + 256 - pred) & 255) as u8;
                            }
                        }
                    }
                    let (b0, b1) = load_row_pair!(bases, "256");
                    let (b2, b3) = load_row_pair!(bases, "272");
                    let (b4, b5) = load_row_pair!(bases, "288");
                    let (b7, b8) = load_row_pair!(bases, "312");
                    macro_rules! rm_upd_ext_row {
                        ($row:expr, $a:expr) => {{
                            unsafe {
                                let r = *dst.add($a) as usize;
                                let row = std::slice::from_raw_parts_mut(
                                    $row as *mut u16, FLAT_RM_ROW,
                                );
                                flat_rm_cdf_add::<false>(row, r + 1);
                            }
                        }};
                    }
                    rm_upd_ext_row!(b0, 0);
                    rm_upd_ext_row!(b1, 1);
                    rm_upd_ext_row!(b2, 2);
                    rm_upd_ext_row!(b3, 3);
                    rm_upd_ext_row!(b4, 4);
                    rm_upd_ext_row!(b5, 5);
                    rm_upd_ext_row!(b7, 9);
                    rm_upd_ext_row!(b8, 7);
                }
                #[cfg(not(target_arch = "x86_64"))]
                {
                    #[cfg(not(target_arch = "aarch64"))]
                    unsafe {
                        for a in 0..11usize {
                            if a == 6 {
                                *dst.add(a) = 0;
                            } else {
                                let pred = *preds8.add(a) as usize;
                                *dst.add(a) =
                                    ((byte as usize + 256 - pred) & 255) as u8;
                            }
                        }
                    }
                    let (b0, b1) = load_row_pair!(bases, "256");
                    let (b2, b3) = load_row_pair!(bases, "272");
                    let (b4, b5) = load_row_pair!(bases, "288");
                    let (b7, b8) = load_row_pair!(bases, "312");
                    macro_rules! rm_upd_ext_row {
                        ($row:expr, $a:expr) => {{
                            unsafe {
                                let r = *dst.add($a) as usize;
                                let row = std::slice::from_raw_parts_mut(
                                    $row as *mut u16, FLAT_RM_ROW,
                                );
                                flat_rm_cdf_add::<false>(row, r + 1);
                            }
                        }};
                    }
                    rm_upd_ext_row!(b0, 0);
                    rm_upd_ext_row!(b1, 1);
                    rm_upd_ext_row!(b2, 2);
                    rm_upd_ext_row!(b3, 3);
                    rm_upd_ext_row!(b4, 4);
                    rm_upd_ext_row!(b5, 5);
                    rm_upd_ext_row!(b7, 9);
                    rm_upd_ext_row!(b8, 7);
                }
            } else {
                #[cfg(target_arch = "x86_64")]
                let use_avx_plain = !SMALL && self.avx2;
                #[cfg(not(target_arch = "x86_64"))]
                let use_avx_plain = false;
                if use_avx_plain {
                    #[cfg(target_arch = "x86_64")]
                    unsafe {
                        crate::x86simd::rm_cdf_update_large_plain_avx2(
                            bases.add(32),
                            preds8,
                            byte,
                            dst,
                        );
                    }
                } else {
                    for a in 0..upd_maps {
                        unsafe {
                            let pred = *preds8.add(a) as usize;
                            let r = (byte as usize + 256 - pred) & 255;
                            if do_update {
                                let row_ptr = *bases.add(32 + a) as *mut u16;
                                let row = std::slice::from_raw_parts_mut(row_ptr, FLAT_RM_ROW);
                                flat_rm_cdf_add::<SMALL>(row, r + 1);
                            }
                            *dst.add(a) =
                                flat_s(byte_i - pred as i32).unsigned_abs().min(255) as u8;
                        }
                    }
                }
            }
            self.flat_rm_bytes = self.flat_rm_bytes.wrapping_add(1);
            if self.flat_rm_bytes >= self.flat_rm_half {
                self.flat_rm_bytes = 0;
                #[cfg(target_arch = "aarch64")]
                unsafe {
                    if !SMALL && EXT {
                        flat_rm_halve_large(self.flat_rm_cdf.as_mut_ptr());
                    } else {
                        use std::arch::aarch64::*;
                        let rows = self.flat_rm_cdf.len() / FLAT_RM_ROW;
                        let mut row = self.flat_rm_cdf.as_mut_ptr();
                        for _ in 0..rows {
                            let base = *row.add(FLAT_RM_BASE_OFF);
                            let vb = vdupq_n_u16(base);
                            let mut p = row;
                            let end = row.add(256);
                            while p.add(32) <= end {
                                let v0: uint16x8_t;
                                let v1: uint16x8_t;
                                let v2: uint16x8_t;
                                let v3: uint16x8_t;
                                core::arch::asm!(
                                    "ld1 {{v0.8h, v1.8h, v2.8h, v3.8h}}, [{p}]",
                                    out("v0") v0,
                                    out("v1") v1,
                                    out("v2") v2,
                                    out("v3") v3,
                                    p = in(reg) p,
                                    options(readonly, nostack, preserves_flags)
                                );
                                vst1q_u16_x4(
                                    p,
                                    uint16x8x4_t(
                                        vshrq_n_u16::<1>(vaddq_u16(v0, vb)),
                                        vshrq_n_u16::<1>(vaddq_u16(v1, vb)),
                                        vshrq_n_u16::<1>(vaddq_u16(v2, vb)),
                                        vshrq_n_u16::<1>(vaddq_u16(v3, vb)),
                                    ),
                                );
                                p = p.add(32);
                            }
                            while p < end {
                                *p = (*p).wrapping_add(base) >> 1;
                                p = p.add(1);
                            }
                            if SMALL {
                                let r0v = *row;
                                *row.add(FLAT_RM_BASE_OFF) = 0;
                                *row.add(FLAT_RM_R0_OFF) = r0v;
                            } else {
                                *row.add(FLAT_RM_BASE_OFF) = 0;
                            }
                            row = row.add(FLAT_RM_ROW);
                        }
                    }
                }
                #[cfg(not(target_arch = "aarch64"))]
                for row in self.flat_rm_cdf.chunks_mut(FLAT_RM_ROW) {
                    let base = row[FLAT_RM_BASE_OFF];
                    for v in row[..256].iter_mut() {
                        *v = v.wrapping_add(base) >> 1;
                    }
                    let r0 = row[0];
                    row[FLAT_RM_BASE_OFF] = 0;
                    if SMALL {
                        row[FLAT_RM_R0_OFF] = r0;
                    }
                }
            }
        }
        if RGB3 || self.tile14_cur_nf > 0 {
            let slot = self.tile14_cur_slot;
            unsafe {
                let cnt = *self.tile14_row_cnt.get_unchecked(slot) as usize;
                let idx = slot * TILE14_STRIDE + cnt;
                *self.tile14_t_buf.as_mut_ptr().add(idx) =
                    flat_s(byte as i32 - self.tile14_cur_t) as i8;
                *self.tile14_row_cnt.as_mut_ptr().add(slot) = (cnt + 1) as u8;
            }
            if !SMALL && RGB3 {
                let err = flat_s(byte as i32 - self.flat_tile_pred as i32);
                self.byte_feat = if err > 0 {
                    -128
                } else if err < 0 {
                    128
                } else {
                    0
                };
            }
        }
    }

    /// Probability (12 bit) that the next bit is 1.
    #[inline]
    pub fn predict(&mut self) -> i32 {
        #[cfg(target_arch = "x86_64")]
        if self.avx2 {
            // SAFETY: runtime dispatch above confirmed AVX2 support.
            return unsafe { self.predict_avx2() };
        }
        self.predict_impl::<false>()
    }

    #[cfg(target_arch = "x86_64")]
    #[inline]
    #[target_feature(enable = "avx2")]
    unsafe fn predict_avx2(&mut self) -> i32 {
        self.predict_impl::<true>()
    }

    #[inline(always)]
    fn predict_impl<const AVX: bool>(&mut self) -> i32 {
        let prefix = self.prefix;
        let tblp: *const i16 = if self.small28 { self.stretch_tbl.as_ptr() } else { self.stretch_slot };
        let tbl = self.stretch_tbl;
        let squash_tbl = self.mixer.squash_table();
        let res_pbyte = self.flat_res_pbyte;
        let res_bin = self.flat_bin_table;
        let res_base = self.flat_res_base;
        let res_slots = self.res_slots_ptr;
        let res_upd = self.res_update_row;
        let pd_base = (self.ch << 16) | self.pd_ctx_a as usize;
        let ch_shift = self.ch.min(2) << 15;
        let left_hi = self.sel3_base;
        let tile_q = self.flat_out_q as usize;
        let sel2_base = self.sel2_base;
        let ptrs = if self.small28 {
            self.flat_table_ptrs::<true>()
        } else {
            self.flat_table_ptrs::<false>()
        };
        let mut state = self.flat_bit_state();
        let mut mix_cache = if self.small28 {
            FlatMixerCache::zero()
        } else {
            self.load_flat_mixer_cache()
        };
        let mut rm_cache = self.load_flat_rm_r0_only();
        let sched = self.active_sched;
        #[cfg(target_arch = "x86_64")]
        if AVX && !self.small28 {
            self.flat_sel3_large_base =
                (ch_shift >> 15) * (256 * 9) + left_hi * 256;
            self.flat_out_base = ch_shift + tile_q * 256;
        }
        if self.small28 {
            if self.extra_on {
                self.predict_flat_top5::<true, true, 8, false, false, false, AVX, false, false>(
                    0, prefix, 0, tblp, tbl, squash_tbl,
                    res_pbyte, res_bin, res_base, res_slots, res_upd,
                    pd_base, ch_shift, left_hi, tile_q, sel2_base,
                    &mut state, &ptrs, &mut mix_cache, &mut rm_cache, sched, None,
                )
            } else {
                self.predict_flat_top5::<true, false, 8, false, false, false, AVX, false, false>(
                    0, prefix, 0, tblp, tbl, squash_tbl,
                    res_pbyte, res_bin, res_base, res_slots, res_upd,
                    pd_base, ch_shift, left_hi, tile_q, sel2_base,
                    &mut state, &ptrs, &mut mix_cache, &mut rm_cache, sched, None,
                )
            }
        } else if self.use_ext {
            if self.extra_on {
                self.predict_flat_top5::<false, true, 8, true, false, false, AVX, false, false>(
                    0, prefix, 0, tblp, tbl, squash_tbl,
                    res_pbyte, res_bin, res_base, res_slots, res_upd,
                    pd_base, ch_shift, left_hi, tile_q, sel2_base,
                    &mut state, &ptrs, &mut mix_cache, &mut rm_cache, sched, None,
                )
            } else {
                self.predict_flat_top5::<false, false, 8, true, false, false, AVX, false, false>(
                    0, prefix, 0, tblp, tbl, squash_tbl,
                    res_pbyte, res_bin, res_base, res_slots, res_upd,
                    pd_base, ch_shift, left_hi, tile_q, sel2_base,
                    &mut state, &ptrs, &mut mix_cache, &mut rm_cache, sched, None,
                )
            }
        } else if self.extra_on {
            self.predict_flat_top5::<false, true, 8, false, false, false, AVX, false, false>(
                0, prefix, 0, tblp, tbl, squash_tbl,
                res_pbyte, res_bin, res_base, res_slots, res_upd,
                pd_base, ch_shift, left_hi, tile_q, sel2_base,
                &mut state, &ptrs, &mut mix_cache, &mut rm_cache, sched, None,
            )
        } else {
            self.predict_flat_top5::<false, false, 8, false, false, false, AVX, false, false>(
                0, prefix, 0, tblp, tbl, squash_tbl,
                res_pbyte, res_bin, res_base, res_slots, res_upd,
                pd_base, ch_shift, left_hi, tile_q, sel2_base,
                &mut state, &ptrs, &mut mix_cache, &mut rm_cache, sched, None,
            )
        }
    }

    /// Decode one whole byte through the generic (non-RGB/RGBA) model path.
    /// Keeping the eight predict/decode/update steps in one outlined body
    /// removes the per-bit outline call/prologue overhead while preserving
    /// the exact per-bit model and decoder sequence.
    #[inline]
    #[cfg(feature = "decoder")]
    pub fn decode_generic_byte(&mut self, dec: &mut crate::arith::Decoder<'_>) -> u8 {
        #[cfg(target_arch = "x86_64")]
        if self.avx2 {
            // SAFETY: runtime dispatch above confirmed AVX2 support.
            return unsafe { self.decode_generic_byte_avx2(dec) };
        }
        self.decode_generic_byte_impl::<false>(dec)
    }

    #[cfg(all(target_arch = "x86_64", feature = "decoder"))]
    #[inline]
    #[target_feature(enable = "avx2")]
    unsafe fn decode_generic_byte_avx2(
        &mut self,
        dec: &mut crate::arith::Decoder<'_>,
    ) -> u8 {
        self.decode_generic_byte_impl::<true>(dec)
    }

    #[inline(always)]
    #[cfg(feature = "decoder")]
    fn decode_generic_byte_impl<const AVX: bool>(
        &mut self,
        dec: &mut crate::arith::Decoder<'_>,
    ) -> u8 {
        if self.small28 {
            if self.extra_on {
                self.decode_generic_byte_body::<true, true, false, AVX>(dec)
            } else {
                self.decode_generic_byte_body::<true, false, false, AVX>(dec)
            }
        } else if self.use_ext {
            if self.extra_on {
                self.decode_generic_byte_body::<false, true, true, AVX>(dec)
            } else {
                self.decode_generic_byte_body::<false, false, true, AVX>(dec)
            }
        } else if self.extra_on {
            self.decode_generic_byte_body::<false, true, false, AVX>(dec)
        } else {
            self.decode_generic_byte_body::<false, false, false, AVX>(dec)
        }
    }

    #[inline(always)]
    #[cfg(feature = "decoder")]
    fn decode_generic_byte_body<
        const SMALL: bool,
        const EXTRA: bool,
        const EXT: bool,
        const AVX: bool,
    >(
        &mut self,
        dec: &mut crate::arith::Decoder<'_>,
    ) -> u8 {
        let prefix0 = self.prefix;
        let bitpos0 = self.bitpos;
        let tblp: *const i16 = if SMALL { self.stretch_tbl.as_ptr() } else { self.stretch_slot };
        let tbl = self.stretch_tbl;
        let squash_tbl = self.mixer.squash_table();
        let res_pbyte = self.flat_res_pbyte;
        let res_bin = self.flat_bin_table;
        let res_base = self.flat_res_base;
        let res_slots = self.res_slots_ptr;
        let res_upd = self.res_update_row;
        let pd_base = (self.ch << 16) | self.pd_ctx_a as usize;
        let ch_shift = self.ch.min(2) << 15;
        let left_hi = self.sel3_base;
        let tile_q = self.flat_out_q as usize;
        let sel2_base = self.sel2_base;
        let ptrs = if SMALL {
            self.flat_table_ptrs::<true>()
        } else {
            self.flat_table_ptrs::<false>()
        };
        let sched = self.active_sched;
        let mut state = self.flat_bit_state();
        let mut mix_cache = FlatMixerCache::zero();
        #[cfg(target_arch = "aarch64")]
        if !SMALL {
            unsafe {
                use std::arch::aarch64::*;
                let p = self.mixer.row_ptr(self.mix_gate, 20);
                let (pa0, pa1, pa2, pa3) = load_mixer_quad_v4(p);
                mix_cache.pa = [pa0, pa1, pa2, pa3, vld1q_s32(p.add(16))];
            }
        }
        // Keep large non-EXT RM mass/upper state in the cache across the
        // eight bits (matching the cached decode path) and use the byte-start
        // row totals for branchless interval wrap handling.
        let cache_rm = !SMALL && !EXT && cfg!(target_arch = "aarch64");
        let mut rm_cache = if cache_rm {
            self.load_flat_rm_cache_decode::<false>()
        } else {
            FlatRmCache::zero()
        };
        // Large generic decode uses the same salt-group cache-line prefetch
        // scheme as the cached RGB path instead of prefetching every next
        // prefix slot through the model fields.
        if cache_rm {
            let pred_group = 1 + ((self.flat_tile_pred >> 5) as u32);
            self.prefetch_flat_group::<false, EXTRA, EXT>(pred_group << 5, &ptrs);
        }
        let mut prefix = prefix0;
        let mut bitpos = bitpos0;
        let mut byte = 0u8;
        let flat_act0 = self.flat_act;
        for _ in 0..8 {
            if !cache_rm {
                rm_cache = self.load_flat_rm_r0_only();
            }
            if cache_rm && bitpos == 3 && prefix >= 8 && prefix < 15 {
                let group = 1 + (prefix - 8);
                let pred_group = 1 + ((self.flat_tile_pred >> 5) as u32);
                if group != pred_group {
                    self.prefetch_flat_group::<false, EXTRA, EXT>(group << 5, &ptrs);
                }
            }
            let p = self.predict_flat_top5::<SMALL, EXTRA, 8, EXT, false, false, AVX, true, false>(
                0, prefix, 0, tblp, tbl, squash_tbl,
                res_pbyte, res_bin, res_base, res_slots, res_upd,
                pd_base, ch_shift, left_hi, tile_q, sel2_base,
                &mut state, &ptrs, &mut mix_cache, &mut rm_cache, sched, None,
            ) as u32;
            let bit = dec.decode(p);
            let next_prefix = (prefix << 1) | bit;
            self.update_flat_contexts::<SMALL, EXTRA, 8, EXT, false, false, AVX, true>(
                bit,
                bitpos,
                next_prefix,
                self.flat_res_idx,
                0,
                self.pd_idx_a,
                self.res_slots_ptr,
                self.res_update_row,
                &mut state,
                &ptrs,
                &mut rm_cache,
                sched,
            );
            let n_mix = if SMALL { 8usize } else { 20usize };
            let view = unsafe { self.inputs.get_unchecked(..n_mix) };
            let m1 = &mut self.mixer;
            if SMALL {
                let p1 = self.m1_row;
                let p3 = self.m3_row;
                let pr_a = m1.pr;
                let pr_b = unsafe { self.mixer3.as_ref().unwrap_unchecked().pr };
                let s1 = m1.bump_use_count_lr_exp_small();
                let m3 = unsafe { self.mixer3.as_mut().unwrap_unchecked() };
                let s3 = m3.bump_use_count_lr_exp_small();
                Mixer::update_two_n16_shift_raw(p1, p3, pr_a, pr_b, bit, view, s1, s3);
            } else {
                let m2 = unsafe { self.mixer_pred.as_mut().unwrap_unchecked() };
                let s2_base = m2.bump_use_count_lr_large();
                let s2 = if !EXT && flat_act0 != 0 && s2_base >= 12 {
                    s2_base - 1
                } else {
                    s2_base
                };
                let pr_a = m1.pr;
                let pr_b = m2.pr;
                let pr_c = unsafe { self.mixer3.as_ref().unwrap_unchecked().pr };
                let p2 = self.m2_row;
                let p3 = self.m3_row;
                #[cfg(target_arch = "aarch64")]
                Mixer::update_three_n24_large_shift_cached_a(
                    &mut mix_cache.pa, p2, p3, pr_a, pr_b, pr_c, bit, view, s2,
                );
                #[cfg(target_arch = "x86_64")]
                {
                    let p1 = self.m1_row;
                    if AVX {
                        unsafe {
                            crate::x86simd::mixer_update_three_n24_large_shift_raw(
                                p1,
                                p2,
                                p3,
                                pr_a,
                                pr_b,
                                pr_c,
                                bit,
                                view.as_ptr(),
                                s2,
                            );
                        }
                    } else {
                        Mixer::update_three_n24_large_shift_raw(
                            p1, p2, p3, pr_a, pr_b, pr_c, bit, view, s2,
                        );
                    }
                }
                #[cfg(not(any(target_arch = "aarch64", target_arch = "x86_64")))]
                {
                    let p1 = self.m1_row;
                    Mixer::update_three_n24_large_shift_raw(
                        p1, p2, p3, pr_a, pr_b, pr_c, bit, view, s2,
                    );
                }
            }
            let logits = self.flat_logits.as_ptr();
            let mout = unsafe { self.mixer_out.as_mut().unwrap_unchecked() };
            let sh = if SMALL {
                let uses = mout.bump_use_count_sel();
                if uses <= 2048 { 12 } else { 13 }
            } else {
                13
            };
            if SMALL {
                let wp = self.mout_row;
                if bitpos >= 4 {
                    let slice = unsafe { std::slice::from_raw_parts(logits, 5) };
                    let wq = self.m2_row;
                    mout.update_n5_dual_shift_at(wp, wq, bit, slice, sh);
                } else {
                    let slice = unsafe { std::slice::from_raw_parts(logits, 2) };
                    mout.update_n5_lo2_shift_at(wp, bit, slice, sh);
                }
            } else {
                let slice = unsafe { std::slice::from_raw_parts(logits, 4) };
                let wp = self.mout_row;
                mout.update_n4_shift_at(wp, bit, slice, sh);
            }
            prefix = next_prefix;
            bitpos += 1;
            self.bitpos = bitpos;
            byte = (byte << 1) | bit as u8;
        }
        #[cfg(target_arch = "aarch64")]
        if !SMALL {
            unsafe {
                use std::arch::aarch64::*;
                let p = self.mixer.row_ptr_mut(self.mix_gate, 20);
                vst1q_s32_x4(
                    p,
                    int32x4x4_t(
                        mix_cache.pa[0],
                        mix_cache.pa[1],
                        mix_cache.pa[2],
                        mix_cache.pa[3],
                    ),
                );
                vst1q_s32(p.add(16), mix_cache.pa[4]);
            }
        }
        self.prefix = prefix;
        self.store_flat_bit_state(&state);
        #[cfg(target_arch = "aarch64")]
        if cache_rm {
            unsafe {
                use std::arch::aarch64::*;
                let up = self.flat_rm_upper.as_mut_ptr();
                vst1q_u16(up, rm_cache.upper_lo);
                vst1q_u16(up.add(8), rm_cache.upper_hi);
                let mp = self.flat_rm_mass.as_mut_ptr();
                vst1q_u32(mp, rm_cache.mass[0]);
                vst1q_u32(mp.add(4), rm_cache.mass[1]);
            }
        }
        byte
    }

    /// Encode one whole byte through the generic (non-RGB/RGBA) model path.
    /// Mirrors the per-bit predict/encode/update sequence while hoisting the
    /// byte-invariant table pointers, bit state, mixer cache and AArch64 RM
    /// cache across the eight bits, storing them back once at byte end.
    #[inline]
    #[cfg(all(feature = "encoder", target_arch = "aarch64"))]
    pub fn encode_generic_byte(
        &mut self,
        enc: &mut crate::arith::Encoder,
        byte: u8,
    ) {
        if self.small28 {
            if self.extra_on {
                self.encode_generic_byte_body::<true, true, false>(enc, byte)
            } else {
                self.encode_generic_byte_body::<true, false, false>(enc, byte)
            }
        } else if self.use_ext {
            if self.extra_on {
                self.encode_generic_byte_body::<false, true, true>(enc, byte)
            } else {
                self.encode_generic_byte_body::<false, false, true>(enc, byte)
            }
        } else if self.extra_on {
            self.encode_generic_byte_body::<false, true, false>(enc, byte)
        } else {
            self.encode_generic_byte_body::<false, false, false>(enc, byte)
        }
    }

    #[inline(always)]
    #[cfg(all(feature = "encoder", target_arch = "aarch64"))]
    fn encode_generic_byte_body<
        const SMALL: bool,
        const EXTRA: bool,
        const EXT: bool,
    >(
        &mut self,
        enc: &mut crate::arith::Encoder,
        byte: u8,
    ) {
        let prefix0 = self.prefix;
        let bitpos0 = self.bitpos;
        let tblp: *const i16 = if SMALL {
            self.stretch_tbl.as_ptr()
        } else {
            self.stretch_slot
        };
        let tbl = self.stretch_tbl;
        let squash_tbl = self.mixer.squash_table();
        let res_pbyte = self.flat_res_pbyte;
        let res_bin = self.flat_bin_table;
        let res_base = self.flat_res_base;
        let res_slots = self.res_slots_ptr;
        let res_upd = self.res_update_row;
        let pd_base = (self.ch << 16) | self.pd_ctx_a as usize;
        let ch_shift = self.ch.min(2) << 15;
        let left_hi = self.sel3_base;
        let tile_q = self.flat_out_q as usize;
        let sel2_base = self.sel2_base;
        let ptrs = if SMALL {
            self.flat_table_ptrs::<true>()
        } else {
            self.flat_table_ptrs::<false>()
        };
        let sched = self.active_sched;
        let mut state = self.flat_bit_state();
        let mut mix_cache = FlatMixerCache::zero();
        if !SMALL {
            unsafe {
                use std::arch::aarch64::*;
                let p = self.mixer.row_ptr(self.mix_gate, 20);
                let (pa0, pa1, pa2, pa3) = load_mixer_quad_v4(p);
                mix_cache.pa = [pa0, pa1, pa2, pa3, vld1q_s32(p.add(16))];
            }
        }
        // Large non-EXT (RGBA) streams keep the RM mass and upper vectors in
        // FlatRmCache across the eight bits, matching the generic decode path.
        let cache_rm = !SMALL && !EXT;
        let mut rm_cache = if cache_rm {
            self.load_flat_rm_cache_decode::<false>()
        } else {
            FlatRmCache::zero()
        };
        // The encoder already knows the whole byte, so eagerly prefetch the
        // dense-table salt group selected by its top three bits once per byte
        // instead of the decode path's predicted group plus bit-3 correction.
        // Bytes >= 224 scatter their prefix salts across groups; the branchless
        // top-bit hint lands on a spare line there and keeps the byte path free
        // of a data-dependent check.
        if cache_rm {
            let group = 1 + ((byte >> 5) as u32);
            self.prefetch_flat_group::<false, EXTRA, EXT>(group << 5, &ptrs);
        }
        let mut prefix = prefix0;
        let mut bitpos = bitpos0;
        for k in 0..8u32 {
            if !cache_rm {
                rm_cache = self.load_flat_rm_r0_only();
            }
            let bit = ((byte >> (7 - k)) & 1) as u32;
            let p = self.predict_flat_top5::<SMALL, EXTRA, 8, EXT, false, false, false, true, true>(
                bit, prefix, 0, tblp, tbl, squash_tbl,
                res_pbyte, res_bin, res_base, res_slots, res_upd,
                pd_base, ch_shift, left_hi, tile_q, sel2_base,
                &mut state, &ptrs, &mut mix_cache, &mut rm_cache, sched, None,
            ) as u32;
            enc.encode(bit, p);
            let next_prefix = (prefix << 1) | bit;
            self.update_flat_contexts::<SMALL, EXTRA, 8, EXT, false, false, false, true>(
                bit,
                bitpos,
                next_prefix,
                self.flat_res_idx,
                0,
                self.pd_idx_a,
                self.res_slots_ptr,
                self.res_update_row,
                &mut state,
                &ptrs,
                &mut rm_cache,
                sched,
            );
            if SMALL {
                let view = unsafe { self.inputs.get_unchecked(..8usize) };
                let m1 = &mut self.mixer;
                let p1 = self.m1_row;
                let p3 = self.m3_row;
                let pr_a = m1.pr;
                let pr_b = unsafe { self.mixer3.as_ref().unwrap_unchecked().pr };
                let s1 = m1.bump_use_count_lr_exp_small();
                let m3 = unsafe { self.mixer3.as_mut().unwrap_unchecked() };
                let s3 = m3.bump_use_count_lr_exp_small();
                Mixer::update_two_n16_shift_raw(p1, p3, pr_a, pr_b, bit, view, s1, s3);
            }
            // Large main-mixer prediction and weight update are fused into
            // predict_flat_top5 (FUSE_MIX=true) above.
            let logits = self.flat_logits.as_ptr();
            let mout = unsafe { self.mixer_out.as_mut().unwrap_unchecked() };
            let sh = if SMALL {
                let uses = mout.bump_use_count_sel();
                if uses <= 2048 { 12 } else { 13 }
            } else {
                13
            };
            if SMALL {
                let wp = self.mout_row;
                if bitpos >= 4 {
                    let slice = unsafe { std::slice::from_raw_parts(logits, 5) };
                    let wq = self.m2_row;
                    mout.update_n5_dual_shift_at(wp, wq, bit, slice, sh);
                } else {
                    let slice = unsafe { std::slice::from_raw_parts(logits, 2) };
                    mout.update_n5_lo2_shift_at(wp, bit, slice, sh);
                }
            } else {
                let slice = unsafe { std::slice::from_raw_parts(logits, 4) };
                let wp = self.mout_row;
                mout.update_n4_shift_at(wp, bit, slice, sh);
            }
            prefix = next_prefix;
            bitpos += 1;
            self.bitpos = bitpos;
        }
        if !SMALL {
            unsafe {
                use std::arch::aarch64::*;
                let p = self.mixer.row_ptr_mut(self.mix_gate, 20);
                vst1q_s32_x4(
                    p,
                    int32x4x4_t(
                        mix_cache.pa[0],
                        mix_cache.pa[1],
                        mix_cache.pa[2],
                        mix_cache.pa[3],
                    ),
                );
                vst1q_s32(p.add(16), mix_cache.pa[4]);
            }
        }
        self.prefix = prefix;
        self.store_flat_bit_state(&state);
        if cache_rm {
            unsafe {
                use std::arch::aarch64::*;
                let up = self.flat_rm_upper.as_mut_ptr();
                vst1q_u16(up, rm_cache.upper_lo);
                vst1q_u16(up.add(8), rm_cache.upper_hi);
                let mp = self.flat_rm_mass.as_mut_ptr();
                vst1q_u32(mp, rm_cache.mass[0]);
                vst1q_u32(mp.add(4), rm_cache.mass[1]);
            }
        }
    }

    /// Encode one whole byte through the generic (non-RGB/RGBA) x86 path.
    /// Keeps table pointers, bit state, RM cache and encoder state in locals
    /// across the eight bits and dispatches AVX2 once per byte.
    #[inline]
    #[cfg(all(feature = "encoder", target_arch = "x86_64"))]
    pub fn encode_generic_byte(
        &mut self,
        enc: &mut crate::arith::Encoder,
        byte: u8,
    ) {
        if self.avx2 {
            unsafe { self.encode_generic_byte_avx2(enc, byte) };
        } else {
            for k in 0..8 {
                let bit = ((byte >> (7 - k)) & 1) as u32;
                let p = self.predict() as u32;
                enc.encode(bit, p);
                self.update(bit);
            }
        }
    }

    #[cfg(all(feature = "encoder", target_arch = "x86_64"))]
    #[inline]
    #[target_feature(enable = "avx2")]
    unsafe fn encode_generic_byte_avx2(
        &mut self,
        enc: &mut crate::arith::Encoder,
        byte: u8,
    ) {
        if self.small28 {
            if self.extra_on {
                self.encode_generic_byte_body::<true, true, false>(enc, byte)
            } else {
                self.encode_generic_byte_body::<true, false, false>(enc, byte)
            }
        } else if self.use_ext {
            if self.extra_on {
                self.encode_generic_byte_body::<false, true, true>(enc, byte)
            } else {
                self.encode_generic_byte_body::<false, false, true>(enc, byte)
            }
        } else if self.extra_on {
            self.encode_generic_byte_body::<false, true, false>(enc, byte)
        } else {
            self.encode_generic_byte_body::<false, false, false>(enc, byte)
        }
    }

    #[inline(always)]
    #[cfg(all(feature = "encoder", target_arch = "x86_64"))]
    fn encode_generic_byte_body<
        const SMALL: bool,
        const EXTRA: bool,
        const EXT: bool,
    >(
        &mut self,
        enc: &mut crate::arith::Encoder,
        byte: u8,
    ) {
        let prefix0 = self.prefix;
        let bitpos0 = self.bitpos;
        let tblp: *const i16 = if SMALL {
            self.stretch_tbl.as_ptr()
        } else {
            self.stretch_slot
        };
        let tbl = self.stretch_tbl;
        let squash_tbl = self.mixer.squash_table();
        let res_pbyte = self.flat_res_pbyte;
        let res_bin = self.flat_bin_table;
        let res_base = self.flat_res_base;
        let res_slots = self.res_slots_ptr;
        let res_upd = self.res_update_row;
        let pd_base = (self.ch << 16) | self.pd_ctx_a as usize;
        let ch_shift = self.ch.min(2) << 15;
        let left_hi = self.sel3_base;
        let tile_q = self.flat_out_q as usize;
        let sel2_base = self.sel2_base;
        let ptrs = if SMALL {
            self.flat_table_ptrs::<true>()
        } else {
            self.flat_table_ptrs::<false>()
        };
        let sched = self.active_sched;
        let mut state = self.flat_bit_state();
        let mut mix_cache = FlatMixerCache::zero();
        let mut rm_cache = FlatRmCache::zero();
        let mut prefix = prefix0;
        let mut bitpos = bitpos0;
        let flat_act0 = self.flat_act;
        let mut probs = [0u16; 8];
        #[cfg(target_arch = "x86_64")]
        if !SMALL {
            self.flat_sel3_large_base =
                (ch_shift >> 15) * (256 * 9) + left_hi * 256;
            self.flat_out_base = ch_shift + tile_q * 256;
        }
        for k in 0..8u32 {
            self.bitpos = bitpos;
            let bit = ((byte >> (7 - k)) & 1) as u32;
            let p = self.predict_flat_top5::<SMALL, EXTRA, 8, EXT, false, false, true, false, false>(
                0, prefix, 0, tblp, tbl, squash_tbl,
                res_pbyte, res_bin, res_base, res_slots, res_upd,
                pd_base, ch_shift, left_hi, tile_q, sel2_base,
                &mut state, &ptrs, &mut mix_cache, &mut rm_cache, sched, None,
            ) as u32;
            probs[k as usize] = p as u16;
            let next_prefix = (prefix << 1) | bit;
            self.update_flat_contexts::<SMALL, EXTRA, 8, EXT, false, false, true, false>(
                bit,
                bitpos,
                next_prefix,
                self.flat_res_idx,
                0,
                self.pd_idx_a,
                self.res_slots_ptr,
                self.res_update_row,
                &mut state,
                &ptrs,
                &mut rm_cache,
                sched,
            );
            let n_mix = if SMALL { 8usize } else { 20usize };
            let view = unsafe { self.inputs.get_unchecked(..n_mix) };
            let m1 = &mut self.mixer;
            if SMALL {
                let p1 = self.m1_row;
                let p3 = self.m3_row;
                let pr_a = m1.pr;
                let pr_b = unsafe { self.mixer3.as_ref().unwrap_unchecked().pr };
                let s1 = m1.bump_use_count_lr_exp_small();
                let m3 = unsafe { self.mixer3.as_mut().unwrap_unchecked() };
                let s3 = m3.bump_use_count_lr_exp_small();
                Mixer::update_two_n16_shift_raw(p1, p3, pr_a, pr_b, bit, view, s1, s3);
            } else {
                let m2 = unsafe { self.mixer_pred.as_mut().unwrap_unchecked() };
                let s2_base = m2.bump_use_count_lr_large();
                let s2 = if !EXT && flat_act0 != 0 && s2_base >= 12 {
                    s2_base - 1
                } else {
                    s2_base
                };
                let pr_a = m1.pr;
                let pr_b = m2.pr;
                let pr_c = unsafe { self.mixer3.as_ref().unwrap_unchecked().pr };
                let p1 = self.m1_row;
                let p2 = self.m2_row;
                let p3 = self.m3_row;
                unsafe {
                    crate::x86simd::mixer_update_three_n24_large_shift_raw(
                        p1,
                        p2,
                        p3,
                        pr_a,
                        pr_b,
                        pr_c,
                        bit,
                        view.as_ptr(),
                        s2,
                    );
                }
            }
            let logits = self.flat_logits.as_ptr();
            let mout = unsafe { self.mixer_out.as_mut().unwrap_unchecked() };
            let sh = if SMALL {
                let uses = mout.bump_use_count_sel();
                if uses <= 2048 { 12 } else { 13 }
            } else {
                13
            };
            if SMALL {
                let wp = self.mout_row;
                if bitpos >= 4 {
                    let slice = unsafe { std::slice::from_raw_parts(logits, 5) };
                    let wq = self.m2_row;
                    mout.update_n5_dual_shift_at(wp, wq, bit, slice, sh);
                } else {
                    let slice = unsafe { std::slice::from_raw_parts(logits, 2) };
                    mout.update_n5_lo2_shift_at(wp, bit, slice, sh);
                }
            } else {
                let slice = unsafe { std::slice::from_raw_parts(logits, 4) };
                let wp = self.mout_row;
                mout.update_n4_shift_at(wp, bit, slice, sh);
            }
            prefix = next_prefix;
            bitpos += 1;
            self.bitpos = bitpos;
        }
        self.prefix = prefix;
        self.store_flat_bit_state(&state);
        enc.encode_byte_probs(byte, &probs);
    }

    #[inline]
    pub fn update(&mut self, bit: u32) {
        #[cfg(target_arch = "x86_64")]
        if self.avx2 {
            // SAFETY: runtime dispatch above confirmed AVX2 support.
            unsafe { self.update_avx2(bit) };
            return;
        }
        self.update_impl::<false>(bit);
    }

    #[cfg(target_arch = "x86_64")]
    #[inline]
    #[target_feature(enable = "avx2")]
    unsafe fn update_avx2(&mut self, bit: u32) {
        self.update_impl::<true>(bit);
    }

    #[inline(always)]
    fn update_impl<const AVX: bool>(&mut self, bit: u32) {
        let sched = self.active_sched;
        if self.small28 {
            if self.extra_on {
                self.update_flat_top5::<true, true, 8, false, false, AVX>(bit, sched)
            } else {
                self.update_flat_top5::<true, false, 8, false, false, AVX>(bit, sched)
            }
        } else if self.use_ext {
            if self.extra_on {
                self.update_flat_top5::<false, true, 8, true, false, AVX>(bit, sched)
            } else {
                self.update_flat_top5::<false, false, 8, true, false, AVX>(bit, sched)
            }
        } else if self.extra_on {
            self.update_flat_top5::<false, true, 8, false, false, AVX>(bit, sched)
        } else {
            self.update_flat_top5::<false, false, 8, false, false, AVX>(bit, sched)
        }
    }

    #[inline(always)]
    pub fn is_small28(&self) -> bool {
        self.small28
    }

    #[inline(always)]
    pub fn schedule_is_default(&self) -> bool {
        self.sched_is_default
    }

    /// Record the joint plateau route for the current pixel's blue lane
    /// (channel 2) from the RGB shortcut state. Called for every red byte,
    /// including the fast copied-red bypass path.
    #[inline]
    pub fn set_flat_blue_route(&mut self, m: u8, copies: u8) {
        self.flat_blue_route = if m & 4 == 0 {
            0
        } else if copies & 4 != 0 {
            1
        } else {
            2
        };
    }

    /// Record the joint plateau route computed by the RGB shortcut state for
    /// the current pixel's red (channel 0) byte.
    #[inline]
    pub fn set_flat_route(&mut self, m: u8, copies: u8) {
        if self.cur_c == 0 {
            self.flat_blue_route = if m & 4 == 0 {
                0
            } else if copies & 4 != 0 {
                1
            } else {
                2
            };
        }
    }

    /// Bypass all eight bits of a recovered byte.
    #[inline]
    pub fn bypass_byte(&mut self, byte: u8) {
        self.flat_rm_bypass = true;
        self.prefix = 0x100 | byte as u32;
        self.bitpos = 8;
    }

    #[inline(always)]
    pub fn end_byte(&mut self, byte: u8) {
        let x = self.cur_x as usize;
        if self.small28 {
            self.end_byte_flat_top5::<true, false, false, 3, false>(byte, x);
        } else if self.use_ext {
            self.end_byte_flat_top5::<false, true, false, 3, false>(byte, x);
        } else {
            self.end_byte_flat_top5::<false, false, false, 3, false>(byte, x);
        }
    }

    /// Fast end-of-byte path for the fused flat-top5 encode loop.
    #[inline(always)]
    pub fn end_byte_fast<const SMALL: bool, const EXT: bool, const C: usize>(
        &mut self,
        byte: u8,
        x: usize,
    ) {
        self.end_byte_flat_top5::<SMALL, EXT, true, C, true>(byte, x);
    }
}

#[cfg(all(test, feature = "encoder", feature = "decoder"))]
mod tests {
    use super::*;
    use crate::image::ImageData;

    #[test]
    fn flat_rm_cdf_add_matches_reference() {
        let mut seed = 0x9e37_79b9u32;
        for len in 0..=256usize {
            let mut row = [0u16; FLAT_RM_ROW];
            for v in row.iter_mut() {
                seed = seed.wrapping_mul(1664525).wrapping_add(1013904223);
                *v = (seed >> 16) as u16;
            }
            for small in [false, true] {
                let mut expected = row;
                if small {
                    expected[FLAT_RM_R0_OFF] =
                        expected[FLAT_RM_R0_OFF].wrapping_add(1);
                }
                if len <= 128 {
                    for v in expected[..len].iter_mut() {
                        *v = v.wrapping_add(1);
                    }
                } else {
                    expected[FLAT_RM_BASE_OFF] =
                        expected[FLAT_RM_BASE_OFF].wrapping_add(1);
                    for v in expected[len..256].iter_mut() {
                        *v = v.wrapping_sub(1);
                    }
                }
                let mut actual = row;
                if small {
                    flat_rm_cdf_add::<true>(&mut actual, len);
                } else {
                    flat_rm_cdf_add::<false>(&mut actual, len);
                }
                assert_eq!(actual, expected, "len={len} small={small}");
            }
        }
    }

    #[cfg(target_arch = "aarch64")]
    #[test]
    fn tile14_pcg_neon_kernels_match_scalar_exact() {
        fn bits(v: &[f32]) -> Vec<u32> {
            v.iter().map(|x| x.to_bits()).collect()
        }
        fn check<const NF: usize>(seed0: u32) {
            const S: usize = 36;
            let np_pad = (NF + 3) & !3;
            let mut seed = seed0;
            let mut next_i32 = || {
                seed = seed.wrapping_mul(1664525).wrapping_add(1013904223);
                ((seed >> 9) as i32) - ((1 << 22))
            };
            let mut ap = [0f32; S * S];
            for i in 0..NF {
                for j in i..NF {
                    let v = next_i32() as f32;
                    ap[i * S + j] = v;
                    ap[j * S + i] = v;
                }
            }
            let mut x = [0f32; S];
            for i in 0..NF {
                x[i] = (next_i32() as f32) / 1024.0;
            }
            let mut out_ref = [0f32; S];
            let mut prod_ref = [0f32; S];
            for i in 0..np_pad {
                if i < NF {
                    let mut sum = 0.0f32;
                    for k in 0..NF {
                        sum += ap[i * S + k] * x[k];
                    }
                    out_ref[i] = sum;
                    prod_ref[i] = x[i] * sum;
                }
            }
            let mut out = [0f32; S];
            let mut prod = [0f32; S];
            unsafe {
                tile14_pcg_matvec_neon::<NF>(
                    ap.as_ptr(),
                    x.as_ptr(),
                    out.as_mut_ptr(),
                    prod.as_mut_ptr(),
                );
            }
            assert_eq!(bits(&out), bits(&out_ref), "matvec out NF={NF}");
            assert_eq!(bits(&prod), bits(&prod_ref), "matvec prod NF={NF}");

            let mut xr = [0f32; S];
            let mut rr = [0f32; S];
            let mut zr = [0f32; S];
            let mut pr = [0f32; S];
            let mut ar = [0f32; S];
            let mut dr = [0f32; S];
            for i in 0..S {
                if i < NF {
                    xr[i] = (next_i32() as f32) / 311.0;
                    rr[i] = (next_i32() as f32) / 197.0;
                    zr[i] = (next_i32() as f32) / 173.0;
                    pr[i] = (next_i32() as f32) / 149.0;
                    ar[i] = (next_i32() as f32) / 131.0;
                    dr[i] = (next_i32() as f32) / 127.0;
                } else {
                    xr[i] = f32::from_bits(0x7fc0_1234 + i as u32);
                    rr[i] = xr[i];
                    zr[i] = xr[i];
                }
            }
            let alpha = (next_i32() as f32) / 65536.0;
            let beta = (next_i32() as f32) / 65536.0;
            let mut x_s = xr;
            let mut r_s = rr;
            let mut z_s = zr;
            let mut p_s = pr;
            let mut prod_s = [0f32; S];
            let mut x_n = xr;
            let mut r_n = rr;
            let mut z_n = zr;
            let mut p_n = pr;
            let mut prod_n = [0f32; S];
            for i in 0..NF {
                x_s[i] += alpha * p_s[i];
                r_s[i] -= alpha * ar[i];
                z_s[i] = r_s[i] * dr[i];
                prod_s[i] = r_s[i] * z_s[i];
            }
            unsafe {
                tile14_pcg_update_neon::<NF>(
                    x_n.as_mut_ptr(),
                    r_n.as_mut_ptr(),
                    z_n.as_mut_ptr(),
                    p_n.as_ptr(),
                    ar.as_ptr(),
                    dr.as_ptr(),
                    alpha,
                    prod_n.as_mut_ptr(),
                );
            }
            assert_eq!(bits(&x_n), bits(&x_s), "update x NF={NF}");
            assert_eq!(bits(&r_n), bits(&r_s), "update r NF={NF}");
            assert_eq!(bits(&z_n), bits(&z_s), "update z NF={NF}");
            assert_eq!(bits(&prod_n), bits(&prod_s), "update prod NF={NF}");
            for i in 0..NF {
                p_s[i] = z_s[i] + beta * p_s[i];
            }
            unsafe {
                tile14_pcg_update_p_neon::<NF>(
                    p_n.as_mut_ptr(),
                    z_n.as_ptr(),
                    beta,
                );
            }
            assert_eq!(bits(&p_n), bits(&p_s), "update_p NF={NF}");
        }
        check::<24>(0x1111_2222);
        check::<26>(0x3333_4444);
        check::<32>(0x5555_6666);
        check::<35>(0x7777_8888);
    }

    #[test]
    fn flat_config_bytes_roundtrip() {
        let cfg = FlatConfig {
            schedules: [1, 2, 3],
            wide_tables: true,
            cadence: [3, 2, 1],
            solver_iters: [4, 2, 7],
            neighbor_weight: [1, 2, 3],
            candidate: 2,
            solver_init: [1, 2, 3],
        };
        let bytes = cfg.to_bytes();
        assert_eq!(bytes[0], 0x40 | 1 | (2 << 2) | (3 << 4));
        assert_eq!(bytes[3], 1 | (0 << 1) | (1 << 2));
        assert_eq!(bytes[4], 1 | (2 << 2) | (3 << 4) | (2 << 6));
        assert_eq!(bytes[5], 1 | (2 << 2) | (3 << 4));
        assert_eq!(FlatConfig::from_bytes(&bytes).unwrap(), cfg);
        let mut bad = bytes;
        bad[0] |= 0x80;
        assert!(FlatConfig::from_bytes(&bad).is_err());
        let mut bad = bytes;
        bad[1] |= 0x40;
        assert!(FlatConfig::from_bytes(&bad).is_err());
        let mut bad = bytes;
        bad[3] |= 0x08;
        assert!(FlatConfig::from_bytes(&bad).is_err());
        let mut bad = bytes;
        bad[5] |= 0x40;
        assert!(FlatConfig::from_bytes(&bad).is_err());
        let mut bad = bytes;
        bad[6] = 1;
        assert!(FlatConfig::from_bytes(&bad).is_err());
        assert_eq!(
            FlatConfig::from_bytes(&[0u8; FlatConfig::BYTES]).unwrap(),
            FlatConfig::default()
        );
        let low = FlatConfig {
            schedules: [0; 3],
            wide_tables: false,
            cadence: [0; 3],
            solver_iters: [2, 1, 3],
            neighbor_weight: [0; 3],
            candidate: 0,
            solver_init: [0; 3],
        };
        assert_eq!(low.to_bytes()[3], 0);
        assert_eq!(low.to_bytes()[4], 0);
        assert_eq!(low.to_bytes()[5], 0);
    }

    #[test]
    fn interior_neighbours_match_generic() {
        let mut seed = 0x1234_5678u32;
        for w in 1..=12u32 {
            for h in 1..=12u32 {
                for ch in 1..=4u8 {
                    let mut samples = Vec::new();
                    for _ in 0..w as usize * h as usize * ch as usize {
                        seed = seed.wrapping_mul(1_664_525).wrapping_add(1_013_904_223);
                        samples.push((seed >> 24) as u16);
                    }
                    let img = ImageData { width: w, height: h, channels: ch, bits: 8, samples };
                    let f = Frame::new(&img);
                    for y in 0..h as usize {
                        for x in 0..w as usize {
                            for c in 0..ch as usize {
                                let slow = f.neighbours_generic(x as isize, y as isize, c);
                                if x >= 4 && y >= 4 && x + 2 < w as usize {
                                    let fast = f.neighbours_interior(x, y, c);
                                    assert_eq!(fast, slow);
                                }
                            }
                        }
                    }
                }
            }
        }
    }

    #[test]
    fn interior_neighbours_read_the_right_samples() {
        let img = ImageData {
            width: 7,
            height: 5,
            channels: 1,
            bits: 8,
            samples: (0..35u16).collect(),
        };
        let f = Frame::new(&img);
        let nb = f.neighbours_interior(4, 4, 0);
        assert_eq!(nb.l, 31);
        assert_eq!(nb.lll, 29);
        assert_eq!(nb.llll, 28);
        assert_eq!(nb.u, 25);
        assert_eq!(nb.uu, 18);
        assert_eq!(nb.uuu, 11);
        assert_eq!(nb.ul, 24);
        assert_eq!(nb.ur, 26);
        assert_eq!(nb.nne, 19);
        assert_eq!(nb.uur, 20);
    }

    #[test]
    fn direct_order_indices_are_unique() {
        let mut seen0 = vec![false; 1 << 10];
        for c in 0..4u32 {
            for prefix in 0..256u32 {
                let idx = (((c << 8) | prefix) as usize) & ((1 << 10) - 1);
                assert!(!seen0[idx]);
                seen0[idx] = true;
            }
        }
        let mut seen1 = vec![false; 1 << 18];
        for c in 0..4u32 {
            for prefix in 0..256u32 {
                for l in 0..256u32 {
                    let idx = ((c << 16) | (prefix << 8) | l) as usize;
                    assert!(!seen1[idx]);
                    seen1[idx] = true;
                }
            }
        }
    }

    #[test]
    fn tile14_reciprocal_is_exact() {
        let check = |den: i64| {
            let (r, s) = tile14_make_recip(den);
            let bits = 64 - (den as u64).leading_zeros();
            assert_eq!(s, bits - 1);
            let expect = ((1u128 << (bits + 63)) / (den as u128)).min(u64::MAX as u128) as u64;
            assert_eq!(r, expect, "den {den}");
        };
        for bits in 3..64u32 {
            let base = 1i64 << (bits - 1);
            check(base);
            check(base + 1);
            check(((1i64 << bits) - 1).max(base));
        }
        let mut seed = 0x9e37_79b9_7f4a_7c15u64;
        for _ in 0..4096 {
            seed ^= seed << 13;
            seed ^= seed >> 7;
            seed ^= seed << 17;
            let den = ((seed >> 1) as i64).max(1);
            check(den);
        }
    }

    #[test]
    fn current_mode29_schedules_and_smoke() {
        let mut small =
            Model::<N_MODELS_V11, N_PRED_EXPERTS_V14, N_INPUTS_V14>::new(1000);
        assert!(small.small28);
        assert_eq!(small.fit_rows, 14);
        assert_eq!(small.t17_shift, [10, 10, 12]);
        let mut large =
            Model::<N_MODELS_V11, N_PRED_EXPERTS_V14, N_INPUTS_V14>::new(2_000_000);
        assert!(!large.small28);
        assert_eq!(large.fit_rows, 12);
        assert_eq!(large.solver_pc, [20, 17, 9]);
        assert_eq!(large.solver_iters, [8, 8, 8]);
        assert_eq!(large.solver_init, [0, 0, 0]);
        assert_eq!(large.solve_mask, [0, 0, 1]);
        assert!(large.large_cadence_default);
        assert_eq!(large.large_blue_start, 20);
        assert_eq!(large.t17_shift, [10, 11, 11]);
        let tuned = Model::<N_MODELS_V11, N_PRED_EXPERTS_V14, N_INPUTS_V14>::new_with_config(
            2_000_000,
            FlatConfig {
                solver_iters: [1, 5, 5],
                neighbor_weight: [1, 1, 1],
                candidate: 1,
                solver_init: [1, 1, 1],
                ..Default::default()
            },
        );
        assert_eq!(tuned.fit_rows, 5);
        assert_eq!(tuned.solver_iters, [0, 6, 6]);
        assert_eq!(tuned.solver_pc, [1, 1, 1]);
        assert_eq!(tuned.solver_init, [1, 1, 1]);
        let cadence = Model::<N_MODELS_V11, N_PRED_EXPERTS_V14, N_INPUTS_V14>::new_with_config(
            2_000_000,
            FlatConfig {
                cadence: [1, 2, 3],
                ..Default::default()
            },
        );
        assert_eq!(cadence.solve_mask, [1, 0, 3]);
        assert!(!cadence.large_cadence_default);
        assert_eq!(cadence.large_blue_start, 0);

        let (w, h) = (8usize, 4usize);
        let samples: Vec<u16> = (0..w * h * 3)
            .map(|i| ((i * 73 + (i / 3) * 19 + 31) & 0xff) as u16)
            .collect();
        let img = ImageData { width: w as u32, height: h as u32, channels: 3, bits: 8, samples };
        let mut m = Model::<N_MODELS_V11, N_PRED_EXPERTS_V14, N_INPUTS_V14>::new(
            img.samples.len(),
        );
        m.configure_layout(w, 3, false);
        assert!(m.flat_full_fast());
        let mut idx = 0usize;
        for y in 0..h {
            for x in 0..w {
                for c in 0..3 {
                    let byte = img.samples[idx] as u8;
                    idx += 1;
                    m.start_byte(&img, x, y, c, 0);
                    for k in 0..8 {
                        let p = m.predict();
                        assert!((1..=4095).contains(&p));
                        let bit = ((byte >> (7 - k)) & 1) as u32;
                        m.update(bit);
                    }
                    m.end_byte(byte);
                }
            }
        }
    }
}
