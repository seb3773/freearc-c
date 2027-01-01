//! Container format and the encode/decode drivers.

use std::sync::LazyLock;

#[cfg(feature = "decoder")]
use crate::arith::Decoder;
#[cfg(feature = "encoder")]
use crate::arith::Encoder;
#[cfg(feature = "encoder")]
use crate::image::color_forward;
#[cfg(feature = "decoder")]
use crate::image::color_inverse;
use crate::image::{ColorMode, ImageData};
use crate::model::{
    med_predict, FlatConfig, Model, N_INPUTS_V14, N_MODELS_V11, N_PRED_EXPERTS_V14,
};

const MAGIC: &[u8; 5] = b"PAQ2D";
/// Current container version. This build writes and reads only this version.
pub(crate) const VERSION: u8 = 19;
/// Current flat-top5 model mode.
pub const CURRENT_FLAT_MODE: u8 = 29;
const HEADER_PREFIX: usize = 30;
const V19_AREA_LEN: usize = 16;
const HEADER_LEN: usize = HEADER_PREFIX + V19_AREA_LEN + 1;
/// Fixed serialized model parameter bytes (limit 15, LR 12, table delta -1).
const TUNING_BYTES: [u8; 9] = [15, 12, 0, 255, 9, 255, 179, 1, 0];
/// Safety limit so a corrupt or hostile header cannot request an enormous
/// allocation. 512 M samples is a 1 GiB 16-bit buffer.
const MAX_SAMPLES: usize = 1 << 29;

#[derive(Clone, Debug)]
pub struct Header {
    pub width: u32,
    pub height: u32,
    pub channels: u8,
    pub bits: u8,
    pub color: ColorMode,
    pub crc: u32,
    pub suggest_ext: String,
    /// Current flat-top5 shortcut kind: 1..5 are verified structural payloads,
    /// 8 is the flat-top5 entropy-coded image stream.
    pub kind: u8,
    /// Current flat-top5 feature mask (zero for structural kinds).
    pub feature_mask: u32,
    /// Current flat-top5 model mode (zero for structural kinds).
    pub flat_mode: u8,
    /// Self-describing flat-top5 per-channel schedule/solver configuration.
    pub flat_config: FlatConfig,
}

/// Version-19 feature bits for recommendations 6..25 are `1 << (i - 6)`.
/// Kind 6 implements the alpha shortcuts R06..R10 (bits 0..4); kind 7 is the
/// explicit flat-image profile using the RGB flat-region predictor (bit 5).
pub(crate) const KIND_FLAT_V2: u8 = 8;
pub(crate) const FLAT_JOINT_FEATURE: u32 = 1 << 5;
/// Self-describing spatial orientation byte in the payload (transpose mode).
pub(crate) const FLAT_ORIENT_FEATURE: u32 = 1 << 9;
pub(crate) const FLAT_REV_SHIFT: u32 = 6;
/// Experimental kind-8 feature bit: keep only the five flat predictor slots
/// with the largest leave-one-out contribution on the VN low-contrast set.
/// Dedicated five-predictor flat path: computes only five byte predictors and
/// packs them into contiguous mixer slots. Kept separate so earlier sparse
/// streams still decode.
pub(crate) const FLAT_TOP5_DEDICATED_FEATURE: u32 = 1 << 10;
/// Ratio improvements for the dedicated flat-top5 profile: modular chroma
/// predictors/activity and the residual split-distance input model.
pub(crate) const FLAT_TOP5_V2_FEATURE: u32 = 1 << 11;
/// Revision-7 flat-top5 model refinements: reversed cross-channel green
/// residual, relative rescue buckets, channel-specific slot-13 contexts,
/// plateau-departure residual classes, and refined mixer gates/rates.
pub(crate) const FLAT_TOP5_V3_FEATURE: u32 = 1 << 12;
/// Revision-8 flat-top5 model refinements: green-route-aware red context
/// hashing, blue red/green residual clamp, route/evidence mixer2 states and
/// per-slot counter limits.
pub(crate) const FLAT_TOP5_V4_FEATURE: u32 = 1 << 13;
/// Revision-9 flat-top5 model refinements: saturation/exact-guide
/// confidence banks, green saturation mixer2 codes, departure banks,
/// provenance output lane, wider residual history, and V5 bypass fast path.
pub(crate) const FLAT_TOP5_V5_FEATURE: u32 = 1 << 14;
/// Revision-10 flat-top5 model refinements (v6 candidate).
pub(crate) const FLAT_TOP5_V6_FEATURE: u32 = 1 << 15;
/// Revision-11 flat-top5 model refinements (v7 candidate).
pub(crate) const FLAT_TOP5_V7_FEATURE: u32 = 1 << 16;
/// Revision-11 flat-top5 model refinements (v8 candidate).
pub(crate) const FLAT_TOP5_V8_FEATURE: u32 = 1 << 17;
/// Revision-12 flat-top5 model refinements (v9): upper-saturated-red green
/// predictor with confidence bank/output lane, blue-copy red route/orientation
/// evidence, blue departure orientation split, and live-descriptor updates.
pub(crate) const FLAT_TOP5_V9_FEATURE: u32 = 1 << 18;
/// Revision-7 flat-top5 model refinements (v10): red/green departure
/// one-step predictor with bank, red directional departure slot-12 context,
/// blue departure transfer orientation routing, and blue UR/transfer
/// opposition tagging.
pub(crate) const FLAT_TOP5_V10_FEATURE: u32 = 1 << 19;
/// Revision-7 flat-top5 model refinements (v11): blue zero-error MED
/// disagreement context/orientation routing, red departure return predictor,
/// and blue red-only MED-disagreement context.
pub(crate) const FLAT_TOP5_V11_FEATURE: u32 = 1 << 20;
/// Revision-7 flat-top5 model refinements (v12): blue signed residual
/// difference context, blue UR departure predictor, and blue activity-4..11
/// reliability routing.
pub(crate) const FLAT_TOP5_V12_FEATURE: u32 = 1 << 21;
/// Revision-7 flat-top5 model refinements (v13): raw-blue plateau override
/// for p21 and raw-blue plateau reliability routing for blue code3.
pub(crate) const FLAT_TOP5_V13_FEATURE: u32 = 1 << 22;
/// Revision-7 flat-top5 model refinements (v14): green raw-red plateau
/// reliability routing (low-activity and departure), green departure context
/// conditioned on D/UR agreement, and green departure mixer reliability
/// partitioning.
pub(crate) const FLAT_TOP5_V14_FEATURE: u32 = 1 << 23;
/// Revision-7 flat-top5 V15: raw-source 2x2 quantized context replaces the
/// transformed-domain slot-8 key.
pub(crate) const FLAT_TOP5_V15_FEATURE: u32 = 1 << 24;
/// Revision-7 flat-top5 V16: replaces the MED/plateau and GAP predictor slots
/// with a horizontal trend predictor and a diagonal-offset median predictor.
pub(crate) const FLAT_TOP5_V16_FEATURE: u32 = 1 << 25;
/// Revision-7 flat-top5 V17: blue edge blended with vertical/median trend and
/// red/green low-order extrapolation predictors.
pub(crate) const FLAT_TOP5_V17_FEATURE: u32 = 1 << 26;
/// Revision-7 flat-top5 V18: slot-1 direct context uses the previous
/// channel's current byte on chroma lanes.
pub(crate) const FLAT_TOP5_V18_FEATURE: u32 = 1 << 27;
/// Revision-7 flat-top5 V19: slot-8 context uses quantized previous-channel
/// delta plus the raw source left byte on chroma lanes.
pub(crate) const FLAT_TOP5_V19_FEATURE: u32 = 1 << 28;
/// Revision-7 flat-top5 V20: blue channel slot-8 context uses a coarser
/// delta against the second previous channel plus the raw left byte.
pub(crate) const FLAT_TOP5_V20_FEATURE: u32 = 1 << 29;
/// Revision-7 flat-top5 V21: tuned flat counter/table adaptation, mixer
/// schedules and gates, relative predictor rescue for all experts, and the
/// previous-channel raw 5-bit 2x2 context replacing the match input lane.
pub(crate) const FLAT_TOP5_V21_FEATURE: u32 = 1 << 30;
/// Exact coarse region-copy fallback map for RGB/RGBA streams.
pub(crate) const REGION_COPY_FEATURE: u32 = 1 << 31;
pub(crate) const ALPHA_FEATURES_IMPLEMENTED: u32 = 0x1f;

pub(crate) const FLAT_TOP5_BASE_MASK: u32 = FLAT_JOINT_FEATURE
    | (7 << FLAT_REV_SHIFT)
    | FLAT_TOP5_DEDICATED_FEATURE
    | FLAT_TOP5_V2_FEATURE
    | FLAT_TOP5_V3_FEATURE
    | FLAT_TOP5_V4_FEATURE
    | FLAT_TOP5_V5_FEATURE
    | FLAT_TOP5_V6_FEATURE
    | FLAT_TOP5_V7_FEATURE
    | FLAT_TOP5_V8_FEATURE
    | FLAT_TOP5_V9_FEATURE
    | FLAT_TOP5_V10_FEATURE
    | FLAT_TOP5_V11_FEATURE
    | FLAT_TOP5_V12_FEATURE
    | FLAT_TOP5_V13_FEATURE
    | FLAT_TOP5_V14_FEATURE
    | FLAT_TOP5_V15_FEATURE
    | FLAT_TOP5_V16_FEATURE
    | FLAT_TOP5_V17_FEATURE
    | FLAT_TOP5_V18_FEATURE
    | FLAT_TOP5_V19_FEATURE
    | FLAT_TOP5_V20_FEATURE
    | FLAT_TOP5_V21_FEATURE;

#[cfg(feature = "decoder")]
fn validate_current_header(
    kind: u8,
    feature_mask: u32,
    flat_mode: u8,
    flat_config: FlatConfig,
    color: ColorMode,
    channels: u8,
    bits: u8,
    width: u32,
    height: u32,
) -> Result<(), String> {
    if bits != 8 {
        return Err("current format requires 8-bit samples".into());
    }
    if width == 0 || height == 0 {
        return Err("invalid image dimensions".into());
    }
    let total = (width as usize)
        .checked_mul(height as usize)
        .and_then(|n| n.checked_mul(channels as usize))
        .ok_or("image dimensions overflow")?;
    if total > MAX_SAMPLES {
        return Err("image is too large to decode".into());
    }
    match kind {
        1..=5 => {
            if color != ColorMode::None
                || feature_mask != 0
                || flat_mode != 0
                || flat_config != FlatConfig::default()
            {
                return Err("structural stream requires raw colour and zero flat fields".into());
            }
            if channels != 1 && channels != 3 {
                return Err("structural stream requires one or three channels".into());
            }
            if (kind == 3 || kind == 4) && width < 2 {
                return Err("horizontal ramp kinds require width > 1".into());
            }
            if kind == 5 && (width < 2 || height < 2) {
                return Err("integer plane kind requires width and height > 1".into());
            }
        }
        KIND_FLAT_V2 => {
            if !matches!(
                color,
                ColorMode::Diff
                    | ColorMode::DiffAlt
                    | ColorMode::RawBGR
                    | ColorMode::DiffRB
                    | ColorMode::RawBRG
                    | ColorMode::MixBGR
                    | ColorMode::DiffBR
                    | ColorMode::DiffRBAlt
                    | ColorMode::DiffGFirst
                    | ColorMode::DiffRHybrid
                    | ColorMode::DiffRBFlipG
                    | ColorMode::DiffRBFlipR
                    | ColorMode::MixGR
                    | ColorMode::DiffRCenter
                    | ColorMode::DiffGFlipB
                    | ColorMode::DiffAltFlipG
            ) || (channels != 3 && channels != 4)
            {
                return Err("flat-top5 stream requires a supported RGB/RGBA colour layout".into());
            }
            if width < 2 || height < 2 {
                return Err("flat-top5 stream requires width and height >= 2".into());
            }
            if flat_mode != CURRENT_FLAT_MODE {
                return Err(format!("unsupported flat mode {flat_mode}"));
            }
            if flat_config.wide_tables && total >= 2_000_000 {
                return Err("wide flat tables require the small profile".into());
            }
            if total < 2_000_000
                && (flat_config.neighbor_weight != [0; 3]
                    || flat_config.candidate != 0
                    || flat_config.solver_init != [0; 3])
            {
                return Err("large solver config requires the large profile".into());
            }
            let alpha = feature_mask & ALPHA_FEATURES_IMPLEMENTED;
            let region = feature_mask & REGION_COPY_FEATURE;
            let orient = feature_mask & FLAT_ORIENT_FEATURE;
            if feature_mask != FLAT_TOP5_BASE_MASK | alpha | region | orient {
                return Err("unsupported flat-top5 feature mask".into());
            }
            if region != 0 && !((channels == 3 && alpha == 0) || channels == 4) {
                return Err("region copy map requires RGB or RGBA input".into());
            }
            if orient != 0 && (channels != 3 || alpha != 0) {
                return Err("orientation layout requires RGB input".into());
            }
            if channels == 3 {
                if alpha != 0 {
                    return Err("flat-top5 RGB stream cannot use alpha routes".into());
                }
            } else if alpha == 0 {
                if width >= 4 && height >= 4 {
                    return Err("unsupported flat-top5 RGBA alpha mask".into());
                }
            } else if alpha != 1 && alpha != 0x1e {
                return Err("unsupported flat-top5 RGBA alpha mask".into());
            }
        }
        other => return Err(format!("unsupported stream kind {other}")),
    }
    Ok(())
}

impl Header {
    pub fn bits_per_pixel(&self) -> f64 {
        self.channels as f64 * self.bits as f64
    }
}

fn crc32_image(img: &ImageData) -> u32 {
    let two = img.bits == 16;
    #[cfg(target_arch = "aarch64")]
    if std::arch::is_aarch64_feature_detected!("crc") {
        let mut crc = 0xffff_ffffu32;
        unsafe {
            if two {
                for &s in &img.samples {
                    crc = crc32_hw(crc, (s >> 8) as u8);
                    crc = crc32_hw(crc, s as u8);
                }
            } else {
                use std::arch::aarch64::*;
                let ptr = img.samples.as_ptr();
                let n = img.samples.len();
                let mut i = 0usize;
                while i + 8 <= n {
                    let v = vld1q_u16(ptr.add(i));
                    let bytes = vmovn_u16(v);
                    let w = vget_lane_u64(vreinterpret_u64_u8(bytes), 0);
                    crc = crc32_hw_qword(crc, w);
                    i += 8;
                }
                while i < n {
                    crc = crc32_hw(crc, *ptr.add(i) as u8);
                    i += 1;
                }
            }
        }
        return !crc;
    }
    let mut crc = 0xffff_ffffu32;
    let table = &*CRC32_TABLE;
    if two {
        for &s in &img.samples {
            crc = (crc >> 8)
                ^ table[((crc ^ ((s >> 8) as u32)) & 255) as usize];
            crc = (crc >> 8) ^ table[((crc ^ (s as u32)) & 255) as usize];
        }
    } else {
        for &s in &img.samples {
            crc = (crc >> 8) ^ table[((crc ^ (s as u32)) & 255) as usize];
        }
    }
    !crc
}

#[cfg(target_arch = "aarch64")]
#[target_feature(enable = "crc")]
unsafe fn crc32_hw(mut crc: u32, b: u8) -> u32 {
    core::arch::asm!(
        "crc32b {crc:w}, {crc:w}, {b:w}",
        crc = inout(reg) crc,
        b = in(reg) b as u32,
        options(nostack, preserves_flags, nomem)
    );
    crc
}

#[cfg(target_arch = "aarch64")]
#[target_feature(enable = "crc")]
unsafe fn crc32_hw_qword(mut crc: u32, word: u64) -> u32 {
    core::arch::asm!(
        "crc32x {crc:w}, {crc:w}, {word:x}",
        crc = inout(reg) crc,
        word = in(reg) word,
        options(nostack, preserves_flags, nomem)
    );
    crc
}

/// Reflected CRC-32 (polynomial `0xEDB8_8320`) byte table, built once.
static CRC32_TABLE: LazyLock<[u32; 256]> = LazyLock::new(|| {
    let mut table = [0u32; 256];
    for (i, slot) in table.iter_mut().enumerate() {
        let mut crc = i as u32;
        for _ in 0..8 {
            let m = (crc & 1).wrapping_neg();
            crc = (crc >> 1) ^ (0xEDB8_8320 & m);
        }
        *slot = crc;
    }
    table
});

#[inline]
pub(crate) fn crc32_step(crc: u32, b: u8) -> u32 {
    (crc >> 8) ^ CRC32_TABLE[((crc ^ b as u32) & 255) as usize]
}

pub(crate) fn crc32_bytes(data: &[u8]) -> u32 {
    #[cfg(target_arch = "aarch64")]
    if std::arch::is_aarch64_feature_detected!("crc") {
        let mut crc = 0xffff_ffffu32;
        unsafe {
            for &b in data {
                crc = crc32_hw(crc, b);
            }
        }
        return !crc;
    }
    let mut crc = 0xffff_ffffu32;
    for &b in data {
        crc = crc32_step(crc, b);
    }
    !crc
}

#[cfg(feature = "encoder")]
fn validate(img: &ImageData) -> Result<(), String> {
    if img.width == 0 || img.height == 0 {
        return Err("image has zero width or height".into());
    }
    if !(1..=4).contains(&img.channels) {
        return Err(format!("unsupported channel count {}", img.channels));
    }
    if img.bits != 8 && img.bits != 16 {
        return Err(format!("unsupported bit depth {}", img.bits));
    }
    if img.bits == 8 && img.samples.iter().any(|&s| s > 255) {
        return Err("8 bit image contains samples above 255".into());
    }
    if img.samples.len() != img.expected_samples() {
        return Err("image pixel buffer has the wrong size".into());
    }
    if img.samples.len() > MAX_SAMPLES {
        return Err("image is too large (over 512 million samples)".into());
    }
    Ok(())
}

/// Canonical unsigned LEB128 helpers used by v19 structural payloads.
#[cfg(feature = "encoder")]
fn push_varint(out: &mut Vec<u8>, mut v: u32) {
    while v >= 0x80 {
        out.push((v as u8 & 0x7f) | 0x80);
        v >>= 7;
    }
    out.push(v as u8);
}

#[cfg(feature = "decoder")]
fn read_varint(data: &[u8], pos: &mut usize) -> Result<u32, String> {
    let mut result = 0u32;
    let mut shift = 0u32;
    loop {
        if *pos >= data.len() {
            return Err("truncated v19 varint".into());
        }
        let b = data[*pos];
        *pos += 1;
        let low = (b & 0x7f) as u32;
        if shift == 28 && low > 0x0f {
            return Err("v19 varint overflows u32".into());
        }
        if shift > 28 {
            return Err("v19 varint overflows u32".into());
        }
        result |= low << shift;
        if b & 0x80 == 0 {
            if shift != 0 && b == 0 {
                return Err("non-minimal v19 varint".into());
            }
            return Ok(result);
        }
        if shift >= 28 {
            return Err("v19 varint overflows u32".into());
        }
        shift += 7;
    }
}

#[cfg(feature = "encoder")]
fn structural_budget(w: usize, h: usize, ch: usize) -> usize {
    let samples = w.saturating_mul(h).saturating_mul(ch);
    (samples / 1024).min(4096)
}

#[inline]
#[cfg(feature = "encoder")]
fn sample_byte(img: &ImageData, x: usize, y: usize, c: usize, ch: usize, w: usize) -> u8 {
    img.samples[(y * w + x) * ch + c] as u8
}

#[cfg(feature = "encoder")]
fn structural_constant(img: &ImageData, w: usize, h: usize, ch: usize) -> Option<Vec<u8>> {
    let mut tuple = Vec::with_capacity(ch);
    for c in 0..ch {
        tuple.push(sample_byte(img, 0, 0, c, ch, w));
    }
    // Cheap rejection using corners and the centre before the full scan.
    let probes = [(w - 1, 0), (0, h - 1), (w - 1, h - 1), (w / 2, h / 2)];
    for &(x, y) in &probes {
        for c in 0..ch {
            if sample_byte(img, x, y, c, ch, w) != tuple[c] {
                return None;
            }
        }
    }
    for y in 0..h {
        for x in 0..w {
            for c in 0..ch {
                if sample_byte(img, x, y, c, ch, w) != tuple[c] {
                    return None;
                }
            }
        }
    }
    Some(tuple)
}

#[cfg(feature = "encoder")]
fn rows_match_row0(img: &ImageData, w: usize, h: usize, ch: usize) -> bool {
    if h <= 1 {
        return true;
    }
    // Sample corners/centre of the bottom half before comparing every row.
    let probe_x = [0usize, w / 2, w - 1];
    let probe_y = [h / 4, h / 2, h - 1];
    for &y in &probe_y {
        let row_base = y * w * ch;
        for &x in &probe_x {
            let base = x * ch;
            for c in 0..ch {
                if img.samples[row_base + base + c] != img.samples[base + c] {
                    return false;
                }
            }
        }
    }
    let row_len = w * ch;
    for y in 1..h {
        let row_base = y * row_len;
        for i in 0..row_len {
            if img.samples[row_base + i] != img.samples[i] {
                return false;
            }
        }
    }
    true
}

#[cfg(feature = "encoder")]
fn structural_runs(
    img: &ImageData,
    w: usize,
    h: usize,
    ch: usize,
    budget: usize,
) -> Option<Vec<u8>> {
    let _ = h;
    let mut out = Vec::new();
    let mut x = 0usize;
    while x < w {
        let base = x * ch;
        let mut xe = x + 1;
        while xe < w {
            let b = xe * ch;
            let mut same = true;
            for c in 0..ch {
                if img.samples[b + c] != img.samples[base + c] {
                    same = false;
                    break;
                }
            }
            if !same {
                break;
            }
            xe += 1;
        }
        let run_minus_one = (xe - x - 1) as u32;
        push_varint(&mut out, run_minus_one);
        for c in 0..ch {
            out.push(img.samples[base + c] as u8);
        }
        if out.len() > budget {
            return None;
        }
        x = xe;
    }
    Some(out)
}

#[cfg(feature = "encoder")]
fn structural_ramps(
    img: &ImageData,
    w: usize,
    h: usize,
    ch: usize,
    budget: usize,
) -> (Option<Vec<u8>>, Option<Vec<u8>>) {
    let _ = h;
    if w <= 1 || 2 * ch > budget {
        return (None, None);
    }
    let mut first = [0u8; 3];
    let mut last = [0u8; 3];
    for c in 0..ch {
        first[c] = sample_byte(img, 0, 0, c, ch, w);
        last[c] = sample_byte(img, w - 1, 0, c, ch, w);
    }
    let d = (w - 1) as i64;
    let half = d / 2;
    let mut ok3 = true;
    let mut ok4 = true;
    // Check centre/interior samples first so a mismatching row aborts early.
    let probes = [w / 2, w / 3, (2 * w) / 3];
    for &x in &probes {
        let xv = x as i64;
        for c in 0..ch {
            let delta = last[c] as i64 - first[c] as i64;
            let v = delta * xv;
            let q = v.div_euclid(d);
            let r = v.rem_euclid(d);
            let p3 = first[c] as i64 + q;
            let p4 = p3 + i64::from(r + half >= d);
            let actual = sample_byte(img, x, 0, c, ch, w) as i64;
            if actual != p3 {
                ok3 = false;
            }
            if actual != p4 {
                ok4 = false;
            }
        }
    }
    if ok3 || ok4 {
        for x in 0..w {
            if !ok3 && !ok4 {
                break;
            }
            let xv = x as i64;
            for c in 0..ch {
                if !ok3 && !ok4 {
                    break;
                }
                let delta = last[c] as i64 - first[c] as i64;
                let v = delta * xv;
                let q = v.div_euclid(d);
                let r = v.rem_euclid(d);
                let actual = sample_byte(img, x, 0, c, ch, w) as i64;
                if ok3 {
                    let p3 = first[c] as i64 + q;
                    if actual != p3 {
                        ok3 = false;
                    }
                }
                if ok4 {
                    let p4 = first[c] as i64 + q + i64::from(r + half >= d);
                    if actual != p4 {
                        ok4 = false;
                    }
                }
            }
        }
    }
    let build = |ok: bool| -> Option<Vec<u8>> {
        if !ok {
            return None;
        }
        let mut v = Vec::with_capacity(2 * ch);
        for c in 0..ch {
            v.push(first[c]);
            v.push(last[c]);
        }
        Some(v)
    };
    (build(ok3), build(ok4))
}

#[cfg(feature = "encoder")]
fn structural_plane(
    img: &ImageData,
    w: usize,
    h: usize,
    ch: usize,
    budget: usize,
) -> Option<Vec<u8>> {
    if w <= 1 || h <= 1 {
        return None;
    }
    let fixed = 3 * ch;
    if fixed + 1 > budget {
        return None;
    }
    let mut a = [0i64; 3];
    let mut b = [0i64; 3];
    let mut c0 = [0i64; 3];
    let mut dx = [0i64; 3];
    let mut dy = [0i64; 3];
    for c in 0..ch {
        a[c] = sample_byte(img, 0, 0, c, ch, w) as i64;
        b[c] = sample_byte(img, w - 1, 0, c, ch, w) as i64;
        c0[c] = sample_byte(img, 0, h - 1, c, ch, w) as i64;
        dy[c] = b[c] - a[c];
        dx[c] = c0[c] - a[c];
    }
    let dw = (w - 1) as i64;
    let dh = (h - 1) as i64;
    let d = dw * dh;
    let half = d / 2;
    // Verify extrapolated bottom-right and a centre sample before the scan.
    for &(x, y) in &[(w - 1, h - 1), (w / 2, h / 2)] {
        let xv = x as i64;
        let yv = y as i64;
        let base = (y * w + x) * ch;
        for c in 0..ch {
            let n = dy[c] * xv * dh + dx[c] * yv * dw;
            let p = a[c] + (n + half).div_euclid(d);
            if !(0..=255).contains(&p) {
                return None;
            }
            let err = img.samples[base + c] as i64 - p;
            if !(-1..=1).contains(&err) {
                return None;
            }
        }
    }
    let mut corrections = Vec::new();
    let mut count = 0u32;
    let mut prev = -1i64;
    let mut n = [0i64; 3];
    for y in 0..h {
        for c in 0..ch {
            n[c] = dx[c] * (y as i64) * dw;
        }
        for x in 0..w {
            let base = (y * w + x) * ch;
            for c in 0..ch {
                let p = a[c] + (n[c] + half).div_euclid(d);
                if !(0..=255).contains(&p) {
                    return None;
                }
                let actual = img.samples[base + c] as i64;
                let err = actual - p;
                if !(-1..=1).contains(&err) {
                    return None;
                }
                if err != 0 {
                    let j = (base + c) as i64;
                    let gap = (j - prev - 1) as u64;
                    let code64 = 2 * gap + u64::from(err < 0);
                    if code64 > u32::MAX as u64 {
                        return None;
                    }
                    push_varint(&mut corrections, code64 as u32);
                    prev = j;
                    count += 1;
                    if fixed + 1 + corrections.len() > budget {
                        return None;
                    }
                }
                n[c] += dy[c] * dh;
            }
        }
    }
    let mut out = Vec::with_capacity(fixed + 5 + corrections.len());
    for c in 0..ch {
        out.push(a[c] as u8);
        out.push(b[c] as u8);
        out.push(c0[c] as u8);
    }
    push_varint(&mut out, count);
    out.extend_from_slice(&corrections);
    if out.len() > budget {
        return None;
    }
    Some(out)
}

#[cfg(feature = "encoder")]
fn is_shorter(best: &Option<(u8, Vec<u8>)>, len: usize) -> bool {
    match best {
        None => true,
        Some((_, p)) => len < p.len(),
    }
}

/// Try the verified v19 structural payloads (kinds 1..5) for the current
/// Auto level-2 8-bit request. Returns the shortest accepted payload, ties
/// going to the lower kind. All candidates verify every sample before use.
#[cfg(feature = "encoder")]
fn select_structural(img: &ImageData) -> Option<(u8, Vec<u8>)> {
    if img.bits != 8 {
        return None;
    }
    let ch = img.channels as usize;
    if ch != 1 && ch != 3 {
        return None;
    }
    let w = img.width as usize;
    let h = img.height as usize;
    if w == 0 || h == 0 {
        return None;
    }
    let pixels = w.checked_mul(h)?;
    if pixels < 4096 {
        return None;
    }
    if img.samples.len() != pixels.checked_mul(ch)? {
        return None;
    }
    let budget = structural_budget(w, h, ch);
    if budget == 0 {
        return None;
    }
    // Kind 1 is strictly shorter than every other kind when it applies.
    if let Some(p) = structural_constant(img, w, h, ch) {
        if p.len() <= budget {
            return Some((1, p));
        }
    }
    let mut best: Option<(u8, Vec<u8>)> = None;
    if rows_match_row0(img, w, h, ch) {
        if let Some(p) = structural_runs(img, w, h, ch, budget) {
            if p.len() <= budget && is_shorter(&best, p.len()) {
                best = Some((2, p));
            }
        }
        let min_ramp = 2 * ch;
        if w > 1
            && min_ramp <= budget
            && match &best {
                None => true,
                Some((_, p)) => min_ramp < p.len(),
            }
        {
            let (p3, p4) = structural_ramps(img, w, h, ch, budget);
            if let Some(p) = p3 {
                if is_shorter(&best, p.len()) {
                    best = Some((3, p));
                }
            } else if let Some(p) = p4 {
                if is_shorter(&best, p.len()) {
                    best = Some((4, p));
                }
            }
        }
    }
    let min_plane = 3 * ch + 1;
    if min_plane <= budget
        && match &best {
            None => true,
            Some((_, p)) => min_plane < p.len(),
        }
    {
        if let Some(p) = structural_plane(img, w, h, ch, budget) {
            if p.len() <= budget && is_shorter(&best, p.len()) {
                best = Some((5, p));
            }
        }
    }
    best
}

#[cfg(feature = "encoder")]
fn encode_structural(
    img: &ImageData,
    kind: u8,
    payload: Vec<u8>,
    suggest_ext: &str,
) -> Result<Vec<u8>, String> {
    let header = Header {
        width: img.width,
        height: img.height,
        channels: img.channels,
        bits: img.bits,
        color: ColorMode::None,
        crc: crc32_image(img),
        suggest_ext: suggest_ext.to_string(),
        kind,
        feature_mask: 0,
        flat_mode: 0,
        flat_config: FlatConfig::default(),
    };
    let mut out = write_header(&header);
    // 30 fixed bytes + 16-byte v19 kind/mask area + one extension byte.
    if out.len() != 47 {
        return Err("internal error: unexpected v19 header length".into());
    }
    if out[30] != kind || out[31..46].iter().any(|&b| b != 0) {
        return Err("internal error: invalid v19 header".into());
    }
    out.extend_from_slice(&payload);
    Ok(out)
}

#[cfg(feature = "decoder")]
fn decode_structural(
    width: u32,
    height: u32,
    channels: u8,
    kind: u8,
    feature_mask: u32,
    payload: &[u8],
) -> Result<Vec<u16>, String> {
    if feature_mask != 0 {
        return Err("structural v19 kind requires a zero feature mask".into());
    }
    let w = width as usize;
    let h = height as usize;
    let ch = channels as usize;
    let total = w
        .checked_mul(h)
        .and_then(|n| n.checked_mul(ch))
        .ok_or("image dimensions overflow")?;
    if total > MAX_SAMPLES {
        return Err("image is too large to decode".into());
    }
    match kind {
        1 => {
            if payload.len() != ch {
                return Err("kind 1 payload must be exactly one pixel tuple".into());
            }
            let mut out = Vec::with_capacity(total);
            for _ in 0..w * h {
                for &b in payload {
                    out.push(b as u16);
                }
            }
            Ok(out)
        }
        2 => {
            if ch != 1 && ch != 3 {
                return Err("kind 2 requires one or three channels".into());
            }
            let mut row = Vec::with_capacity(w * ch);
            let mut pos = 0usize;
            let mut x = 0usize;
            while x < w {
                let len_minus_one = read_varint(payload, &mut pos)?;
                let run = (len_minus_one as usize)
                    .checked_add(1)
                    .ok_or("kind 2 run length overflow")?;
                if run > w - x {
                    return Err("kind 2 run exceeds remaining row width".into());
                }
                if payload.len() - pos < ch {
                    return Err("truncated kind 2 row tuple".into());
                }
                let tuple = &payload[pos..pos + ch];
                pos += ch;
                for _ in 0..run {
                    row.extend_from_slice(tuple);
                }
                x += run;
            }
            if pos != payload.len() {
                return Err("trailing bytes in kind 2 payload".into());
            }
            if row.len() != w * ch {
                return Err("kind 2 row width mismatch".into());
            }
            let mut out = Vec::with_capacity(total);
            for _ in 0..h {
                for &b in &row {
                    out.push(b as u16);
                }
            }
            Ok(out)
        }
        3 | 4 => {
            if w <= 1 {
                return Err("horizontal ramp kind requires width > 1".into());
            }
            if payload.len() != 2 * ch {
                return Err("horizontal ramp payload must contain first/last per channel".into());
            }
            let mut first = [0u8; 3];
            let mut last = [0u8; 3];
            for c in 0..ch {
                first[c] = payload[2 * c];
                last[c] = payload[2 * c + 1];
            }
            let d = (w - 1) as i64;
            let half = d / 2;
            let mut row = Vec::with_capacity(w * ch);
            for x in 0..w {
                let xv = x as i64;
                for c in 0..ch {
                    let delta = last[c] as i64 - first[c] as i64;
                    let p = if kind == 3 {
                        first[c] as i64 + (delta * xv).div_euclid(d)
                    } else {
                        first[c] as i64 + (delta * xv + half).div_euclid(d)
                    };
                    if !(0..=255).contains(&p) {
                        return Err("horizontal ramp sample out of range".into());
                    }
                    row.push(p as u8);
                }
            }
            let mut out = Vec::with_capacity(total);
            for _ in 0..h {
                for &b in &row {
                    out.push(b as u16);
                }
            }
            Ok(out)
        }
        5 => {
            if w <= 1 || h <= 1 {
                return Err("kind 5 requires width and height > 1".into());
            }
            if payload.len() < 3 * ch + 1 {
                return Err("truncated kind 5 payload".into());
            }
            let mut a = [0i64; 3];
            let mut b = [0i64; 3];
            let mut c0 = [0i64; 3];
            let mut dy = [0i64; 3];
            let mut dx = [0i64; 3];
            for c in 0..ch {
                let some = 3 * c;
                a[c] = payload[some] as i64;
                b[c] = payload[some + 1] as i64;
                c0[c] = payload[some + 2] as i64;
                dy[c] = b[c] - a[c];
                dx[c] = c0[c] - a[c];
            }
            let dw = (w - 1) as i64;
            let dh = (h - 1) as i64;
            let d = dw * dh;
            let half = d / 2;
            let mut out = vec![0u16; total];
            let mut n = [0i64; 3];
            for y in 0..h {
                for c in 0..ch {
                    n[c] = dx[c] * (y as i64) * dw;
                }
                for x in 0..w {
                    let base = (y * w + x) * ch;
                    for c in 0..ch {
                        let p = a[c] + (n[c] + half).div_euclid(d);
                        if !(0..=255).contains(&p) {
                            return Err("kind 5 plane sample out of range".into());
                        }
                        out[base + c] = p as u16;
                        n[c] += dy[c] * dh;
                    }
                }
            }
            let mut pos = 3 * ch;
            let count = read_varint(payload, &mut pos)? as usize;
            if count > total {
                return Err("kind 5 correction count exceeds sample count".into());
            }
            let mut prev = -1i64;
            for _ in 0..count {
                let code = read_varint(payload, &mut pos)?;
                let gap = (code >> 1) as u64;
                let sign = code & 1 != 0;
                let j = (prev as i128) + 1 + gap as i128;
                if j < 0 || j >= total as i128 {
                    return Err("kind 5 correction index out of range".into());
                }
                let idx = j as usize;
                let v = out[idx] as i32 + if sign { -1 } else { 1 };
                if !(0..=255).contains(&v) {
                    return Err("kind 5 correction sample out of range".into());
                }
                out[idx] = v as u16;
                prev = j as i64;
            }
            if pos != payload.len() {
                return Err("trailing bytes in kind 5 payload".into());
            }
            Ok(out)
        }
        _ => Err(format!("unsupported v19 kind {kind}")),
    }
}

/// Version-9 output-extension codes. `0` means no suggested extension.
#[cfg(feature = "encoder")]
fn ext_code(ext: &str) -> u8 {
    match ext.to_ascii_lowercase().as_str() {
        "png" => 1,
        "bmp" => 2,
        "tif" => 3,
        "ppm" => 4,
        "pgm" => 5,
        "pnm" => 6,
        "tga" => 7,
        _ => 0,
    }
}

#[cfg(feature = "decoder")]
fn ext_name(code: u8) -> Result<&'static str, String> {
    Ok(match code {
        0 => "",
        1 => "png",
        2 => "bmp",
        3 => "tif",
        4 => "ppm",
        5 => "pgm",
        6 => "pnm",
        7 => "tga",
        other => return Err(format!("invalid output-extension code {other}")),
    })
}

#[cfg(feature = "encoder")]
fn write_header(h: &Header) -> Vec<u8> {
    let mut out = Vec::with_capacity(HEADER_LEN + h.suggest_ext.len());
    out.extend_from_slice(MAGIC);
    out.push(VERSION);
    out.push(h.color.to_u8());
    out.push(h.channels);
    out.push(h.bits);
    out.extend_from_slice(&h.width.to_le_bytes());
    out.extend_from_slice(&h.height.to_le_bytes());
    out.extend_from_slice(&h.crc.to_le_bytes());
    out.extend_from_slice(&TUNING_BYTES);
    out.push(h.kind);
    out.extend_from_slice(&h.feature_mask.to_le_bytes());
    out.push(h.flat_mode);
    out.extend_from_slice(&h.flat_config.to_bytes());
    out.push(ext_code(&h.suggest_ext));
    out
}

#[cfg(feature = "decoder")]
fn parse_header(data: &[u8]) -> Result<(Header, usize), String> {
    if data.len() < HEADER_LEN {
        return Err("file too short to be a PAQ2D image".into());
    }
    if &data[0..5] != MAGIC {
        return Err("not a PAQ2D file (bad magic)".into());
    }
    let version = data[5];
    if version != VERSION {
        return Err(format!("unsupported format version {version}"));
    }
    let flags = data[6];
    if flags & 0xc0 != 0 {
        return Err("unsupported legacy layout flags".into());
    }
    let color = ColorMode::from_u8(flags & 0x3f)?;
    let channels = data[7];
    let bits = data[8];
    let width = u32::from_le_bytes(data[9..13].try_into().unwrap());
    let height = u32::from_le_bytes(data[13..17].try_into().unwrap());
    let crc = u32::from_le_bytes(data[17..21].try_into().unwrap());
    let tuning_raw: [u8; 9] = data[21..30].try_into().unwrap();
    if tuning_raw != TUNING_BYTES {
        return Err("invalid model parameters in header".into());
    }
    let area: [u8; V19_AREA_LEN] = data[HEADER_PREFIX..HEADER_PREFIX + V19_AREA_LEN]
        .try_into()
        .unwrap();
    let kind = area[0];
    let feature_mask = u32::from_le_bytes(area[1..5].try_into().unwrap());
    let flat_mode = area[5];
    let cfg_area: [u8; FlatConfig::BYTES] = area[6..16].try_into().unwrap();
    let flat_config = FlatConfig::from_bytes(&cfg_area)?;
    validate_current_header(
        kind,
        feature_mask,
        flat_mode,
        flat_config,
        color,
        channels,
        bits,
        width,
        height,
    )?;
    let ext_code = data[HEADER_PREFIX + V19_AREA_LEN];
    let suggest_ext = ext_name(ext_code)?.to_string();
    Ok((
        Header {
            width,
            height,
            channels,
            bits,
            color,
            crc,
            suggest_ext,
            kind,
            feature_mask,
            flat_mode,
            flat_config,
        },
        HEADER_LEN,
    ))
}

#[derive(Clone, Copy, Debug)]
#[cfg(feature = "encoder")]
pub struct EncodeOptions {
    /// Reversible colour transform. Current flat-top5 streams choose between
    /// the G / R-G / B-G and R / B-R / G-R transforms on 8-bit RGB images.
    pub color: ColorMode,
}

#[cfg(feature = "encoder")]
impl Default for EncodeOptions {
    fn default() -> Self {
        Self {
            color: ColorMode::Auto,
        }
    }
}

/// Encode a raw image into the current `.paq` container.
#[cfg(feature = "encoder")]
pub fn encode(img: &ImageData, opts: EncodeOptions, suggest_ext: &str) -> Result<Vec<u8>, String> {
    validate(img)?;
    if opts.color != ColorMode::Auto {
        return Err("explicit colour transforms are not supported by the current format".into());
    }
    if let Some((kind, payload)) = select_structural(img) {
        return encode_structural(img, kind, payload, suggest_ext);
    }
    if img.bits != 8 || (img.channels != 3 && img.channels != 4) {
        return Err("flat-top5 requires an 8-bit RGB or RGBA image".into());
    }
    if img.width < 2 || img.height < 2 {
        return Err("flat-top5 requires width and height >= 2".into());
    }
    let alpha_mask = if img.channels == 4 {
        if img.samples.chunks_exact(4).all(|px| px[3] == 255) {
            1
        } else if img.width >= 4 && img.height >= 4 {
            0x1e
        } else {
            0
        }
    } else {
        0
    };
    let fm = FLAT_TOP5_BASE_MASK | alpha_mask;
    encode_flat_top5_profile(img, suggest_ext, fm)
}

#[cfg(feature = "encoder")]
fn encode_flat_top5_profile(
    img: &ImageData,
    suggest_ext: &str,
    mut feature_mask: u32,
) -> Result<Vec<u8>, String> {
    let alpha = feature_mask & ALPHA_FEATURES_IMPLEMENTED;
    let region = feature_mask & REGION_COPY_FEATURE;
    let orient_bit = feature_mask & FLAT_ORIENT_FEATURE;
    if feature_mask != FLAT_TOP5_BASE_MASK | alpha | region | orient_bit {
        return Err("invalid flat-top5 feature mask".into());
    }
    if img.channels == 3 && alpha != 0 {
        return Err("RGB flat stream cannot use alpha routes".into());
    }
    if img.channels == 4 && alpha == 1 && img.samples.chunks_exact(4).any(|px| px[3] != 255) {
        return Err("implicit opaque alpha requires all-255 alpha".into());
    }
    let orient = if orient_bit == 0 {
        choose_orientation(img)
    } else {
        1
    };
    let oriented;
    let source = if orient != 0 {
        oriented = transpose_image(img);
        &oriented
    } else {
        img
    };
    let color = choose_color_mode(source);
    let mut work = source.clone();
    color_forward(&mut work, color);
    if orient != 0 {
        feature_mask |= FLAT_ORIENT_FEATURE;
    }
    let mut region_sel = None;
    if region == 0
        && (source.channels == 3 || source.channels == 4)
        && source.bits == 8
    {
        if let Some(sel) = choose_region_phase(&work, alpha) {
            feature_mask |= REGION_COPY_FEATURE;
            region_sel = Some(sel);
        }
    }
    let config = choose_flat_config(source, &work, region_sel.is_some());
    encode_current_stream(
        img,
        &work,
        suggest_ext,
        feature_mask,
        CURRENT_FLAT_MODE,
        color,
        config,
        orient,
        region_sel,
    )
}

/// Reversible 90-degree transpose: swaps both dimensions and x/y positions.
fn transpose_image(img: &ImageData) -> ImageData {
    let w = img.width as usize;
    let h = img.height as usize;
    let ch = img.channels as usize;
    let mut samples = vec![0u16; w * h * ch];
    for y in 0..h {
        for x in 0..w {
            let src = (y * w + x) * ch;
            let dst = (x * h + y) * ch;
            samples[dst..dst + ch].copy_from_slice(&img.samples[src..src + ch]);
        }
    }
    ImageData {
        width: img.height,
        height: img.width,
        channels: img.channels,
        bits: img.bits,
        samples,
    }
}

/// Deterministic sampled directional-structure selector. Counts adjacent
/// sampled row and column pairs that agree in all channels; strongly
/// column-repetitive (vertical-strip) graphics benefit from transposing the
/// scan layout, while natural/VN images and horizontal-strip content tie or
/// favour the baseline orientation.
#[cfg(feature = "encoder")]
fn choose_orientation(img: &ImageData) -> u8 {
    if img.channels != 3 || img.bits != 8 || img.width < 64 || img.height < 64 {
        return 0;
    }
    const SAMPLES: usize = 64;
    let w = img.width as usize;
    let h = img.height as usize;
    let samples = &img.samples;
    let mut xs = [0usize; SAMPLES];
    let mut ys = [0usize; SAMPLES];
    for i in 0..SAMPLES {
        xs[i] = (i * w) / SAMPLES;
        ys[i] = (i * h) / SAMPLES;
    }
    let mut row_matches = 0usize;
    for &y in ys.iter() {
        if y + 1 >= h {
            continue;
        }
        let a = y * w * 3;
        let b = (y + 1) * w * 3;
        let mut eq = true;
        for &x in xs.iter() {
            let ia = a + x * 3;
            let ib = b + x * 3;
            if samples[ia] != samples[ib]
                || samples[ia + 1] != samples[ib + 1]
                || samples[ia + 2] != samples[ib + 2]
            {
                eq = false;
                break;
            }
        }
        if eq {
            row_matches += 1;
        }
    }
    let mut col_matches = 0usize;
    for &x in xs.iter() {
        if x + 1 >= w {
            continue;
        }
        let mut eq = true;
        for &y in ys.iter() {
            let ia = (y * w + x) * 3;
            let ib = ia + 3;
            if samples[ia] != samples[ib]
                || samples[ia + 1] != samples[ib + 1]
                || samples[ia + 2] != samples[ib + 2]
            {
                eq = false;
                break;
            }
        }
        if eq {
            col_matches += 1;
        }
    }
    if col_matches >= 8 && col_matches > row_matches.saturating_mul(2) {
        1
    } else {
        0
    }
}

/// Pick a reversible colour layout from sampled spatial residual entropies.
///
/// Low-entropy/graphic images can spend most of their bits on a single lane;
/// putting the green/base lane first helps those layouts, while a symmetric
/// low-energy image keeps the green lane in the middle. Normal small-profile
/// images use the blue-base difference layout unless the green-base difference
/// entropy trade-off is mild and strictly lower, or sampled channel activity,
/// casts, zero-residual rates and G-B spread favour the hybrid red-base or
/// sign-flipped blue-base layouts. Large ultraflat images with substantial
/// sampled R-G spread use the G / R-G / G-B layout instead of DiffGFirst.
/// Small-profile gates also use sampled directional R/G gradients (signed
/// mean and spread), conditional residual spread and lane-residual covariance;
/// tonal/saturation-clipped small RGB images returned as hybrid or blue-base
/// difference layouts fall back to plain green-base Diff. RGBA streams select
/// colour layouts for their RGB lanes from sampled residual entropy,
/// raw-channel entropy, raw-red residual spread and the small-profile gates,
/// keeping alpha untouched; their default is Diff.
/// Large RGBA streams sample only non-transparent pixels when fully
/// transparent pixels contain zero RGB or uncorrelated neighbour noise, use
/// the weighted raw/mixed fallback for low-contrast mid-spread inputs, choose
/// DiffBR for low-spread synthetic graphics, route sparse low-energy alpha
/// layers to RawBGR, and route dense mid-energy alpha-masked UI to DiffRBAlt.
/// Large RGB streams keep the weighted fallback for correlated low-contrast
/// mid-spread inputs, use the detailed red/blue-base gates for high-spread
/// natural images (with sampled clipping and channel level-coverage gates
/// routing contrast-stretched images back to Diff), prefer raw channel order
/// for raw-dominant smooth graphics (including dense correlated
/// continuous-tone low-spread gradients) and high-contrast mid-spread natural
/// inputs, route medium-energy UI screenshot variants to raw B/R/G or dense
/// color-enhanced UI to green-flipped layouts, route saturated dark
/// red-dominant natural images to the flipped green-first layout, route dense
/// high-occupancy saturated natural images with strong blue activity or low
/// red conditional spread to the flipped blue-base layout, default other
/// low-spread natural images to Diff (portrait inputs retain the weighted
/// fallback), and choose DiffBR for low-spread low-correlation graphics.
#[cfg(feature = "encoder")]
fn choose_color_mode(img: &ImageData) -> ColorMode {
    if (img.channels != 3 && img.channels != 4) || img.bits != 8 {
        return ColorMode::Diff;
    }
    let w = img.width as usize;
    let h = img.height as usize;
    if w < 2 || h < 2 {
        return ColorMode::Diff;
    }
    let ch = img.channels as usize;
    const SMALL_PROFILE_MAX: usize = 2_000_000;
    const MIN_RELIABLE_SAMPLES: usize = 262_144;
    let total_samples = img.samples.len();
    if total_samples < MIN_RELIABLE_SAMPLES {
        return if img.channels == 4 {
            ColorMode::Diff
        } else {
            ColorMode::DiffRB
        };
    }
    let is_small = total_samples < SMALL_PROFILE_MAX;
    let detailed = is_small || img.channels == 3;
    let mut skip_transparent = false;
    let mut alpha_zero = 0u32;
    let mut alpha_partial = 0u32;
    if ch == 4 && !is_small {
        const CHECK_STEP: usize = 16;
        let mut trans = 0u32;
        let mut partial_alpha = 0u32;
        let mut zero = 0u32;
        let mut res_n = 0u32;
        let mut res_abs = 0u64;
        let mut yy = 0usize;
        while yy < h {
            let mut xx = 0usize;
            while xx < w {
                let i = (yy * w + xx) * ch;
                let alpha = img.samples[i + 3];
                if alpha == 0 {
                    trans += 1;
                    let r = img.samples[i] as i32;
                    let g = img.samples[i + 1] as i32;
                    let b = img.samples[i + 2] as i32;
                    if r == 0 && g == 0 && b == 0 {
                        zero += 1;
                    }
                    if xx > 0 {
                        let li = i - ch;
                        let lr = img.samples[li] as i32;
                        let lg = img.samples[li + 1] as i32;
                        let lb = img.samples[li + 2] as i32;
                        let ad = |a: i32, b: i32| -> u64 {
                            let d = (a - b) & 255;
                            d.min(256 - d) as u64
                        };
                        res_abs += ad(r, lr) + ad(g, lg) + ad(b, lb);
                        res_n += 1;
                    }
                } else if alpha < 255 {
                    partial_alpha += 1;
                }
                xx += CHECK_STEP;
            }
            yy += CHECK_STEP;
        }
        alpha_zero = trans;
        alpha_partial = partial_alpha;
        let grid_n = (((h + CHECK_STEP - 1) / CHECK_STEP)
            * ((w + CHECK_STEP - 1) / CHECK_STEP)) as u32;
        if trans >= 64 && trans * 200 >= grid_n && trans * 100 <= grid_n * 99 {
            if zero * 100 >= trans * 98 {
                skip_transparent = true;
            } else if res_n >= 32 {
                let mean = res_abs as f64 / (res_n as f64 * 3.0);
                if mean > 45.0 {
                    skip_transparent = true;
                }
            }
        }
    }
    let get = |x: usize, y: usize| -> (i32, i32, i32) {
        let i = (y * w + x) * ch;
        let s = &img.samples[i..i + 3];
        (s[0] as i32, s[1] as i32, s[2] as i32)
    };
    let mut hist_cur = [[0u32; 256]; 3];
    let mut hist_alt = [[0u32; 256]; 3];
    let mut hist_raw = [[0u32; 256]; 3];
    let mut hist_new = [[0u32; 256]; 3];
    let mut hist_base = [[0u32; 256]; 3];
    let mut hist_blue = [0u32; 256];
    let mut blue_samples: Vec<u8> = Vec::new();
    let mut sum_g = 0.0f64;
    let mut sum_b = 0.0f64;
    let mut sum_g2 = 0.0f64;
    let mut sum_b2 = 0.0f64;
    let mut sum_gb = 0.0f64;
    let mut sum_r = 0.0f64;
    let mut sum_r2 = 0.0f64;
    let mut sum_gr = 0.0f64;
    let mut sum_rg = 0.0f64;
    let mut sum_rg2 = 0.0f64;
    let mut sum_dgb = 0.0f64;
    let mut sum_dgb2 = 0.0f64;
    let mut sum_dbg = 0.0f64;
    let mut sum_dbg2 = 0.0f64;
    let mut sum_red_abs = 0.0f64;
    let mut sum_red_abs2 = 0.0f64;
    let mut sum_gdy = 0.0f64;
    let mut sum_gdy2 = 0.0f64;
    let mut sum_gdy_signed = 0.0f64;
    let mut sum_rdy_signed = 0.0f64;
    let mut sum_alt_r0 = 0.0f64;
    let mut sum_alt_r1 = 0.0f64;
    let mut sum_alt_r0_2 = 0.0f64;
    let mut sum_alt_r1_2 = 0.0f64;
    let mut sum_alt_r01 = 0.0f64;
    let mut sum_base_r0 = 0.0f64;
    let mut sum_base_r2 = 0.0f64;
    let mut sum_base_r02 = 0.0f64;
    let mut clip_dark = 0u32;
    let mut clip_bright = 0u32;
    let mut used_levels = [[0u64; 4]; 3];
    let step = 8usize;
    let mut n = 0u32;
    let map_cur = |r: i32, g: i32, b: i32| -> [i32; 3] {
        [(r - g) & 255, g, (b - g) & 255]
    };
    let map_alt = |r: i32, g: i32, b: i32| -> [i32; 3] {
        [(b - r) & 255, (g - r) & 255, r]
    };
    let map_raw = |r: i32, g: i32, b: i32| -> [i32; 3] { [b, g, r] };
    let map_new = |r: i32, g: i32, b: i32| -> [i32; 3] {
        [(g - b) & 255, b, (r - b) & 255]
    };
    let map_base = |r: i32, g: i32, b: i32| -> [i32; 3] {
        [(r - b) & 255, (g - b) & 255, b]
    };
    let mut y = 0usize;
    while y < h {
        let mut x = 0usize;
        while x < w {
            if skip_transparent && img.samples[(y * w + x) * ch + 3] == 0 {
                x += step;
                continue;
            }
            let (r, g, b) = get(x, y);
            let (ru, gu, bu) = (r as usize, g as usize, b as usize);
            used_levels[0][ru >> 6] |= 1u64 << (ru & 63);
            used_levels[1][gu >> 6] |= 1u64 << (gu & 63);
            used_levels[2][bu >> 6] |= 1u64 << (bu & 63);
            if r == 0 || g == 0 || b == 0 {
                clip_dark += 1;
            }
            if r == 255 || g == 255 || b == 255 {
                clip_bright += 1;
            }
            let cur = map_cur(r, g, b);
            let alt = map_alt(r, g, b);
            let raw = map_raw(r, g, b);
            let new = map_new(r, g, b);
            let base = map_base(r, g, b);
            let (l_cur, l_alt, l_raw, l_new, l_base, l_blue, l_red) = if x > 0 {
                let (lr, lg, lb) = get(x - 1, y);
                (
                    map_cur(lr, lg, lb),
                    map_alt(lr, lg, lb),
                    map_raw(lr, lg, lb),
                    map_new(lr, lg, lb),
                    map_base(lr, lg, lb),
                    lb,
                    lr,
                )
            } else {
                ([0; 3], [0; 3], [0; 3], [0; 3], [0; 3], 0, 0)
            };
            let (u_cur, u_alt, u_raw, u_new, u_base, u_blue, u_red) = if y > 0 {
                let (ur, ug, ub) = get(x, y - 1);
                (
                    map_cur(ur, ug, ub),
                    map_alt(ur, ug, ub),
                    map_raw(ur, ug, ub),
                    map_new(ur, ug, ub),
                    map_base(ur, ug, ub),
                    ub,
                    ur,
                )
            } else {
                ([0; 3], [0; 3], [0; 3], [0; 3], [0; 3], 0, 0)
            };
            let (ul_cur, ul_alt, ul_raw, ul_new, ul_base, ul_blue, ul_red) = if x > 0 && y > 0 {
                let (dr, dg, db) = get(x - 1, y - 1);
                (
                    map_cur(dr, dg, db),
                    map_alt(dr, dg, db),
                    map_raw(dr, dg, db),
                    map_new(dr, dg, db),
                    map_base(dr, dg, db),
                    db,
                    dr,
                )
            } else {
                ([0; 3], [0; 3], [0; 3], [0; 3], [0; 3], 0, 0)
            };
            let mut alt_r0 = 0.0f64;
            let mut alt_r1 = 0.0f64;
            let mut base_r0 = 0.0f64;
            let mut base_r2 = 0.0f64;
            for c in 0..3 {
                let med = |l: i32, u: i32, ul: i32| -> i32 {
                    let mx = l.max(u);
                    let mn = l.min(u);
                    if ul >= mx {
                        mn
                    } else if ul <= mn {
                        mx
                    } else {
                        l + u - ul
                    }
                };
                let pc = med(l_cur[c], u_cur[c], ul_cur[c]);
                let pa = med(l_alt[c], u_alt[c], ul_alt[c]);
                let pr = med(l_raw[c], u_raw[c], ul_raw[c]);
                let pn = med(l_new[c], u_new[c], ul_new[c]);
                let pb = med(l_base[c], u_base[c], ul_base[c]);
                hist_cur[c][((cur[c] - pc) & 255) as usize] += 1;
                hist_alt[c][((alt[c] - pa) & 255) as usize] += 1;
                hist_raw[c][((raw[c] - pr) & 255) as usize] += 1;
                hist_new[c][((new[c] - pn) & 255) as usize] += 1;
                hist_base[c][((base[c] - pb) & 255) as usize] += 1;
                if detailed {
                    let ar = ((alt[c] - pa) & 255) as f64;
                    if c == 0 {
                        alt_r0 = ar;
                    } else if c == 1 {
                        alt_r1 = ar;
                    }
                    let br = ((base[c] - pb) & 255) as f64;
                    if c == 0 {
                        base_r0 = br;
                    } else if c == 2 {
                        base_r2 = br;
                    }
                }
            }
            if !is_small {
                let rg = ((r - g) & 255) as f64;
                sum_rg += rg;
                sum_rg2 += rg * rg;
            }
            let mx_red = l_red.max(u_red);
            let mn_red = l_red.min(u_red);
            let pred_red = if ul_red >= mx_red {
                mn_red
            } else if ul_red <= mn_red {
                mx_red
            } else {
                l_red + u_red - ul_red
            };
            let red_res = ((r - pred_red) & 255) as i32;
            let red_abs = red_res.min(256 - red_res) as f64;
            sum_red_abs += red_abs;
            sum_red_abs2 += red_abs * red_abs;
            if detailed {
                let mx = l_blue.max(u_blue);
                let mn = l_blue.min(u_blue);
                let pred_blue = if ul_blue >= mx {
                    mn
                } else if ul_blue <= mn {
                    mx
                } else {
                    l_blue + u_blue - ul_blue
                };
                hist_blue[((b - pred_blue) & 255) as usize] += 1;
                blue_samples.push(b as u8);
                let rf = r as f64;
                let gf = g as f64;
                let bf = b as f64;
                sum_b += bf;
                sum_g += gf;
                sum_b2 += bf * bf;
                sum_g2 += gf * gf;
                sum_gb += gf * bf;
                sum_r += rf;
                sum_r2 += rf * rf;
                sum_gr += ((g - r) & 255) as f64;
                let dgb = ((g - b) & 255) as f64;
                sum_dgb += dgb;
                sum_dgb2 += dgb * dgb;
                let dbg = ((b - g) & 255) as f64;
                sum_dbg += dbg;
                sum_dbg2 += dbg * dbg;
                let dgy = ((g - u_cur[1]) & 255) as f64;
                sum_gdy += dgy;
                sum_gdy2 += dgy * dgy;
                sum_gdy_signed += if dgy >= 128.0 { dgy - 256.0 } else { dgy };
                let dry = ((r - u_red) & 255) as f64;
                sum_rdy_signed += if dry >= 128.0 { dry - 256.0 } else { dry };
                sum_alt_r0 += alt_r0;
                sum_alt_r1 += alt_r1;
                sum_alt_r0_2 += alt_r0 * alt_r0;
                sum_alt_r1_2 += alt_r1 * alt_r1;
                sum_alt_r01 += alt_r0 * alt_r1;
                sum_base_r0 += base_r0;
                sum_base_r2 += base_r2;
                sum_base_r02 += base_r0 * base_r2;
            }
            n += 1;
            x += step;
        }
        y += step;
    }
    let ent = |hist: &[u32; 256]| -> f64 {
        let total = n as f64;
        let mut sum = 0.0f64;
        for &count in hist.iter() {
            if count != 0 {
                let c = count as f64;
                sum += c * libm::log2(c);
            }
        }
        if total > 0.0 {
            total * libm::log2(total) - sum
        } else {
            0.0
        }
    };
    let inv_n = 1.0 / n.max(1) as f64;
    let cur_lane = [
        ent(&hist_cur[0]) * inv_n,
        ent(&hist_cur[1]) * inv_n,
        ent(&hist_cur[2]) * inv_n,
    ];
    let base_lane = [
        ent(&hist_base[0]) * inv_n,
        ent(&hist_base[1]) * inv_n,
        ent(&hist_base[2]) * inv_n,
    ];
    let cur_sum = cur_lane[0] + cur_lane[1] + cur_lane[2];
    let base_sum = base_lane[0] + base_lane[1] + base_lane[2];
    let base_spread = base_lane[0].max(base_lane[1]).max(base_lane[2])
        - base_lane[0].min(base_lane[1]).min(base_lane[2]);
    let alt_lane = [
        ent(&hist_alt[0]) * inv_n,
        ent(&hist_alt[1]) * inv_n,
        ent(&hist_alt[2]) * inv_n,
    ];
    let new_lane = [
        ent(&hist_new[0]) * inv_n,
        ent(&hist_new[1]) * inv_n,
        ent(&hist_new[2]) * inv_n,
    ];
    let raw_hb = ent(&hist_raw[0]) * inv_n;
    let raw_hg = ent(&hist_raw[1]) * inv_n;
    let raw_hr = ent(&hist_raw[2]) * inv_n;
    let raw_sum = raw_hb + raw_hg + raw_hr;
    let raw_range = (raw_hb.max(raw_hg).max(raw_hr) - raw_hb.min(raw_hg).min(raw_hr)).abs();
    let dark_clip = clip_dark as f64 * inv_n;
    let bright_clip = clip_bright as f64 * inv_n;
    let channel_occupancy = |bits: &[u64; 4]| -> f64 {
        let mut unique = 0u32;
        let mut lo = 256usize;
        let mut hi = 0usize;
        for (word_idx, &word) in bits.iter().enumerate() {
            if word == 0 {
                continue;
            }
            unique += word.count_ones();
            let base = word_idx * 64;
            lo = lo.min(base + word.trailing_zeros() as usize);
            hi = hi.max(base + 63 - word.leading_zeros() as usize);
        }
        let span = hi.saturating_sub(lo) + 1;
        unique as f64 / span as f64
    };
    let max_occupancy = channel_occupancy(&used_levels[0])
        .max(channel_occupancy(&used_levels[1]))
        .max(channel_occupancy(&used_levels[2]));
    let (blue_mean, blue_madv, corr_gb, blue_med_h) = if detailed {
        let nf = n.max(1) as f64;
        let mean_b = sum_b / nf;
        let mut abs_sum = 0.0f64;
        for &v in &blue_samples {
            abs_sum += (v as f64 - mean_b).abs();
        }
        let var_g = sum_g2 - sum_g * sum_g / nf;
        let var_b = sum_b2 - sum_b * sum_b / nf;
        let cov = sum_gb - sum_g * sum_b / nf;
        let corr = if var_g > 0.0 && var_b > 0.0 {
            cov / (var_g.sqrt() * var_b.sqrt())
        } else {
            0.0
        };
        (mean_b, abs_sum / nf, corr, ent(&hist_blue) * inv_n)
    } else {
        (0.0, 0.0, 0.0, 0.0)
    };
    let (
        mean_r,
        std_r,
        g_std,
        mean_gr,
        rb_std1,
        gf_std2,
        red_abs_std,
        r_zero,
        dir_g_dy_mean,
        dir_g_dy_std,
        dir_r_dy_mean,
        ra_cstd1,
        rb_rcov02,
    ) = if detailed {
        let nf = n.max(1) as f64;
        let mean_r = sum_r / nf;
        let std_r = (sum_r2 / nf - mean_r * mean_r).max(0.0).sqrt();
        let mean_g = sum_g / nf;
        let g_std = (sum_g2 / nf - mean_g * mean_g).max(0.0).sqrt();
        let mean_gr = sum_gr / nf;
        let mean_dgb = sum_dgb / nf;
        let rb_std1 = (sum_dgb2 / nf - mean_dgb * mean_dgb).max(0.0).sqrt();
        let mean_dbg = sum_dbg / nf;
        let gf_std2 = (sum_dbg2 / nf - mean_dbg * mean_dbg).max(0.0).sqrt();
        let mean_red_abs = sum_red_abs / nf;
        let red_abs_std =
            (sum_red_abs2 / nf - mean_red_abs * mean_red_abs).max(0.0).sqrt();
        let r_zero = hist_raw[2][0] as f64 / nf;
        let mean_gdy = sum_gdy / nf;
        let dir_g_dy_std = (sum_gdy2 / nf - mean_gdy * mean_gdy).max(0.0).sqrt();
        let dir_g_dy_mean = sum_gdy_signed / nf;
        let dir_r_dy_mean = sum_rdy_signed / nf;
        let ma0 = sum_alt_r0 / nf;
        let ma1 = sum_alt_r1 / nf;
        let va0 = (sum_alt_r0_2 / nf - ma0 * ma0).max(0.0);
        let va1 = (sum_alt_r1_2 / nf - ma1 * ma1).max(0.0);
        let cova = sum_alt_r01 / nf - ma0 * ma1;
        let ra_cstd1 = if va0 > 0.0 {
            (va1 - cova * cova / va0).max(0.0).sqrt()
        } else {
            va1.sqrt()
        };
        let mb0 = sum_base_r0 / nf;
        let mb2 = sum_base_r2 / nf;
        let rb_rcov02 = sum_base_r02 / nf - mb0 * mb2;
        (
            mean_r,
            std_r,
            g_std,
            mean_gr,
            rb_std1,
            gf_std2,
            red_abs_std,
            r_zero,
            dir_g_dy_mean,
            dir_g_dy_std,
            dir_r_dy_mean,
            ra_cstd1,
            rb_rcov02,
        )
    } else {
        let red_abs_std = if img.channels == 4 {
            let nf = n.max(1) as f64;
            let mean_red_abs = sum_red_abs / nf;
            (sum_red_abs2 / nf - mean_red_abs * mean_red_abs).max(0.0).sqrt()
        } else {
            0.0
        };
        (
            0.0,
            0.0,
            0.0,
            0.0,
            0.0,
            0.0,
            red_abs_std,
            0.0,
            0.0,
            0.0,
            0.0,
            0.0,
            0.0,
        )
    };
    let detailed_gate = |large: bool| -> Option<ColorMode> {
        let dh1 = cur_lane[1] - base_lane[1];
        let dh2 = cur_lane[2] - base_lane[2];
        if dh1 <= 1.0 && dh2 >= -1.0 && cur_sum < base_sum - 0.05 {
            return Some(ColorMode::Diff);
        }
        let blue_madv_gate = if large { 38.5 } else { 39.75 };
        if (blue_madv > blue_madv_gate && blue_med_h < 5.8)
            || (corr_gb < 0.75 && blue_med_h < 4.7 && blue_mean > 70.0)
            || mean_gr <= 35.0
            || mean_gr >= 196.0
            || mean_r >= 155.0
            || (red_abs_std > 14.0 && gf_std2 > 90.5)
        {
            if g_std > 91.0 {
                return Some(ColorMode::DiffAlt);
            }
            if dir_r_dy_mean < -1.5 {
                return Some(ColorMode::DiffAltFlipG);
            }
            if large && dir_r_dy_mean < -0.3 {
                return Some(ColorMode::Diff);
            }
            if dir_g_dy_std <= 110.0 || dir_g_dy_mean > 1.9 {
                return Some(ColorMode::DiffRB);
            }
            return Some(ColorMode::DiffRHybrid);
        }
        if rb_std1 <= 12.0 {
            return Some(if large {
                ColorMode::DiffRCenter
            } else {
                ColorMode::DiffRBFlipG
            });
        }
        if ra_cstd1 <= 79.0 {
            return Some(ColorMode::DiffRBFlipG);
        }
        if (r_zero > 0.21 && std_r <= 50.0)
            || mean_r <= 88.0
            || rb_rcov02 >= 520.0
        {
            return Some(ColorMode::DiffRBFlipR);
        }
        None
    };
    let weighted_large_fallback = || -> ColorMode {
        let weights = [1.0f64, 1.8, 0.3];
        let mut score_cur = 0.0;
        let mut score_alt = 0.0;
        let mut score_new = 0.0;
        for c in 0..3 {
            score_cur += weights[c] * cur_lane[c];
            score_alt += weights[c] * alt_lane[c];
            score_new += weights[c] * new_lane[c];
        }
        if score_alt >= score_cur {
            if score_new < score_cur - 0.5 {
                return ColorMode::DiffRBAlt;
            }
            return ColorMode::Diff;
        }
        if score_alt < score_cur - 0.8 {
            return ColorMode::DiffAlt;
        }
        if raw_sum > 12.8 && raw_range < 0.7 {
            ColorMode::MixBGR
        } else if raw_sum > 9.5 && raw_sum < 10.5 && raw_range < 0.3 {
            ColorMode::DiffBR
        } else {
            ColorMode::RawBGR
        }
    };
    let dense_rflip_gate =
        max_occupancy >= 0.97 && (blue_madv > 40.0 || ra_cstd1 < 108.0);
    // Tonal contrast stretching expands channel ranges and leaves histogram
    // gaps in every channel, while saturation clipping keeps dense level
    // coverage. The signed-difference layouts selected by the activity gates
    // lose to plain green-base Diff on this clipped class.
    let tonal_clipped_diff = |mode: ColorMode| -> bool {
        matches!(
            mode,
            ColorMode::DiffRHybrid | ColorMode::DiffRBFlipR | ColorMode::DiffRB
        ) && max_occupancy <= 0.95
            && dark_clip > 0.006
            && (dark_clip > 0.02 || bright_clip > 0.006)
    };
    if img.channels == 4 {
        if !is_small {
            if base_sum < 2.0 {
                if raw_sum + 0.02 < base_sum {
                    return ColorMode::RawBRG;
                }
                let grayscale = skip_transparent
                    && base_spread >= 0.75 * base_sum;
                if base_sum < 0.55 {
                    return if grayscale {
                        ColorMode::DiffGFirst
                    } else if skip_transparent
                        && red_abs_std > 7.5
                        && base_spread < 0.015 * base_sum
                    {
                        ColorMode::RawBGR
                    } else {
                        ColorMode::Diff
                    };
                }
                let nf = n.max(1) as f64;
                let mean_rg = sum_rg / nf;
                let df_l1_std = (sum_rg2 / nf - mean_rg * mean_rg).max(0.0).sqrt();
                if df_l1_std > 15.0 {
                    let flip_threshold = if skip_transparent { 10.0 } else { 7.5 };
                    return if red_abs_std >= flip_threshold {
                        ColorMode::DiffGFlipB
                    } else {
                        ColorMode::Diff
                    };
                }
                let red_limit = if skip_transparent { 16.0 } else { 12.0 };
                if base_sum > 1.5 && red_abs_std < red_limit {
                    return ColorMode::Diff;
                }
                return ColorMode::DiffGFirst;
            }
            if base_sum < 5.0 && raw_sum < 0.8 * base_sum {
                return ColorMode::RawBGR;
            }
            if base_sum < 6.0 {
                if base_spread > 0.7 && red_abs_std < 8.0 {
                    return ColorMode::MixGR;
                }
                // Low-energy alpha-masked UI: raw channel order preserves
                // sparse translucent layers better than green-base Diff.
                if alpha_zero + alpha_partial > 0
                    && base_spread <= 0.5
                    && max_occupancy >= 0.80
                    && cur_sum > base_sum
                {
                    return ColorMode::RawBGR;
                }
                return ColorMode::Diff;
            }
            let rgba_vn_like = !skip_transparent
                && raw_sum <= 1.10 * base_sum
                && ((base_spread >= 0.70
                    && base_spread <= 0.80
                    && raw_range <= 0.65)
                    || (base_spread >= 0.90 && raw_range > 0.80));
            if rgba_vn_like {
                return weighted_large_fallback();
            }
            if base_spread < 0.2 && raw_sum < base_sum {
                return ColorMode::DiffBR;
            }
            // Mid-energy alpha-masked UI with dense occupied levels favors
            // the centered blue-base layout over green-base Diff.
            if alpha_zero + alpha_partial > 0
                && base_sum >= 8.0
                && base_spread <= 0.5
                && max_occupancy >= 0.97
                && (!skip_transparent || alpha_partial == 0)
            {
                return ColorMode::DiffRBAlt;
            }
            return ColorMode::Diff;
        }
        if base_sum < 0.5 {
            return ColorMode::Diff;
        }
        if base_sum < 2.0 {
            return if red_abs_std > 12.0 * base_sum {
                ColorMode::DiffGFirst
            } else {
                ColorMode::Diff
            };
        }
        if base_sum < 5.0 && raw_sum < 0.8 * base_sum {
            return ColorMode::RawBRG;
        }
        if base_sum < 6.0 {
            if base_spread > 0.7 && red_abs_std < 8.0 {
                return ColorMode::MixGR;
            }
            if base_spread < 0.3 && raw_sum > 3.5 {
                return ColorMode::DiffRCenter;
            }
            return ColorMode::Diff;
        }
        if base_spread <= 0.1 && raw_sum > 15.0 && raw_range < 0.05 {
            return ColorMode::Diff;
        }
        let dh1 = cur_lane[1] - base_lane[1];
        let dh2 = cur_lane[2] - base_lane[2];
        if dh1 <= 1.0 && dh2 >= -1.0 && cur_sum < base_sum - 0.05 {
            return ColorMode::Diff;
        }
        if (blue_madv > 39.75 && blue_med_h < 5.8)
            || (corr_gb < 0.75 && blue_med_h < 4.7 && blue_mean > 70.0)
            || mean_gr <= 35.0
            || mean_gr >= 196.0
            || mean_r >= 155.0
            || (red_abs_std > 14.0 && gf_std2 > 90.5)
        {
            if g_std > 91.0 {
                return ColorMode::DiffAlt;
            }
            if dir_r_dy_mean < -1.5 {
                return ColorMode::DiffAltFlipG;
            }
            if dir_g_dy_std <= 110.0 || dir_g_dy_mean > 1.9 {
                return ColorMode::DiffRB;
            }
            return ColorMode::DiffRHybrid;
        }
        if rb_std1 <= 12.0 || ra_cstd1 <= 79.0 {
            return ColorMode::DiffRBFlipG;
        }
        if (r_zero > 0.21 && std_r <= 50.0)
            || mean_r <= 88.0
            || rb_rcov02 >= 520.0
        {
            return ColorMode::DiffRBFlipR;
        }
        return ColorMode::DiffRB;
    }
    if base_sum < 2.0 {
        if !is_small {
            let nf = n.max(1) as f64;
            let mean_rg = sum_rg / nf;
            let df_l1_std = (sum_rg2 / nf - mean_rg * mean_rg).max(0.0).sqrt();
            if df_l1_std > 15.0 {
                return ColorMode::DiffGFlipB;
            }
        }
        return ColorMode::DiffGFirst;
    }
    if base_sum < 6.0 {
        if base_spread > 0.7 {
            return ColorMode::MixGR;
        }
        // Large, non-ultraflat images whose raw and current-layout sampled
        // residual entropies both exceed the blue-base layout benefit from
        // retaining raw channel order (e.g. opaque full-screen game captures).
        if !is_small && base_sum < 5.0 && cur_sum > base_sum {
            let raw_sum =
                (ent(&hist_raw[0]) + ent(&hist_raw[1]) + ent(&hist_raw[2])) * inv_n;
            if raw_sum > base_sum {
                return ColorMode::RawBGR;
            }
        }
        // Dense, strongly correlated continuous-tone graphics (smooth
        // rendered gradients) keep raw spatial residual entropy below both
        // the blue-base and green-base differenced layouts even when it does
        // not reach the stricter 0.8x dominance margin.
        if !is_small
            && max_occupancy >= 0.95
            && corr_gb >= 0.80
            && raw_sum < base_sum
            && raw_sum < cur_sum
        {
            return ColorMode::RawBGR;
        }
        // Raw channel order wins when the raw spatial residual is much
        // smaller than both the blue-base and current green-base layouts.
        if !is_small && raw_sum < 0.8 * base_sum && raw_sum < cur_sum {
            return ColorMode::RawBGR;
        }
        return ColorMode::DiffRCenter;
    }
    if total_samples < SMALL_PROFILE_MAX {
        if let Some(mode) = detailed_gate(false) {
            // Limit the small-profile tonal-clipping fallback to the
            // activity-gated blue-base/hybrid layouts; the zero-residual
            // red-flip path and steep positive vertical red activity keep
            // their signed-difference layouts.
            if tonal_clipped_diff(mode)
                && matches!(mode, ColorMode::DiffRHybrid | ColorMode::DiffRB)
                && dir_r_dy_mean < 1.6
            {
                return ColorMode::Diff;
            }
            return mode;
        }
        return ColorMode::DiffRB;
    }
    let vn_like = base_spread >= 0.65
        && base_spread <= 0.95
        && raw_range > 0.10
        && raw_sum <= 1.10 * base_sum
        && mean_gr < 190.0
        && corr_gb > 0.82;
    if vn_like {
        return weighted_large_fallback();
    }
    // Raw-dominant smooth graphics (e.g. rendered gradient backgrounds)
    // compress better in raw channel order despite higher differenced cost.
    if raw_sum < 0.8 * base_sum && raw_sum < cur_sum {
        return ColorMode::RawBGR;
    }
    if base_spread >= 1.0 {
        // Dense color-enhanced UI screenshots keep a low raw residual next to
        // a high green-base residual; the flipped green-first layout fits
        // their saturated channel ordering better than green-base Diff.
        if base_sum >= 7.0
            && base_sum <= 11.0
            && base_spread >= 1.25
            && base_spread <= 1.80
            && max_occupancy >= 0.95
            && corr_gb >= 0.45
            && corr_gb <= 0.65
            && blue_madv >= 25.0
            && blue_madv <= 33.0
            && blue_med_h >= 1.5
            && blue_med_h <= 2.8
            && mean_gr >= 125.0
            && mean_gr <= 150.0
            && mean_r >= 115.0
            && mean_r <= 135.0
            && raw_sum < base_sum
            && cur_sum > raw_sum + 2.0
        {
            return ColorMode::DiffGFlipB;
        }
        if let Some(mode) = detailed_gate(true) {
            if tonal_clipped_diff(mode) {
                return ColorMode::Diff;
            }
            if mode == ColorMode::Diff && dense_rflip_gate {
                return ColorMode::DiffRBFlipR;
            }
            return mode;
        }
        if dense_rflip_gate {
            return ColorMode::DiffRBFlipR;
        }
        return ColorMode::Diff;
    }
    // Saturated dark red-dominant natural images with moderate spread and
    // dense level occupancy compress better in the flipped green-first layout
    // than in raw B/R/G order or green-base Diff.
    if base_sum >= 8.5
        && base_sum <= 11.0
        && cur_sum < base_sum
        && raw_sum > base_sum
        && base_spread >= 0.30
        && base_spread <= 0.60
        && max_occupancy >= 0.98
        && corr_gb >= 0.60
        && corr_gb <= 0.80
        && blue_madv >= 38.0
        && blue_madv <= 52.0
        && mean_gr >= 55.0
        && mean_gr <= 95.0
        && mean_r >= 40.0
        && mean_r <= 70.0
        && std_r >= 30.0
        && std_r <= 45.0
    {
        return ColorMode::DiffGFlipB;
    }
    // High-contrast mid-spread natural images increase blue activity while
    // keeping correlated channels; raw order preserves their clipped
    // transitions better than differenced layouts.
    if base_spread < 0.7
        && corr_gb > 0.5
        && corr_gb < 0.85
        && blue_madv > 43.0
        && raw_sum > base_sum
    {
        return if blue_madv > 51.0 {
            ColorMode::RawBGR
        } else {
            ColorMode::RawBRG
        };
    }
    if w < h {
        return weighted_large_fallback();
    }
    if base_spread < 0.2 && corr_gb < 0.1 && raw_sum < base_sum {
        return ColorMode::DiffBR;
    }
    // Medium-energy UI screenshot variants with moderate spread and
    // green-red activity compress better in raw B/R/G order than green-base
    // Diff; the stronger raw residual and channel means separate them from
    // natural images.
    if base_sum >= 8.5
        && base_sum <= 11.0
        && base_spread >= 0.18
        && base_spread <= 0.50
        && max_occupancy >= 0.85
        && corr_gb >= 0.50
        && corr_gb <= 0.70
        && blue_madv >= 18.0
        && blue_madv <= 35.0
        && mean_gr >= 140.0
        && mean_r >= 90.0
        && mean_r <= 130.0
        && raw_sum > base_sum
        && cur_sum > raw_sum
    {
        return ColorMode::RawBRG;
    }
    // Dense high-occupancy natural images with strong blue activity or low
    // red conditional residual spread favor the flipped blue-base layout
    // over plain green-base Diff.
    if dense_rflip_gate {
        return ColorMode::DiffRBFlipR;
    }
    ColorMode::Diff
}

/// Sample every eighth pixel and return per-lane median-residual entropy
/// (bits per sampled pixel), per-lane zero-residual fractions, and the
/// overall zero-residual fraction in transformed image lane order.
#[cfg(feature = "encoder")]
fn sampled_lane_entropies(img: &ImageData) -> Option<([f64; 3], [f64; 3], f64)> {
    if img.channels != 3 || img.bits != 8 {
        return None;
    }
    let w = img.width as usize;
    let h = img.height as usize;
    if w < 2 || h < 2 {
        return None;
    }
    let get = |x: usize, y: usize| -> [i32; 3] {
        let i = (y * w + x) * 3;
        let s = &img.samples[i..i + 3];
        [s[0] as i32, s[1] as i32, s[2] as i32]
    };
    let mut hist = [[0u32; 256]; 3];
    let mut n = 0u32;
    let step = 8usize;
    let mut y = 0usize;
    while y < h {
        let mut x = 0usize;
        while x < w {
            let cur = get(x, y);
            let left = if x > 0 { get(x - 1, y) } else { [0; 3] };
            let up = if y > 0 { get(x, y - 1) } else { [0; 3] };
            let ul = if x > 0 && y > 0 { get(x - 1, y - 1) } else { [0; 3] };
            for c in 0..3 {
                let pred = med_predict(left[c] as u32, up[c] as u32, ul[c] as u32) as i32;
                hist[c][((cur[c] - pred) & 255) as usize] += 1;
            }
            n += 1;
            x += step;
        }
        y += step;
    }
    if n == 0 {
        return None;
    }
    let ent = |hist: &[u32; 256]| -> f64 {
        let total = n as f64;
        let mut sum = 0.0f64;
        for &count in hist.iter() {
            if count != 0 {
                let c = count as f64;
                sum += c * libm::log2(c);
            }
        }
        (total * libm::log2(total) - sum) / total
    };
    let zeros = [
        hist[0][0] as f64 / n as f64,
        hist[1][0] as f64 / n as f64,
        hist[2][0] as f64 / n as f64,
    ];
    let zero = (hist[0][0] + hist[1][0] + hist[2][0]) as f64 / (3.0 * n as f64);
    Some(([ent(&hist[0]), ent(&hist[1]), ent(&hist[2])], zeros, zero))
}

/// Medium-energy non-region graphics (red-dominant residual lanes with
/// moderate zero fraction) form a distinct cost-gated class from low-energy
/// screen/crop graphics and from photo/plasma streams.
#[cfg(feature = "encoder")]
fn is_medium_graphics(mean: f64, zero: f64, h: &[f64; 3]) -> bool {
    mean >= 2.5 && mean < 4.2 && zero > 0.55 && zero < 0.72 && h[0] > h[1] + 0.10
}

/// Near-balanced medium-energy RGB graphics (red/green residual entropy
/// within a narrow band, higher zero fraction and lower mean).
#[cfg(feature = "encoder")]
fn is_balanced_rgb_graphics(mean: f64, zero: f64, h: &[f64; 3]) -> bool {
    mean >= 2.5
        && mean < 3.1
        && zero > 0.68
        && zero < 0.75
        && h[0] > h[1] - 0.02
        && h[0] < h[1] + 0.08
}

/// Saturated medium-energy RGB graphics (green-lane entropy clearly above
/// red, moderate-high zero fraction and higher mean).
#[cfg(feature = "encoder")]
fn is_green_dominant_rgb_graphics(mean: f64, zero: f64, h: &[f64; 3]) -> bool {
    mean >= 3.1 && mean < 3.6 && zero > 0.60 && zero < 0.70 && h[1] > h[0] + 0.08
}

/// Shared fast-refit menu for medium-energy balanced graphics (RGBA medium
/// graphs, RGB contrast and RGB saturation graph subclasses).
#[cfg(feature = "encoder")]
fn apply_medium_balanced_graphics(cfg: &mut FlatConfig) {
    cfg.schedules = [1, 2, 2];
    cfg.solver_iters = [1, 0, 0];
    cfg.neighbor_weight = [1, 2, 2];
    cfg.candidate = 3;
    cfg.solver_init = [1, 1, 1];
}

/// Dense medium-energy RGB graphics/UI (high zero fraction and high residual
/// occupancy across all three lanes) share the balanced fast-refit menu rather
/// than the sparse graph low-mean menu.
#[cfg(feature = "encoder")]
fn is_dense_medium_rgb_graphics(
    mean: f64,
    zero: f64,
    h: &[f64; 3],
    occ: &[f64; 3],
) -> bool {
    is_medium_graphics(mean, zero, h)
        && zero > 0.635
        && occ[0] > 0.90
        && occ[1] > 0.90
        && occ[2] > 0.90
}

/// Dense high-activity graphics/UI (very low zero-residual fraction and
/// mid-to-high residual entropy) form a separate large-profile class from
/// sparse screenshots, screen-like crops, photos and random noise.
#[cfg(feature = "encoder")]
fn is_dense_high_activity_graphics(mean: f64, zero: f64) -> bool {
    mean >= 1.5 && mean < 6.0 && zero < 0.05
}

/// Dense RGB graphics/UI with moderate mean and low blue-lane residual
/// entropy prefer faster (not very-fast) counter adaptation; higher-activity
/// and low-mean dense RGB patterns prefer very-fast counter adaptation.
#[cfg(feature = "encoder")]
fn dense_rgb_schedules(mean: f64, h: &[f64; 3]) -> [u8; 3] {
    if mean >= 2.5 && mean < 4.0 && h[0] < 2.35 {
        [1, 1, 1]
    } else {
        [2, 2, 2]
    }
}

/// Near-low-energy non-region RGB/RGBA graphics/UI with balanced red/green
/// residual entropy (higher zero fraction and lower mean than medium graphs,
/// distinct from low-energy region-copy screens and high-contrast screenshots).
#[cfg(feature = "encoder")]
fn is_near_low_energy_graphics(mean: f64, zero: f64, h: &[f64; 3]) -> bool {
    mean >= 1.25
        && mean < 1.75
        && zero > 0.82
        && zero < 0.88
        && (h[0] - h[1]).abs() < 0.12
}

/// Near-low-energy RGBA UI/screenshot-style graphics with a clear blue-lane
/// residual-entropy deficit and high zero fraction. Distinct from balanced
/// near-low graphics, low-energy region-copy screens and sparse noise.
#[cfg(feature = "encoder")]
fn is_near_low_energy_rgba_ui(mean: f64, zero: f64, h: &[f64; 3]) -> bool {
    mean >= 1.25
        && mean < 2.1
        && zero > 0.72
        && zero < 0.90
        && h[0] + 0.12 < h[1]
}

/// Sparse alpha-masked RGBA UI/graphics: moderate-low residual entropy with a
/// high zero-residual fraction, distinct from ultra-flat screens, dense
/// high-activity RGBA patterns and balanced near-low graphics.
#[cfg(feature = "encoder")]
fn is_sparse_alpha_rgba_ui(mean: f64, zero: f64) -> bool {
    mean >= 1.0 && mean < 1.5 && zero > 0.87
}

/// Choose the self-describing flat-top5 configuration. Small-profile images
/// reinvest table space in wider counter tables and, for high-activity
/// images, select per-lane fast-refit cadence and solver iteration menu codes
/// from lane residual entropy/zero statistics; blue switches to every-row
/// refits at the 4-iteration tier in the high-entropy/non-sparse-blue band.
/// Lower-activity non-flat images keep the fallback cadence/iteration menu;
/// larger RGB images keep the sampled-residual BGR schedule classifier, and
/// low-energy region-copy graphics (RGB or RGBA) opt into the large-profile
/// zero-initial/frozen red solver, neighbour-weight and shorter-window
/// candidate menu. Screen-like region-copy graphics additionally select the
/// faster red schedule when red residual entropy is not below green.
/// Medium-energy non-region graphics select channel-specific fast schedules
/// and solver menus: RGB graph-like inputs use all-fast schedule, red-freeze,
/// blue 10-iteration and 5-row candidate; RGBA inputs and RGB balanced/saturated
/// graph subclasses share the fast-red schedule, 16-row candidate and
/// zero-initialized menu; dense high-occupancy medium RGB graphics share that
/// balanced menu, while sparse high-mean RGB graphs select a 16-row green/blue
/// 8-iteration variant. Low-energy screen-like graphics include the
/// zero-fraction boundary subclass down to 0.88. Dense high-activity RGBA
/// graphics/UI select fast red and very-fast green/blue schedules, unit own
/// weights, a 16-row Gram window and zero-initialized predictors; dense RGB
/// graphics select fast or very-fast schedules by blue-lane entropy structure
/// with the same unit-weight, 16-row, zero-initialized solver menu; near-low-
/// energy non-region RGB/RGBA graphics with balanced lane entropy select
/// very-fast schedules and unit own weights; near-low-energy RGBA UI graphics
/// with a blue-lane residual-entropy deficit select fast schedules, unit own
/// weights, a 16-row Gram window and zero-initialized predictors. Sparse
/// alpha-masked RGBA UI graphics select fast red and very-fast green/blue
/// schedules with unit own weights, a 16-row Gram window and zero-initialized
/// predictors.
#[cfg(feature = "encoder")]
fn choose_flat_config(img: &ImageData, work: &ImageData, region_active: bool) -> FlatConfig {
    let mut cfg = FlatConfig::default();
    if (img.channels != 3 && img.channels != 4) || img.bits != 8 {
        return cfg;
    }
    if img.samples.len() < 2_000_000 {
        if img.channels != 3 {
            return cfg;
        }
        if img.samples.len() >= 262_144 {
            cfg.wide_tables = true;
            if let Some((h, zeros, _zero)) = sampled_lane_entropies(work) {
                let mean = (h[0] + h[1] + h[2]) / 3.0;
                if mean >= 1.0 {
                    if mean >= 2.5 {
                        cfg.cadence = [1, 1, 1];
                        let blue_dense = h[2] > 5.3 && h[2] < 6.0 && zeros[2] > 0.11;
                        if blue_dense {
                            cfg.cadence[2] = 2;
                        }
                        cfg.solver_iters = [
                            if h[0] >= 2.9 && h[0] < 5.5 && zeros[0] >= 0.24 {
                                6
                            } else if h[0] > 2.7 && h[0] < 5.5 && zeros[0] > 0.32 {
                                6
                            } else {
                                4
                            },
                            if h[1] >= 2.7 && h[1] < 3.6 {
                                if h[1] < 2.85 || h[1] >= 2.92 { 6 } else { 5 }
                            } else {
                                4
                            },
                            if !blue_dense && zeros[2] >= 0.185 && zeros[2] < 0.30 {
                                5
                            } else {
                                4
                            },
                        ];
                    } else {
                        cfg.cadence = [0, 0, 3];
                        cfg.solver_iters = [2, 2, 2];
                    }
                }
            }
        }
        return cfg;
    }
    let w = img.width as usize;
    let h = img.height as usize;
    if w < 2 || h < 2 {
        return cfg;
    }
    let ch = img.channels as usize;
    let get = |x: usize, y: usize| -> [i32; 3] {
        let i = (y * w + x) * ch;
        let s = &img.samples[i..i + 3];
        [s[2] as i32, s[1] as i32, s[0] as i32]
    };
    let mut hist = [[0u32; 256]; 3];
    let mut n = 0u32;
    let step = 8usize;
    let mut y = 0usize;
    while y < h {
        let mut x = 0usize;
        while x < w {
            let cur = get(x, y);
            let left = if x > 0 { get(x - 1, y) } else { [0; 3] };
            let up = if y > 0 { get(x, y - 1) } else { [0; 3] };
            let ul = if x > 0 && y > 0 { get(x - 1, y - 1) } else { [0; 3] };
            for c in 0..3 {
                let pred = med_predict(left[c] as u32, up[c] as u32, ul[c] as u32) as i32;
                hist[c][((cur[c] - pred) & 255) as usize] += 1;
            }
            n += 1;
            x += step;
        }
        y += step;
    }
    if n == 0 {
        return cfg;
    }
    let ent = |hist: &[u32; 256]| -> f64 {
        let total = n as f64;
        let mut sum = 0.0f64;
        for &count in hist.iter() {
            if count != 0 {
                let c = count as f64;
                sum += c * libm::log2(c);
            }
        }
        total * libm::log2(total) - sum
    };
    let mean = (ent(&hist[0]) + ent(&hist[1]) + ent(&hist[2])) / (3.0 * n as f64);
    let zero = (hist[0][0] + hist[1][0] + hist[2][0]) as f64 / (3.0 * n as f64);
    let h = [ent(&hist[0]) / n as f64, ent(&hist[1]) / n as f64, ent(&hist[2]) / n as f64];
    let occ = [
        hist[0].iter().filter(|&&count| count != 0).count() as f64 / 256.0,
        hist[1].iter().filter(|&&count| count != 0).count() as f64 / 256.0,
        hist[2].iter().filter(|&&count| count != 0).count() as f64 / 256.0,
    ];
    if img.channels == 3 {
        let code = if mean < 1.25 {
            2
        } else if mean < 3.18 {
            1
        } else {
            0
        };
        cfg.schedules = [code; 3];
    }
    if region_active && mean < 1.25 && zero > 0.88 {
        let screen_like = if img.channels == 4 {
            h[0] + 0.01 >= h[1] && zero < 0.97
        } else {
            h[0] + 0.01 >= h[1]
        };
        if screen_like {
            cfg.schedules = [1, 2, 2];
        } else if img.channels == 4 {
            cfg.schedules = [2, 2, 2];
        }
        // Large-profile low-energy region-copy graphics: zero-initialize all
        // lane predictors, freeze red and run green/blue at 6 iterations,
        // pool each lane with unit own weight, and select the 5-row Gram
        // window.
        cfg.solver_iters = [1, 5, 5];
        cfg.neighbor_weight = [1, 1, 1];
        cfg.candidate = 1;
        cfg.solver_init = [1, 1, 1];
    } else if is_medium_graphics(mean, zero, &h) {
        if img.channels == 4 {
            // Medium-energy non-region RGBA graphics.
            apply_medium_balanced_graphics(&mut cfg);
        } else if is_dense_medium_rgb_graphics(mean, zero, &h, &occ) {
            // Dense high-occupancy medium-energy RGB graphics/UI.
            apply_medium_balanced_graphics(&mut cfg);
        } else if mean >= 3.4 {
            // High-mean medium-energy RGB graphics: all-fast schedules,
            // frozen red, 8-iteration green/blue, 16-row candidate window and
            // zero-initialized predictors.
            cfg.schedules = [1, 1, 1];
            cfg.solver_iters = [1, 0, 0];
            cfg.neighbor_weight = [1, 2, 2];
            cfg.candidate = 3;
            cfg.solver_init = [1, 1, 1];
        } else {
            // Medium-energy non-region RGB graphics: all-fast schedules,
            // frozen red, 8/10 green/blue iterations, own weight 1/2/2 and
            // 5-row candidate window with default initial predictor weights.
            cfg.schedules = [1, 1, 1];
            cfg.solver_iters = [1, 0, 6];
            cfg.neighbor_weight = [1, 2, 2];
            cfg.candidate = 1;
        }
    } else if img.channels == 3
        && (is_balanced_rgb_graphics(mean, zero, &h)
            || is_green_dominant_rgb_graphics(mean, zero, &h))
    {
        apply_medium_balanced_graphics(&mut cfg);
    } else if img.channels == 4 && is_dense_high_activity_graphics(mean, zero) {
        // Dense high-activity RGBA graphics/UI: fast red and very-fast
        // green/blue schedules, unit own weights, 16-row candidate window and
        // zero-initialized predictors.
        cfg.schedules = [1, 2, 2];
        cfg.neighbor_weight = [1, 1, 1];
        cfg.candidate = 3;
        cfg.solver_init = [1, 1, 1];
    } else if img.channels == 3 && is_dense_high_activity_graphics(mean, zero) {
        // Dense high-activity RGB graphics/UI: entropy-tiered fast/very-fast
        // schedules with unit own weights, 16-row candidate window and
        // zero-initialized predictors.
        cfg.schedules = dense_rgb_schedules(mean, &h);
        cfg.neighbor_weight = [1, 1, 1];
        cfg.candidate = 3;
        cfg.solver_init = [1, 1, 1];
    } else if (img.channels == 3 || img.channels == 4)
        && !region_active
        && is_near_low_energy_graphics(mean, zero, &h)
    {
        // Near-low-energy non-region RGB/RGBA graphics/UI with balanced lane
        // entropy: very-fast schedules with unit neighbour weights.
        cfg.schedules = [2, 2, 2];
        cfg.neighbor_weight = [1, 1, 1];
    } else if img.channels == 4 && is_near_low_energy_rgba_ui(mean, zero, &h) {
        // Near-low-energy RGBA UI graphics with a blue-lane entropy deficit:
        // fast schedules, unit own weights, 16-row candidate window and
        // zero-initialized predictors.
        cfg.schedules = [1, 1, 1];
        cfg.neighbor_weight = [1, 1, 1];
        cfg.candidate = 3;
        cfg.solver_init = [1, 1, 1];
    } else if img.channels == 4 && is_sparse_alpha_rgba_ui(mean, zero) {
        // Sparse alpha-masked RGBA UI/graphics: fast red and very-fast
        // green/blue schedules, unit own weights, 16-row candidate window and
        // zero-initialized predictors.
        cfg.schedules = [1, 2, 2];
        cfg.neighbor_weight = [1, 1, 1];
        cfg.candidate = 3;
        cfg.solver_init = [1, 1, 1];
    }
    cfg
}

const REGION_TILE: usize = 16;

#[inline]
fn region_dims(w: usize, h: usize, ox: usize, oy: usize) -> (usize, usize) {
    let cols = if w >= ox + REGION_TILE {
        (w - ox) / REGION_TILE
    } else {
        0
    };
    let rows = if h >= oy + REGION_TILE {
        (h - oy) / REGION_TILE
    } else {
        0
    };
    (cols, rows)
}

#[inline(always)]
fn region_mode_at(
    modes: &[u8],
    cols: usize,
    rows: usize,
    ox: usize,
    oy: usize,
    x: usize,
    y: usize,
) -> u8 {
    if x < ox || y < oy {
        return 0;
    }
    let tx = (x - ox) / REGION_TILE;
    let ty = (y - oy) / REGION_TILE;
    if tx >= cols || ty >= rows {
        0
    } else {
        modes[ty * cols + tx]
    }
}

#[inline]
fn first_region_model_x(
    modes: &[u8],
    cols: usize,
    rows: usize,
    ox: usize,
    oy: usize,
    w: usize,
    y: usize,
) -> Option<usize> {
    if y < oy || rows == 0 || y >= oy + rows * REGION_TILE {
        return Some(0);
    }
    if ox > 0 || cols == 0 {
        return Some(0);
    }
    let ty = (y - oy) / REGION_TILE;
    for tx in 0..cols {
        if modes[ty * cols + tx] == 0 {
            return Some(tx * REGION_TILE);
        }
    }
    let right = cols * REGION_TILE;
    if right < w {
        Some(right)
    } else {
        None
    }
}

/// True when a region map copies a non-prefix RGB channel subset. Suffix
/// masks (blue, green+blue, alpha combinations) still code red before green
/// before blue whenever a channel is model-coded, keeping cross-channel
/// feature rows aligned; other masks need the baseline PARTIAL path.
fn region_has_partial_rgb(modes: &[u8], channels: usize) -> bool {
    channels >= 4
        && modes.iter().any(|&mode| {
            if mode == 0 {
                return false;
            }
            let rgb = region_copied_channels(mode, channels) & 0x07;
            !matches!(rgb, 0 | 4 | 6 | 7)
        })
}

#[inline]
fn region_copied_channels(mode: u8, channels: usize) -> u8 {
    if mode == 0 {
        0
    } else if mode == 1 || mode == 2 {
        if channels >= 4 {
            0x0f
        } else {
            0x07
        }
    } else {
        let idx = mode - 3;
        let mask = ((idx >> 1) + 1) & 0x0f;
        if channels >= 4 {
            mask
        } else {
            mask & 0x07
        }
    }
}

#[inline]
fn region_mode_dir(mode: u8) -> u8 {
    match mode {
        0 | 1 => 0,
        2 => 1,
        m => (m - 3) & 1,
    }
}

#[inline]
fn region_partial_mode(mask: u8, dir: u8) -> u8 {
    3 + ((mask - 1) << 1) + (dir & 1)
}

#[inline]
fn region_ctx_mode(mode: u8) -> usize {
    if mode <= 2 {
        mode as usize
    } else if (mode - 3) & 1 == 0 {
        1
    } else {
        2
    }
}

/// First model-coded byte position in a row for RGBA region maps.
fn first_region_model_byte(
    modes: &[u8],
    cols: usize,
    rows: usize,
    ox: usize,
    oy: usize,
    w: usize,
    y: usize,
    channels: usize,
) -> Option<(usize, usize)> {
    if y < oy || rows == 0 || y >= oy + rows * REGION_TILE {
        return Some((0, 0));
    }
    if ox > 0 || cols == 0 {
        return Some((0, 0));
    }
    let full = if channels >= 4 { 0x0f } else { 0x07 };
    let ty = (y - oy) / REGION_TILE;
    for tx in 0..cols {
        let mode = modes[ty * cols + tx];
        let mask = region_copied_channels(mode, channels);
        if mask != full {
            let coded = (!mask) & full;
            return Some((tx * REGION_TILE, coded.trailing_zeros() as usize));
        }
    }
    let right = cols * REGION_TILE;
    if right < w {
        Some((right, 0))
    } else {
        None
    }
}

#[cfg(feature = "encoder")]
fn region_tile_guaranteed_units(mode: u8, channels: usize, alpha_mask: u32) -> u64 {
    if mode == 0 {
        return 0;
    }
    let mask = region_copied_channels(mode, channels);
    let rgb_bits = (mask & 0x07).count_ones() as u64;
    let mut units = rgb_bits * (REGION_TILE * REGION_TILE * 23) as u64;
    if channels >= 4 && mask & 0x08 != 0 {
        let per_byte = match alpha_mask {
            0 => 23u64,
            // R06 implicit-opaque bypass costs zero model bits; the R07..R10
            // route paths code at least one arithmetic bit, whose minimum
            // cost is > 2 units of 1/65536 byte, so 2 is conservative.
            0x1e => 2,
            _ => 0,
        };
        units += per_byte * (REGION_TILE * REGION_TILE) as u64;
    }
    units
}

#[cfg(feature = "encoder")]
#[inline]
fn region_alpha_pixel_guaranteed_units(
    samples: &[u16],
    w: usize,
    x: usize,
    y: usize,
) -> u64 {
    // Mirrors the deterministic branch conditions and actual-value targets of
    // code_alpha_byte for the active 0x1e alpha route. A route hit costs one
    // bin (> 2 units); a route miss requests a residual costing at least two
    // more bins (> 6 units total); a pixel that falls through to the model
    // costs at least a full model-coded byte (> 23 units). Copying a repeated
    // alpha lane avoids that coding entirely.
    if x == 0 || y == 0 {
        return 23;
    }
    let px = (y * w + x) * 4 + 3;
    let a = samples[px] as u8;
    let l = samples[px - 4] as u8;
    let u = samples[px - w * 4] as u8;
    let ul = samples[px - w * 4 - 4] as u8;
    if l == 255 && l == u && u == ul {
        return if a == 255 { 2 } else { 6 };
    }
    if l == u && u == ul {
        return if a == l { 2 } else { 6 };
    }
    if l != u && (ul == l || ul == u) {
        let t = if ul == l { u } else { l };
        return if a == t { 2 } else { 6 };
    }
    let dl = (l as i32 - u as i32).abs();
    let du = (u as i32 - ul as i32).abs();
    if dl.max(du) <= 2 {
        let t = crate::model::med_predict(l as u32, u as u32, ul as u32) as u8;
        return if a == t { 2 } else { 6 };
    }
    23
}

#[cfg(feature = "encoder")]
fn region_alpha_guaranteed_total(img: &ImageData) -> u64 {
    let w = img.width as usize;
    let h = img.height as usize;
    let samples = &img.samples;
    let mut total = 0u64;
    for y in 0..h {
        for x in 0..w {
            total += region_alpha_pixel_guaranteed_units(samples, w, x, y);
        }
    }
    total
}

#[cfg(feature = "encoder")]
fn region_alpha_tile_units(
    img: &ImageData,
    ox: usize,
    oy: usize,
) -> Vec<u32> {
    let w = img.width as usize;
    let h = img.height as usize;
    let (cols, rows) = region_dims(w, h, ox, oy);
    let samples = &img.samples;
    let mut out = vec![0u32; cols * rows];
    for ty in 0..rows {
        for tx in 0..cols {
            let x0 = ox + tx * REGION_TILE;
            let y0 = oy + ty * REGION_TILE;
            let mut sum = 0u64;
            for y in y0..y0 + REGION_TILE {
                for x in x0..x0 + REGION_TILE {
                    sum += region_alpha_pixel_guaranteed_units(
                        samples, w, x, y,
                    );
                }
            }
            out[ty * cols + tx] = sum as u32;
        }
    }
    out
}

#[cfg(feature = "encoder")]
fn region_modes_guaranteed_units(
    img: &ImageData,
    ox: usize,
    oy: usize,
    modes: &[u8],
    channels: usize,
    alpha_mask: u32,
    alpha_tiles: Option<&[u32]>,
) -> u64 {
    let w = img.width as usize;
    let h = img.height as usize;
    let (cols, rows) = region_dims(w, h, ox, oy);
    let samples = &img.samples;
    let mut total = 0u64;
    for ty in 0..rows {
        for tx in 0..cols {
            let mode = modes[ty * cols + tx];
            if mode == 0 {
                continue;
            }
            let mask = region_copied_channels(mode, channels);
            let rgb_bits = (mask & 0x07).count_ones() as u64;
            let mut units =
                rgb_bits * (REGION_TILE * REGION_TILE * 23) as u64;
            if channels >= 4 && mask & 0x08 != 0 {
                match alpha_mask {
                    0 => units += (REGION_TILE * REGION_TILE * 23) as u64,
                    0x1e => {
                        if let Some(tiles) = alpha_tiles {
                            units += tiles[ty * cols + tx] as u64;
                        } else {
                            let x0 = ox + tx * REGION_TILE;
                            let y0 = oy + ty * REGION_TILE;
                            for y in y0..y0 + REGION_TILE {
                                for x in x0..x0 + REGION_TILE {
                                    units +=
                                        region_alpha_pixel_guaranteed_units(
                                            samples, w, x, y,
                                        );
                                }
                            }
                        }
                    }
                    _ => {}
                }
            }
            total += units;
        }
    }
    total
}

#[cfg(all(feature = "encoder", target_arch = "aarch64"))]
#[inline]
unsafe fn region_alpha_only_mask(
    samples: &[u16],
    off: usize,
    src: usize,
    row_stride: usize,
) -> u8 {
    use std::arch::aarch64::*;
    let p = samples.as_ptr();
    let first = *p.add(off + 3);
    let first_v = vdupq_n_u16(first);
    let mut varies = false;
    for r in 0..REGION_TILE {
        let a = p.add(off + r * row_stride);
        let b = p.add(src + r * row_stride);
        for half in [0usize, 32usize] {
            let ta = vld4q_u16(a.add(half)).3;
            let ba = vld4q_u16(b.add(half)).3;
            if vminvq_u16(vceqq_u16(ta, ba)) != u16::MAX {
                return 0;
            }
            if vminvq_u16(vceqq_u16(ta, first_v)) != u16::MAX {
                varies = true;
            }
        }
    }
    if varies {
        0x08
    } else {
        0
    }
}

#[cfg(all(feature = "encoder", not(target_arch = "aarch64")))]
#[inline]
unsafe fn region_alpha_only_mask(
    samples: &[u16],
    off: usize,
    src: usize,
    row_stride: usize,
) -> u8 {
    let first_alpha = samples[off + 3];
    let mut varies = false;
    for r in 0..REGION_TILE {
        let a = off + r * row_stride;
        let b = src + r * row_stride;
        for i in 0..REGION_TILE {
            let ta = samples[a + i * 4 + 3];
            if ta != samples[b + i * 4 + 3] {
                return 0;
            }
            if !varies && ta != first_alpha {
                varies = true;
            }
        }
    }
    if varies {
        0x08
    } else {
        0
    }
}

#[cfg(feature = "encoder")]
fn region_partial_mask(
    samples: &[u16],
    off: usize,
    src: usize,
    row_stride: usize,
    partial_kind: u8,
    alpha_mask: u32,
) -> u8 {
    if partial_kind == 1 {
        // RGB-only partial: verify RGB3 equality across the tile, then find
        // any alpha difference.
        for r in 0..REGION_TILE {
            let a = off + r * row_stride;
            let b = src + r * row_stride;
            for i in 0..REGION_TILE {
                let pa = a + i * 4;
                let pb = b + i * 4;
                if samples[pa] != samples[pb]
                    || samples[pa + 1] != samples[pb + 1]
                    || samples[pa + 2] != samples[pb + 2]
                {
                    return 0;
                }
            }
        }
        for r in 0..REGION_TILE {
            let a = off + r * row_stride;
            let b = src + r * row_stride;
            for i in 0..REGION_TILE {
                if samples[a + i * 4 + 3] != samples[b + i * 4 + 3] {
                    return 0x07;
                }
            }
        }
        return 0;
    }
    if partial_kind == 2 {
        // Determine RGB3 equality first.
        let mut rgb_eq = true;
        'rgb: for r in 0..REGION_TILE {
            let a = off + r * row_stride;
            let b = src + r * row_stride;
            for i in 0..REGION_TILE {
                let pa = a + i * 4;
                let pb = b + i * 4;
                if samples[pa] != samples[pb]
                    || samples[pa + 1] != samples[pb + 1]
                    || samples[pa + 2] != samples[pb + 2]
                {
                    rgb_eq = false;
                    break 'rgb;
                }
            }
        }
        if rgb_eq {
            for r in 0..REGION_TILE {
                let a = off + r * row_stride;
                let b = src + r * row_stride;
                for i in 0..REGION_TILE {
                    if samples[a + i * 4 + 3] != samples[b + i * 4 + 3] {
                        return 0x07;
                    }
                }
            }
            return 0;
        }
        if alpha_mask != 0x1e {
            return 0;
        }
        // RGB differs: alpha-only copy requires exact alpha equality and a
        // non-constant alpha tile.
        return unsafe { region_alpha_only_mask(samples, off, src, row_stride) };
    }
    // General submode considers exact channel masks: all RGB subsets, plus
    // the alpha lane for route-carrying RGBA streams.
    let include_alpha = alpha_mask == 0x1e;
    let mut eq = if include_alpha { 0x0fu8 } else { 0x07u8 };
    for r in 0..REGION_TILE {
        let a = off + r * row_stride;
        let b = src + r * row_stride;
        for i in 0..REGION_TILE {
            let pa = a + i * 4;
            let pb = b + i * 4;
            if eq & 1 != 0 && samples[pa] != samples[pb] {
                eq &= !1;
                if eq == 0 {
                    return 0;
                }
            }
            if eq & 2 != 0 && samples[pa + 1] != samples[pb + 1] {
                eq &= !2;
                if eq == 0 {
                    return 0;
                }
            }
            if eq & 4 != 0 && samples[pa + 2] != samples[pb + 2] {
                eq &= !4;
                if eq == 0 {
                    return 0;
                }
            }
            if include_alpha {
                if eq & 8 != 0 && samples[pa + 3] != samples[pb + 3] {
                    eq &= !8;
                    if eq == 0 {
                        return 0;
                    }
                }
                if eq == 0x08 {
                    return unsafe {
                        region_alpha_only_mask(samples, off, src, row_stride)
                    };
                }
            }
        }
    }
    if partial_kind == 4 {
        // Previous suffix-only mask policy, retained as a conservative
        // candidate alongside the extended even-mask policy.
        if eq == 0x07 {
            return 0x07;
        }
        if !include_alpha {
            let mut safe = 0u8;
            if eq & 4 != 0 {
                safe = 4;
                if eq & 2 != 0 {
                    safe |= 2;
                }
            }
            return safe;
        }
        let mut safe = 0u8;
        if eq & 8 != 0 {
            safe = 8;
            if eq & 4 != 0 {
                safe |= 4;
                if eq & 2 != 0 {
                    safe |= 2;
                }
            }
        }
        if safe == 0x08 {
            return unsafe { region_alpha_only_mask(samples, off, src, row_stride) };
        }
        return safe;
    }
    // Keep the legacy RGB-copy/alpha-coded mask 0x07. All even channel masks
    // keep channel 0 in the normal coded prefix; skipped middle RGB channels
    // use the partial-RGB model path, and alpha-only copies keep the tile
    // variation filter. Odd masks (channel 0 copied) remain restricted.
    if eq == 0x07 {
        return 0x07;
    }
    if !include_alpha {
        let mut safe = 0u8;
        if eq & 4 != 0 {
            safe = 4;
            if eq & 2 != 0 {
                safe |= 2;
            }
        }
        return safe;
    }
    if eq & 1 != 0 {
        eq &= !1;
        if eq == 0 {
            return 0;
        }
    }
    if eq == 0x08 {
        return unsafe { region_alpha_only_mask(samples, off, src, row_stride) };
    }
    // Without the alpha lane, only the established blue/green+blue suffix
    // masks (and mask 0x07 above) are adopted; other non-alpha subsets can
    // disrupt the remaining channel coding more than they save.
    if eq & 8 == 0 {
        return 0;
    }
    eq
}

#[cfg(feature = "encoder")]
fn build_region_copy_map_full(img: &ImageData, ox: usize, oy: usize) -> Vec<u8> {
    let w = img.width as usize;
    let h = img.height as usize;
    let (cols, rows) = region_dims(w, h, ox, oy);
    let mut modes = vec![0u8; cols * rows];
    let samples = &img.samples;
    let ch = img.channels as usize;
    let tw = REGION_TILE * ch;
    let row_stride = w * ch;
    for ty in 0..rows {
        let y0 = oy + ty * REGION_TILE;
        for tx in 0..cols {
            let x0 = ox + tx * REGION_TILE;
            let off = (y0 * w + x0) * ch;
            let mut mode = 0u8;
            if ty > 0 {
                let up = off - REGION_TILE * row_stride;
                let mut eq = true;
                for r in 0..REGION_TILE {
                    let a = off + r * row_stride;
                    let b = up + r * row_stride;
                    if samples[a..a + tw] != samples[b..b + tw] {
                        eq = false;
                        break;
                    }
                }
                if eq {
                    mode = 1;
                }
            }
            if mode == 0 && tx > 0 {
                let mut eq = true;
                for r in 0..REGION_TILE {
                    let a = off + r * row_stride;
                    let b = a - tw;
                    if samples[a..a + tw] != samples[b..b + tw] {
                        eq = false;
                        break;
                    }
                }
                if eq {
                    mode = 2;
                }
            }
            modes[ty * cols + tx] = mode;
        }
    }
    modes
}

#[cfg(feature = "encoder")]
fn build_region_copy_map(
    img: &ImageData,
    ox: usize,
    oy: usize,
    alpha_mask: u32,
    partial_kind: u8,
    base: Option<&[u8]>,
) -> Vec<u8> {
    let w = img.width as usize;
    let h = img.height as usize;
    let (cols, rows) = region_dims(w, h, ox, oy);
    let mut modes = match base {
        Some(base) => base.to_vec(),
        None => build_region_copy_map_full(img, ox, oy),
    };
    if partial_kind == 0 {
        return modes;
    }
    let samples = &img.samples;
    let ch = img.channels as usize;
    let row_stride = w * ch;
    for ty in 0..rows {
        let y0 = oy + ty * REGION_TILE;
        for tx in 0..cols {
            let idx = ty * cols + tx;
            if modes[idx] != 0 {
                continue;
            }
            let x0 = ox + tx * REGION_TILE;
            let off = (y0 * w + x0) * ch;
            let mask_up = if ty > 0 {
                region_partial_mask(
                    samples,
                    off,
                    off - REGION_TILE * row_stride,
                    row_stride,
                    partial_kind,
                    alpha_mask,
                )
            } else {
                0
            };
            let mask_left = if tx > 0 && mask_up != 0x07 {
                region_partial_mask(
                    samples,
                    off,
                    off - REGION_TILE * ch,
                    row_stride,
                    partial_kind,
                    alpha_mask,
                )
            } else {
                0
            };
            let chosen = match (mask_up != 0, mask_left != 0) {
                (true, true) => {
                    let up_mode = region_partial_mode(mask_up, 0);
                    let left_mode = region_partial_mode(mask_left, 1);
                    if region_tile_guaranteed_units(left_mode, 4, alpha_mask)
                        > region_tile_guaranteed_units(up_mode, 4, alpha_mask)
                    {
                        Some((mask_left, 1u8))
                    } else {
                        Some((mask_up, 0u8))
                    }
                }
                (true, false) => Some((mask_up, 0u8)),
                (false, true) => Some((mask_left, 1u8)),
                (false, false) => None,
            };
            if let Some((mask, dir)) = chosen {
                if mask != 0x0f {
                    let allowed = match partial_kind {
                        1 => mask == 0x07,
                        2 => mask == 0x07 || mask == 0x08,
                        _ => true,
                    };
                    if allowed {
                        let cand = region_partial_mode(mask, dir);
                        if region_tile_guaranteed_units(cand, 4, alpha_mask) != 0 {
                            modes[idx] = cand;
                        }
                    }
                }
            }
        }
    }
    modes
}

#[cfg(all(feature = "encoder", target_arch = "aarch64"))]
const EQ_TBL_IDX0: [u8; 16] = [
    0, 3, 6, 9, 12, 15, 18, 21, 24, 27, 30, 33, 36, 39, 42, 45,
];
#[cfg(all(feature = "encoder", target_arch = "aarch64"))]
const EQ_TBL_IDX1: [u8; 16] = [
    1, 4, 7, 10, 13, 16, 19, 22, 25, 28, 31, 34, 37, 40, 43, 46,
];
#[cfg(all(feature = "encoder", target_arch = "aarch64"))]
const EQ_TBL_IDX2: [u8; 16] = [
    2, 5, 8, 11, 14, 17, 20, 23, 26, 29, 32, 35, 38, 41, 44, 47,
];
#[cfg(all(feature = "encoder", target_arch = "aarch64"))]
const EQ_BIT_WEIGHTS: [u8; 8] = [1, 2, 4, 8, 16, 32, 64, 128];

/// Fill the row bitset with 16-pixel equality flags for `n` RGB pixels
/// comparing `a` and `b`, starting at `start_block * 16` bits. Returns the
/// OR of all produced 16-bit masks. Only valid for 8-bit images, whose u16
/// samples have a zero high byte.
#[cfg(all(feature = "encoder", target_arch = "aarch64"))]
const EQ_TBL4_IDX0: [u8; 16] = [
    0, 4, 8, 12, 16, 20, 24, 28, 32, 36, 40, 44, 48, 52, 56, 60,
];
#[cfg(all(feature = "encoder", target_arch = "aarch64"))]
const EQ_TBL4_IDX1: [u8; 16] = [
    1, 5, 9, 13, 17, 21, 25, 29, 33, 37, 41, 45, 49, 53, 57, 61,
];
#[cfg(all(feature = "encoder", target_arch = "aarch64"))]
const EQ_TBL4_IDX2: [u8; 16] = [
    2, 6, 10, 14, 18, 22, 26, 30, 34, 38, 42, 46, 50, 54, 58, 62,
];
#[cfg(all(feature = "encoder", target_arch = "aarch64"))]
const EQ_TBL4_IDX3: [u8; 16] = [
    3, 7, 11, 15, 19, 23, 27, 31, 35, 39, 43, 47, 51, 55, 59, 63,
];

#[cfg(all(feature = "encoder", target_arch = "aarch64"))]
#[inline]
unsafe fn eq_row_masks3(
    a: *const u16,
    b: *const u16,
    n: usize,
    out: &mut [u64],
    start_block: usize,
) -> u16 {
    use std::arch::aarch64::*;
    let full = n / 16;
    let tail = n & 15;
    let words = out.len();
    let idx0 = vld1q_u8(EQ_TBL_IDX0.as_ptr());
    let idx1 = vld1q_u8(EQ_TBL_IDX1.as_ptr());
    let idx2 = vld1q_u8(EQ_TBL_IDX2.as_ptr());
    let weights = vld1_u8(EQ_BIT_WEIGHTS.as_ptr());
    let mut pa = a as *const u8;
    let mut pb = b as *const u8;
    let mut any = 0u16;
    macro_rules! next_mask {
        () => {{
            let av0 = vld2q_u8(pa).0;
            pa = pa.add(32);
            let av1 = vld2q_u8(pa).0;
            pa = pa.add(32);
            let av2 = vld2q_u8(pa).0;
            pa = pa.add(32);
            let bv0 = vld2q_u8(pb).0;
            pb = pb.add(32);
            let bv1 = vld2q_u8(pb).0;
            pb = pb.add(32);
            let bv2 = vld2q_u8(pb).0;
            pb = pb.add(32);
            let e0 = vceqq_u8(av0, bv0);
            let e1 = vceqq_u8(av1, bv1);
            let e2 = vceqq_u8(av2, bv2);
            let tbl = uint8x16x3_t(e0, e1, e2);
            let p0 = vqtbl3q_u8(tbl, idx0);
            let p1 = vqtbl3q_u8(tbl, idx1);
            let p2 = vqtbl3q_u8(tbl, idx2);
            let p = vandq_u8(vandq_u8(p0, p1), p2);
            let lo = vand_u8(vget_low_u8(p), weights);
            let hi = vand_u8(vget_high_u8(p), weights);
            let m = vaddv_u8(lo) as u16 | ((vaddv_u8(hi) as u16) << 8);
            any |= m;
            m
        }};
    }
    let mut word_idx = start_block >> 2;
    let mut shift = (start_block & 3) * 16;
    let mut acc = 0u64;
    let mut done = 0usize;
    let lead = if shift == 0 { 0 } else { 4 - (start_block & 3) };
    for _ in 0..lead.min(full) {
        let m = next_mask!();
        acc |= (m as u64) << shift;
        shift += 16;
        if shift == 64 {
            *out.get_unchecked_mut(word_idx) = acc;
            word_idx += 1;
            acc = 0;
            shift = 0;
        }
        done += 1;
    }
    let groups = (full - done) / 4;
    for _ in 0..groups {
        let m0 = next_mask!() as u64;
        let m1 = next_mask!() as u64;
        let m2 = next_mask!() as u64;
        let m3 = next_mask!() as u64;
        *out.get_unchecked_mut(word_idx) = m0 | (m1 << 16) | (m2 << 32) | (m3 << 48);
        word_idx += 1;
        done += 4;
    }
    while done < full {
        let m = next_mask!();
        acc |= (m as u64) << shift;
        shift += 16;
        if shift == 64 {
            *out.get_unchecked_mut(word_idx) = acc;
            word_idx += 1;
            acc = 0;
            shift = 0;
        }
        done += 1;
    }
    if tail != 0 {
        let base = full * 16;
        let mut m = 0u16;
        for j in 0..tail {
            let off = (base + j) * 3;
            let eq = *a.add(off) == *b.add(off)
                && *a.add(off + 1) == *b.add(off + 1)
                && *a.add(off + 2) == *b.add(off + 2);
            m |= (eq as u16) << j;
        }
        any |= m;
        acc |= (m as u64) << shift;
        shift += 16;
        if shift == 64 {
            *out.get_unchecked_mut(word_idx) = acc;
            word_idx += 1;
            acc = 0;
        }
    }
    while word_idx < words {
        *out.get_unchecked_mut(word_idx) = acc;
        word_idx += 1;
        acc = 0;
    }
    any
}

#[cfg(all(feature = "encoder", target_arch = "aarch64"))]
#[inline]
unsafe fn eq_row_masks4(
    a: *const u16,
    b: *const u16,
    n: usize,
    out: &mut [u64],
    start_block: usize,
) -> u16 {
    use std::arch::aarch64::*;
    let full = n / 16;
    let tail = n & 15;
    let words = out.len();
    let idx0 = vld1q_u8(EQ_TBL4_IDX0.as_ptr());
    let idx1 = vld1q_u8(EQ_TBL4_IDX1.as_ptr());
    let idx2 = vld1q_u8(EQ_TBL4_IDX2.as_ptr());
    let idx3 = vld1q_u8(EQ_TBL4_IDX3.as_ptr());
    let weights = vld1_u8(EQ_BIT_WEIGHTS.as_ptr());
    let mut pa = a as *const u8;
    let mut pb = b as *const u8;
    let mut any = 0u16;
    macro_rules! next_mask {
        () => {{
            let av0 = vld2q_u8(pa).0;
            pa = pa.add(32);
            let av1 = vld2q_u8(pa).0;
            pa = pa.add(32);
            let av2 = vld2q_u8(pa).0;
            pa = pa.add(32);
            let av3 = vld2q_u8(pa).0;
            pa = pa.add(32);
            let bv0 = vld2q_u8(pb).0;
            pb = pb.add(32);
            let bv1 = vld2q_u8(pb).0;
            pb = pb.add(32);
            let bv2 = vld2q_u8(pb).0;
            pb = pb.add(32);
            let bv3 = vld2q_u8(pb).0;
            pb = pb.add(32);
            let e0 = vceqq_u8(av0, bv0);
            let e1 = vceqq_u8(av1, bv1);
            let e2 = vceqq_u8(av2, bv2);
            let e3 = vceqq_u8(av3, bv3);
            let tbl = uint8x16x4_t(e0, e1, e2, e3);
            let p0 = vqtbl4q_u8(tbl, idx0);
            let p1 = vqtbl4q_u8(tbl, idx1);
            let p2 = vqtbl4q_u8(tbl, idx2);
            let p3 = vqtbl4q_u8(tbl, idx3);
            let p = vandq_u8(vandq_u8(p0, p1), vandq_u8(p2, p3));
            let lo = vand_u8(vget_low_u8(p), weights);
            let hi = vand_u8(vget_high_u8(p), weights);
            let m = vaddv_u8(lo) as u16 | ((vaddv_u8(hi) as u16) << 8);
            any |= m;
            m
        }};
    }
    let mut word_idx = start_block >> 2;
    let mut shift = (start_block & 3) * 16;
    let mut acc = 0u64;
    let mut done = 0usize;
    let lead = if shift == 0 { 0 } else { 4 - (start_block & 3) };
    for _ in 0..lead.min(full) {
        let m = next_mask!();
        acc |= (m as u64) << shift;
        shift += 16;
        if shift == 64 {
            *out.get_unchecked_mut(word_idx) = acc;
            word_idx += 1;
            acc = 0;
            shift = 0;
        }
        done += 1;
    }
    let groups = (full - done) / 4;
    for _ in 0..groups {
        let m0 = next_mask!() as u64;
        let m1 = next_mask!() as u64;
        let m2 = next_mask!() as u64;
        let m3 = next_mask!() as u64;
        *out.get_unchecked_mut(word_idx) = m0 | (m1 << 16) | (m2 << 32) | (m3 << 48);
        word_idx += 1;
        done += 4;
    }
    while done < full {
        let m = next_mask!();
        acc |= (m as u64) << shift;
        shift += 16;
        if shift == 64 {
            *out.get_unchecked_mut(word_idx) = acc;
            word_idx += 1;
            acc = 0;
            shift = 0;
        }
        done += 1;
    }
    if tail != 0 {
        let base = full * 16;
        let mut m = 0u16;
        for j in 0..tail {
            let off = (base + j) * 4;
            let eq = *a.add(off) == *b.add(off)
                && *a.add(off + 1) == *b.add(off + 1)
                && *a.add(off + 2) == *b.add(off + 2)
                && *a.add(off + 3) == *b.add(off + 3);
            m |= (eq as u16) << j;
        }
        any |= m;
        acc |= (m as u64) << shift;
        shift += 16;
        if shift == 64 {
            *out.get_unchecked_mut(word_idx) = acc;
            word_idx += 1;
            acc = 0;
        }
    }
    while word_idx < words {
        *out.get_unchecked_mut(word_idx) = acc;
        word_idx += 1;
        acc = 0;
    }
    any
}

#[cfg(all(feature = "encoder", not(target_arch = "aarch64")))]
#[inline]
unsafe fn eq_row_masks_for_scalar<const CH: usize>(
    a: *const u16,
    b: *const u16,
    n: usize,
    out: &mut [u64],
    start_block: usize,
) -> u16 {
    let full = n / 16;
    let tail = n & 15;
    let words = out.len();
    let mut word_idx = start_block >> 2;
    let mut shift = (start_block & 3) * 16;
    let mut acc = 0u64;
    let mut any = 0u16;
    for chunk in 0..full {
        let mut m = 0u16;
        for j in 0..16 {
            let off = (chunk * 16 + j) * CH;
            let mut eq = true;
            for c in 0..CH {
                if *a.add(off + c) != *b.add(off + c) {
                    eq = false;
                    break;
                }
            }
            m |= (eq as u16) << j;
        }
        any |= m;
        acc |= (m as u64) << shift;
        shift += 16;
        if shift == 64 {
            *out.get_unchecked_mut(word_idx) = acc;
            word_idx += 1;
            acc = 0;
            shift = 0;
        }
    }
    if tail != 0 {
        let base = full * 16;
        let mut m = 0u16;
        for j in 0..tail {
            let off = (base + j) * CH;
            let mut eq = true;
            for c in 0..CH {
                if *a.add(off + c) != *b.add(off + c) {
                    eq = false;
                    break;
                }
            }
            m |= (eq as u16) << j;
        }
        any |= m;
        acc |= (m as u64) << shift;
        shift += 16;
        if shift == 64 {
            *out.get_unchecked_mut(word_idx) = acc;
            word_idx += 1;
            acc = 0;
        }
    }
    while word_idx < words {
        *out.get_unchecked_mut(word_idx) = acc;
        word_idx += 1;
        acc = 0;
    }
    any
}

#[cfg(all(feature = "encoder", target_arch = "x86_64"))]
#[inline]
unsafe fn eq_row_masks_for<const CH: usize>(
    a: *const u16,
    b: *const u16,
    n: usize,
    out: &mut [u64],
    start_block: usize,
) -> u16 {
    if crate::x86simd::has_avx2() {
        crate::x86simd::region_eq_row_masks::<CH>(
            a,
            b,
            n,
            out.as_mut_ptr(),
            out.len(),
            start_block,
        )
    } else {
        eq_row_masks_for_scalar::<CH>(a, b, n, out, start_block)
    }
}

#[cfg(all(
    feature = "encoder",
    not(target_arch = "aarch64"),
    not(target_arch = "x86_64")
))]
#[inline]
unsafe fn eq_row_masks_for<const CH: usize>(
    a: *const u16,
    b: *const u16,
    n: usize,
    out: &mut [u64],
    start_block: usize,
) -> u16 {
    eq_row_masks_for_scalar::<CH>(a, b, n, out, start_block)
}

#[cfg(all(feature = "encoder", target_arch = "aarch64"))]
#[inline]
unsafe fn eq_row_masks_for<const CH: usize>(
    a: *const u16,
    b: *const u16,
    n: usize,
    out: &mut [u64],
    start_block: usize,
) -> u16 {
    if CH == 3 {
        eq_row_masks3(a, b, n, out, start_block)
    } else {
        eq_row_masks4(a, b, n, out, start_block)
    }
}

#[cfg(all(feature = "encoder", target_arch = "aarch64"))]
#[inline]
unsafe fn eq_row_masks4_split<const ALPHA: bool>(
    a: *const u16,
    b: *const u16,
    n: usize,
    out_rgb: &mut [u64],
    out_alpha: &mut [u64],
    start_block: usize,
) -> (u16, u16) {
    use std::arch::aarch64::*;
    let full = n / 16;
    let tail = n & 15;
    let words = out_rgb.len();
    let idx0 = vld1q_u8(EQ_TBL4_IDX0.as_ptr());
    let idx1 = vld1q_u8(EQ_TBL4_IDX1.as_ptr());
    let idx2 = vld1q_u8(EQ_TBL4_IDX2.as_ptr());
    let idx3 = vld1q_u8(EQ_TBL4_IDX3.as_ptr());
    let weights = vld1_u8(EQ_BIT_WEIGHTS.as_ptr());
    let mut pa = a as *const u8;
    let mut pb = b as *const u8;
    let mut any_rgb = 0u16;
    let mut any_alpha = 0u16;
    macro_rules! next_masks {
        () => {{
            let av0 = vld2q_u8(pa).0;
            pa = pa.add(32);
            let av1 = vld2q_u8(pa).0;
            pa = pa.add(32);
            let av2 = vld2q_u8(pa).0;
            pa = pa.add(32);
            let av3 = vld2q_u8(pa).0;
            pa = pa.add(32);
            let bv0 = vld2q_u8(pb).0;
            pb = pb.add(32);
            let bv1 = vld2q_u8(pb).0;
            pb = pb.add(32);
            let bv2 = vld2q_u8(pb).0;
            pb = pb.add(32);
            let bv3 = vld2q_u8(pb).0;
            pb = pb.add(32);
            let e0 = vceqq_u8(av0, bv0);
            let e1 = vceqq_u8(av1, bv1);
            let e2 = vceqq_u8(av2, bv2);
            let e3 = vceqq_u8(av3, bv3);
            let tbl = uint8x16x4_t(e0, e1, e2, e3);
            let p0 = vqtbl4q_u8(tbl, idx0);
            let p1 = vqtbl4q_u8(tbl, idx1);
            let p2 = vqtbl4q_u8(tbl, idx2);
            let p3 = vqtbl4q_u8(tbl, idx3);
            let prgb = vandq_u8(vandq_u8(p0, p1), p2);
            let rgb_lo = vand_u8(vget_low_u8(prgb), weights);
            let rgb_hi = vand_u8(vget_high_u8(prgb), weights);
            let m_rgb = vaddv_u8(rgb_lo) as u16 | ((vaddv_u8(rgb_hi) as u16) << 8);
            let m_alpha = if ALPHA {
                let a_lo = vand_u8(vget_low_u8(p3), weights);
                let a_hi = vand_u8(vget_high_u8(p3), weights);
                vaddv_u8(a_lo) as u16 | ((vaddv_u8(a_hi) as u16) << 8)
            } else {
                let _ = p3;
                0
            };
            any_rgb |= m_rgb;
            any_alpha |= m_alpha;
            (m_rgb, m_alpha)
        }};
    }
    let mut word_idx = start_block >> 2;
    let mut shift = (start_block & 3) * 16;
    let mut acc_rgb = 0u64;
    let mut acc_alpha = 0u64;
    let mut done = 0usize;
    let lead = if shift == 0 { 0 } else { 4 - (start_block & 3) };
    for _ in 0..lead.min(full) {
        let (mr, ma) = next_masks!();
        acc_rgb |= (mr as u64) << shift;
        if ALPHA {
            acc_alpha |= (ma as u64) << shift;
        }
        shift += 16;
        if shift == 64 {
            *out_rgb.get_unchecked_mut(word_idx) = acc_rgb;
            if ALPHA {
                *out_alpha.get_unchecked_mut(word_idx) = acc_alpha;
            }
            word_idx += 1;
            acc_rgb = 0;
            acc_alpha = 0;
            shift = 0;
        }
        done += 1;
    }
    let groups = (full - done) / 4;
    for _ in 0..groups {
        let (r0, a0) = next_masks!();
        let (r1, a1) = next_masks!();
        let (r2, a2) = next_masks!();
        let (r3, a3) = next_masks!();
        *out_rgb.get_unchecked_mut(word_idx) = r0 as u64
            | ((r1 as u64) << 16)
            | ((r2 as u64) << 32)
            | ((r3 as u64) << 48);
        if ALPHA {
            *out_alpha.get_unchecked_mut(word_idx) = a0 as u64
                | ((a1 as u64) << 16)
                | ((a2 as u64) << 32)
                | ((a3 as u64) << 48);
        }
        word_idx += 1;
        done += 4;
    }
    while done < full {
        let (mr, ma) = next_masks!();
        acc_rgb |= (mr as u64) << shift;
        if ALPHA {
            acc_alpha |= (ma as u64) << shift;
        }
        shift += 16;
        if shift == 64 {
            *out_rgb.get_unchecked_mut(word_idx) = acc_rgb;
            if ALPHA {
                *out_alpha.get_unchecked_mut(word_idx) = acc_alpha;
            }
            word_idx += 1;
            acc_rgb = 0;
            acc_alpha = 0;
            shift = 0;
        }
        done += 1;
    }
    if tail != 0 {
        let base = full * 16;
        let mut mr = 0u16;
        let mut ma = 0u16;
        for j in 0..tail {
            let off = (base + j) * 4;
            let rgb = *a.add(off) == *b.add(off)
                && *a.add(off + 1) == *b.add(off + 1)
                && *a.add(off + 2) == *b.add(off + 2);
            mr |= (rgb as u16) << j;
            if ALPHA {
                let alpha = *a.add(off + 3) == *b.add(off + 3);
                ma |= (alpha as u16) << j;
            }
        }
        any_rgb |= mr;
        any_alpha |= ma;
        acc_rgb |= (mr as u64) << shift;
        if ALPHA {
            acc_alpha |= (ma as u64) << shift;
        }
        shift += 16;
        if shift == 64 {
            *out_rgb.get_unchecked_mut(word_idx) = acc_rgb;
            if ALPHA {
                *out_alpha.get_unchecked_mut(word_idx) = acc_alpha;
            }
            word_idx += 1;
            acc_rgb = 0;
            acc_alpha = 0;
        }
    }
    while word_idx < words {
        *out_rgb.get_unchecked_mut(word_idx) = acc_rgb;
        if ALPHA {
            *out_alpha.get_unchecked_mut(word_idx) = acc_alpha;
        }
        word_idx += 1;
        acc_rgb = 0;
        acc_alpha = 0;
    }
    (any_rgb, any_alpha)
}

#[cfg(all(feature = "encoder", not(target_arch = "aarch64")))]
#[inline]
unsafe fn eq_row_masks4_split_scalar<const ALPHA: bool>(
    a: *const u16,
    b: *const u16,
    n: usize,
    out_rgb: &mut [u64],
    out_alpha: &mut [u64],
    start_block: usize,
) -> (u16, u16) {
    let full = n / 16;
    let tail = n & 15;
    let words = out_rgb.len();
    let mut word_idx = start_block >> 2;
    let mut shift = (start_block & 3) * 16;
    let mut acc_rgb = 0u64;
    let mut acc_alpha = 0u64;
    let mut any_rgb = 0u16;
    let mut any_alpha = 0u16;
    for chunk in 0..full {
        let mut mr = 0u16;
        let mut ma = 0u16;
        for j in 0..16 {
            let off = (chunk * 16 + j) * 4;
            let rgb = *a.add(off) == *b.add(off)
                && *a.add(off + 1) == *b.add(off + 1)
                && *a.add(off + 2) == *b.add(off + 2);
            mr |= (rgb as u16) << j;
            if ALPHA {
                let alpha = *a.add(off + 3) == *b.add(off + 3);
                ma |= (alpha as u16) << j;
            }
        }
        any_rgb |= mr;
        any_alpha |= ma;
        acc_rgb |= (mr as u64) << shift;
        if ALPHA {
            acc_alpha |= (ma as u64) << shift;
        }
        shift += 16;
        if shift == 64 {
            *out_rgb.get_unchecked_mut(word_idx) = acc_rgb;
            if ALPHA {
                *out_alpha.get_unchecked_mut(word_idx) = acc_alpha;
            }
            word_idx += 1;
            acc_rgb = 0;
            acc_alpha = 0;
            shift = 0;
        }
    }
    if tail != 0 {
        let base = full * 16;
        let mut mr = 0u16;
        let mut ma = 0u16;
        for j in 0..tail {
            let off = (base + j) * 4;
            let rgb = *a.add(off) == *b.add(off)
                && *a.add(off + 1) == *b.add(off + 1)
                && *a.add(off + 2) == *b.add(off + 2);
            mr |= (rgb as u16) << j;
            if ALPHA {
                let alpha = *a.add(off + 3) == *b.add(off + 3);
                ma |= (alpha as u16) << j;
            }
        }
        any_rgb |= mr;
        any_alpha |= ma;
        acc_rgb |= (mr as u64) << shift;
        if ALPHA {
            acc_alpha |= (ma as u64) << shift;
        }
        shift += 16;
        if shift == 64 {
            *out_rgb.get_unchecked_mut(word_idx) = acc_rgb;
            if ALPHA {
                *out_alpha.get_unchecked_mut(word_idx) = acc_alpha;
            }
            word_idx += 1;
            acc_rgb = 0;
            acc_alpha = 0;
        }
    }
    while word_idx < words {
        *out_rgb.get_unchecked_mut(word_idx) = acc_rgb;
        if ALPHA {
            *out_alpha.get_unchecked_mut(word_idx) = acc_alpha;
        }
        word_idx += 1;
        acc_rgb = 0;
        acc_alpha = 0;
    }
    (any_rgb, any_alpha)
}

#[cfg(all(feature = "encoder", target_arch = "x86_64"))]
#[inline]
unsafe fn eq_row_masks4_split<const ALPHA: bool>(
    a: *const u16,
    b: *const u16,
    n: usize,
    out_rgb: &mut [u64],
    out_alpha: &mut [u64],
    start_block: usize,
) -> (u16, u16) {
    if crate::x86simd::has_avx2() {
        crate::x86simd::region_eq_row_masks4_split::<ALPHA>(
            a,
            b,
            n,
            out_rgb.as_mut_ptr(),
            out_alpha.as_mut_ptr(),
            out_rgb.len(),
            start_block,
        )
    } else {
        eq_row_masks4_split_scalar::<ALPHA>(a, b, n, out_rgb, out_alpha, start_block)
    }
}

#[cfg(all(
    feature = "encoder",
    not(target_arch = "aarch64"),
    not(target_arch = "x86_64")
))]
#[inline]
unsafe fn eq_row_masks4_split<const ALPHA: bool>(
    a: *const u16,
    b: *const u16,
    n: usize,
    out_rgb: &mut [u64],
    out_alpha: &mut [u64],
    start_block: usize,
) -> (u16, u16) {
    eq_row_masks4_split_scalar::<ALPHA>(a, b, n, out_rgb, out_alpha, start_block)
}

/// Fill four per-channel row bitsets with 16-pixel equality flags.
#[cfg(all(feature = "encoder", target_arch = "aarch64"))]
#[inline]
unsafe fn eq_row_masks4_channels(
    a: *const u16,
    b: *const u16,
    n: usize,
    out0: &mut [u64],
    out1: &mut [u64],
    out2: &mut [u64],
    out3: &mut [u64],
    start_block: usize,
) -> [u16; 4] {
    use std::arch::aarch64::*;
    let full = n / 16;
    let tail = n & 15;
    let words = out0.len();
    let outs = [
        out0.as_mut_ptr(),
        out1.as_mut_ptr(),
        out2.as_mut_ptr(),
        out3.as_mut_ptr(),
    ];
    let idx0 = vld1q_u8(EQ_TBL4_IDX0.as_ptr());
    let idx1 = vld1q_u8(EQ_TBL4_IDX1.as_ptr());
    let idx2 = vld1q_u8(EQ_TBL4_IDX2.as_ptr());
    let idx3 = vld1q_u8(EQ_TBL4_IDX3.as_ptr());
    let weights = vld1_u8(EQ_BIT_WEIGHTS.as_ptr());
    let mut pa = a as *const u8;
    let mut pb = b as *const u8;
    let mut any = [0u16; 4];
    macro_rules! next_masks {
        () => {{
            let av0 = vld2q_u8(pa).0;
            pa = pa.add(32);
            let av1 = vld2q_u8(pa).0;
            pa = pa.add(32);
            let av2 = vld2q_u8(pa).0;
            pa = pa.add(32);
            let av3 = vld2q_u8(pa).0;
            pa = pa.add(32);
            let bv0 = vld2q_u8(pb).0;
            pb = pb.add(32);
            let bv1 = vld2q_u8(pb).0;
            pb = pb.add(32);
            let bv2 = vld2q_u8(pb).0;
            pb = pb.add(32);
            let bv3 = vld2q_u8(pb).0;
            pb = pb.add(32);
            let e0 = vceqq_u8(av0, bv0);
            let e1 = vceqq_u8(av1, bv1);
            let e2 = vceqq_u8(av2, bv2);
            let e3 = vceqq_u8(av3, bv3);
            let tbl = uint8x16x4_t(e0, e1, e2, e3);
            let p = [
                vqtbl4q_u8(tbl, idx0),
                vqtbl4q_u8(tbl, idx1),
                vqtbl4q_u8(tbl, idx2),
                vqtbl4q_u8(tbl, idx3),
            ];
            let mut ms = [0u16; 4];
            for c in 0..4 {
                let lo = vand_u8(vget_low_u8(p[c]), weights);
                let hi = vand_u8(vget_high_u8(p[c]), weights);
                let m = vaddv_u8(lo) as u16 | ((vaddv_u8(hi) as u16) << 8);
                ms[c] = m;
                any[c] |= m;
            }
            ms
        }};
    }
    let mut word_idx = start_block >> 2;
    let mut shift = (start_block & 3) * 16;
    let mut acc = [0u64; 4];
    let mut done = 0usize;
    let lead = if shift == 0 { 0 } else { 4 - (start_block & 3) };
    for _ in 0..lead.min(full) {
        let ms = next_masks!();
        for c in 0..4 {
            acc[c] |= (ms[c] as u64) << shift;
        }
        shift += 16;
        if shift == 64 {
            for c in 0..4 {
                *outs[c].add(word_idx) = acc[c];
                acc[c] = 0;
            }
            word_idx += 1;
            shift = 0;
        }
        done += 1;
    }
    let groups = (full - done) / 4;
    for _ in 0..groups {
        let m0 = next_masks!();
        let m1 = next_masks!();
        let m2 = next_masks!();
        let m3 = next_masks!();
        for c in 0..4 {
            *outs[c].add(word_idx) = m0[c] as u64
                | ((m1[c] as u64) << 16)
                | ((m2[c] as u64) << 32)
                | ((m3[c] as u64) << 48);
        }
        word_idx += 1;
        done += 4;
    }
    while done < full {
        let ms = next_masks!();
        for c in 0..4 {
            acc[c] |= (ms[c] as u64) << shift;
        }
        shift += 16;
        if shift == 64 {
            for c in 0..4 {
                *outs[c].add(word_idx) = acc[c];
                acc[c] = 0;
            }
            word_idx += 1;
            shift = 0;
        }
        done += 1;
    }
    if tail != 0 {
        let base = full * 16;
        let mut ms = [0u16; 4];
        for j in 0..tail {
            let off = (base + j) * 4;
            for c in 0..4 {
                if *a.add(off + c) == *b.add(off + c) {
                    ms[c] |= 1u16 << j;
                }
            }
        }
        for c in 0..4 {
            any[c] |= ms[c];
            acc[c] |= (ms[c] as u64) << shift;
        }
        shift += 16;
        if shift == 64 {
            for c in 0..4 {
                *outs[c].add(word_idx) = acc[c];
                acc[c] = 0;
            }
            word_idx += 1;
        }
    }
    while word_idx < words {
        for c in 0..4 {
            *outs[c].add(word_idx) = acc[c];
            acc[c] = 0;
        }
        word_idx += 1;
    }
    any
}

#[cfg(all(feature = "encoder", not(target_arch = "aarch64")))]
#[inline]
unsafe fn eq_row_masks4_channels_scalar(
    a: *const u16,
    b: *const u16,
    n: usize,
    out0: &mut [u64],
    out1: &mut [u64],
    out2: &mut [u64],
    out3: &mut [u64],
    start_block: usize,
) -> [u16; 4] {
    let full = n / 16;
    let tail = n & 15;
    let words = out0.len();
    let outs = [
        out0.as_mut_ptr(),
        out1.as_mut_ptr(),
        out2.as_mut_ptr(),
        out3.as_mut_ptr(),
    ];
    let mut word_idx = start_block >> 2;
    let mut shift = (start_block & 3) * 16;
    let mut acc = [0u64; 4];
    let mut any = [0u16; 4];
    for chunk in 0..full {
        let mut ms = [0u16; 4];
        for j in 0..16 {
            let off = (chunk * 16 + j) * 4;
            for c in 0..4 {
                if *a.add(off + c) == *b.add(off + c) {
                    ms[c] |= 1u16 << j;
                }
            }
        }
        for c in 0..4 {
            any[c] |= ms[c];
            acc[c] |= (ms[c] as u64) << shift;
        }
        shift += 16;
        if shift == 64 {
            for c in 0..4 {
                *outs[c].add(word_idx) = acc[c];
                acc[c] = 0;
            }
            word_idx += 1;
            shift = 0;
        }
    }
    if tail != 0 {
        let base = full * 16;
        let mut ms = [0u16; 4];
        for j in 0..tail {
            let off = (base + j) * 4;
            for c in 0..4 {
                if *a.add(off + c) == *b.add(off + c) {
                    ms[c] |= 1u16 << j;
                }
            }
        }
        for c in 0..4 {
            any[c] |= ms[c];
            acc[c] |= (ms[c] as u64) << shift;
        }
        shift += 16;
        if shift == 64 {
            for c in 0..4 {
                *outs[c].add(word_idx) = acc[c];
                acc[c] = 0;
            }
            word_idx += 1;
        }
    }
    while word_idx < words {
        for c in 0..4 {
            *outs[c].add(word_idx) = acc[c];
            acc[c] = 0;
        }
        word_idx += 1;
    }
    any
}

#[cfg(all(feature = "encoder", target_arch = "x86_64"))]
#[inline]
unsafe fn eq_row_masks4_channels(
    a: *const u16,
    b: *const u16,
    n: usize,
    out0: &mut [u64],
    out1: &mut [u64],
    out2: &mut [u64],
    out3: &mut [u64],
    start_block: usize,
) -> [u16; 4] {
    if crate::x86simd::has_avx2() {
        crate::x86simd::region_eq_row_masks4_channels(
            a,
            b,
            n,
            out0.as_mut_ptr(),
            out1.as_mut_ptr(),
            out2.as_mut_ptr(),
            out3.as_mut_ptr(),
            out0.len(),
            start_block,
        )
    } else {
        eq_row_masks4_channels_scalar(a, b, n, out0, out1, out2, out3, start_block)
    }
}

#[cfg(all(
    feature = "encoder",
    not(target_arch = "aarch64"),
    not(target_arch = "x86_64")
))]
#[inline]
unsafe fn eq_row_masks4_channels(
    a: *const u16,
    b: *const u16,
    n: usize,
    out0: &mut [u64],
    out1: &mut [u64],
    out2: &mut [u64],
    out3: &mut [u64],
    start_block: usize,
) -> [u16; 4] {
    eq_row_masks4_channels_scalar(a, b, n, out0, out1, out2, out3, start_block)
}

/// Set bit x when `bits[x..x+16]` are all one. `bits` must have one extra
/// trailing zero word beyond the `n` words written.
#[cfg(feature = "encoder")]
#[inline]
fn run_mask16_into(bits: &[u64], n: usize, out: *mut u64, stride: usize) -> bool {
    let bp = bits.as_ptr();
    let mut any = 0u64;
    for i in 0..n {
        let (lo, hi) = unsafe { (*bp.add(i), *bp.add(i + 1)) };
        let cur = lo as u128 | ((hi as u128) << 64);
        let t = cur & (cur >> 1);
        let t = t & (t >> 2);
        let t = t & (t >> 4);
        let t = t & (t >> 8);
        let v = t as u64;
        unsafe {
            *out.add(i * stride) = v;
        }
        any |= v;
    }
    any != 0
}

#[cfg(feature = "encoder")]
const fn make_phase_byte_counts() -> [u64; 256] {
    let mut table = [0u64; 256];
    let mut b = 0usize;
    while b < 256 {
        let mut v = 0u64;
        let mut k = 0usize;
        while k < 8 {
            if (b >> k) & 1 != 0 {
                v |= 1u64 << (8 * k);
            }
            k += 1;
        }
        table[b] = v;
        b += 1;
    }
    table
}

#[cfg(feature = "encoder")]
static PHASE_BYTE_COUNTS: [u64; 256] = make_phase_byte_counts();

#[cfg(all(feature = "encoder", target_arch = "aarch64"))]
#[inline(always)]
unsafe fn and16_slots(ptr: *const u64) -> u64 {
    use std::arch::aarch64::*;
    let mut acc = vdupq_n_u64(!0u64);
    let mut p = ptr;
    for _ in 0..8 {
        acc = vandq_u64(acc, vld1q_u64(p));
        p = p.add(2);
    }
    vgetq_lane_u64::<0>(acc) & vgetq_lane_u64::<1>(acc)
}

#[cfg(all(feature = "encoder", not(target_arch = "aarch64")))]
#[inline(always)]
unsafe fn and16_slots(ptr: *const u64) -> u64 {
    let mut acc = !0u64;
    for i in 0..16 {
        acc &= *ptr.add(i);
    }
    acc
}

#[cfg(feature = "encoder")]
fn count_region_copy_phases(img: &ImageData) -> [u32; 256] {
    if img.bits != 8 {
        return [0u32; 256];
    }
    match img.channels {
        3 => count_region_copy_phases_ch::<3>(img),
        4 => count_region_copy_phases_rgba_union(img),
        _ => [0u32; 256],
    }
}

#[cfg(feature = "encoder")]
fn count_region_copy_phases_ch<const CH: usize>(img: &ImageData) -> [u32; 256] {
    let w = img.width as usize;
    let h = img.height as usize;
    let mut counts = [0u32; 256];
    if w < REGION_TILE || h < REGION_TILE {
        return counts;
    }
    let samples = img.samples.as_ptr();
    let words = (w + 63) / 64;
    let mut vbits = vec![0u64; words + 1];
    let mut hbits = vec![0u64; words + 1];
    let mut vring = vec![0u64; 16 * words];
    let mut hring = vec![0u64; 16 * words];
    let mut vnz = [false; 16];
    let mut hnz = [false; 16];
    let mut v_active = 0u32;
    let mut h_active = 0u32;
    for r in 0..h {
        let row = unsafe { samples.add(r * w * CH) };
        let h_any = if w > 16 {
            unsafe {
                eq_row_masks_for::<CH>(
                    row.add(REGION_TILE * CH),
                    row,
                    w - 16,
                    &mut hbits[..words],
                    1,
                )
            }
        } else {
            0
        };
        let v_any = if r >= 16 {
            unsafe {
                eq_row_masks_for::<CH>(
                    row,
                    samples.add((r - 16) * w * CH),
                    w,
                    &mut vbits[..words],
                    0,
                )
            }
        } else {
            0
        };
        let slot = r & 15;
        let vn = v_any != 0
            && run_mask16_into(
                &vbits,
                words,
                unsafe { vring.as_mut_ptr().add(slot) },
                16,
            );
        let hn = h_any != 0
            && run_mask16_into(
                &hbits,
                words,
                unsafe { hring.as_mut_ptr().add(slot) },
                16,
            );
        if vnz[slot] {
            v_active -= 1;
        }
        if vn {
            v_active += 1;
        }
        vnz[slot] = vn;
        if hnz[slot] {
            h_active -= 1;
        }
        if hn {
            h_active += 1;
        }
        hnz[slot] = hn;
        if r >= 15 {
            let ay = r - 15;
            let vy = ((ay & 15) << 4) as usize;
            let va = v_active == 16;
            let ha = h_active == 16;
            if va || ha {
                let vp = vring.as_ptr();
                let hp = hring.as_ptr();
                let mut row_low = 0u64;
                let mut row_high = 0u64;
                for wi in 0..words {
                    let off = wi * 16;
                    let m = match (va, ha) {
                        (true, true) => unsafe {
                            and16_slots(vp.add(off)) | and16_slots(hp.add(off))
                        },
                        (true, false) => unsafe { and16_slots(vp.add(off)) },
                        _ => unsafe { and16_slots(hp.add(off)) },
                    };
                    if m != 0 {
                        let x = m;
                        row_low += PHASE_BYTE_COUNTS[(x & 0xff) as usize]
                            + PHASE_BYTE_COUNTS[((x >> 16) & 0xff) as usize]
                            + PHASE_BYTE_COUNTS[((x >> 32) & 0xff) as usize]
                            + PHASE_BYTE_COUNTS[((x >> 48) & 0xff) as usize];
                        row_high += PHASE_BYTE_COUNTS[((x >> 8) & 0xff) as usize]
                            + PHASE_BYTE_COUNTS[((x >> 24) & 0xff) as usize]
                            + PHASE_BYTE_COUNTS[((x >> 40) & 0xff) as usize]
                            + PHASE_BYTE_COUNTS[((x >> 56) & 0xff) as usize];
                    }
                }
                if row_low != 0 || row_high != 0 {
                    let row_counts = &mut counts[vy..vy + 16];
                    let mut lo = row_low;
                    let mut hi = row_high;
                    for p in 0..8 {
                        row_counts[p] += (lo & 0xff) as u32;
                        lo >>= 8;
                    }
                    for p in 0..8 {
                        row_counts[8 + p] += (hi & 0xff) as u32;
                        hi >>= 8;
                    }
                }
            }
        }
    }
    counts
}

#[cfg(feature = "encoder")]
struct RegionPhaseCounts {
    rgb: [u32; 256],
    alpha: [u32; 256],
}

#[cfg(feature = "encoder")]
fn count_region_copy_phases_rgba(img: &ImageData) -> RegionPhaseCounts {
    count_region_copy_phases_rgba_impl::<true>(img)
}

#[cfg(feature = "encoder")]
fn count_region_copy_phases_rgba_rgb_only(img: &ImageData) -> RegionPhaseCounts {
    count_region_copy_phases_rgba_impl::<false>(img)
}

#[cfg(feature = "encoder")]
fn region_opaque_alpha_counts(w: usize, h: usize) -> [u32; 256] {
    let mut counts = [0u32; 256];
    if w < REGION_TILE || h < REGION_TILE {
        return counts;
    }
    let max_x = w - REGION_TILE;
    let max_y = h - REGION_TILE;
    for p in 0..256usize {
        let ox = p & 15;
        let oy = p >> 4;
        if ox > max_x || oy > max_y {
            continue;
        }
        let cx = (max_x - ox) / 16 + 1;
        let cy = (max_y - oy) / 16 + 1;
        counts[p] = (cx * cy - 1) as u32;
    }
    counts
}

#[cfg(feature = "encoder")]
fn count_region_copy_phases_rgba_impl<const ALPHA: bool>(
    img: &ImageData,
) -> RegionPhaseCounts {
    let w = img.width as usize;
    let h = img.height as usize;
    let mut counts = RegionPhaseCounts {
        rgb: [0u32; 256],
        alpha: [0u32; 256],
    };
    if w < REGION_TILE || h < REGION_TILE || img.channels != 4 || img.bits != 8 {
        return counts;
    }
    let samples = img.samples.as_ptr();
    let words = (w + 63) / 64;
    let mut vbits_rgb = vec![0u64; words + 1];
    let mut hbits_rgb = vec![0u64; words + 1];
    let mut vbits_a = vec![0u64; words + 1];
    let mut hbits_a = vec![0u64; words + 1];
    let mut vring_rgb = vec![0u64; 16 * words];
    let mut hring_rgb = vec![0u64; 16 * words];
    let mut vring_a = vec![0u64; 16 * words];
    let mut hring_a = vec![0u64; 16 * words];
    let mut nz = [[false; 16]; 4];
    let mut active = [0u32; 4];
    for r in 0..h {
        let row = unsafe { samples.add(r * w * 4) };
        let (h_rgb_any, h_a_any) = if w > 16 {
            unsafe {
                eq_row_masks4_split::<ALPHA>(
                    row.add(REGION_TILE * 4),
                    row,
                    w - 16,
                    &mut hbits_rgb[..words],
                    &mut hbits_a[..words],
                    1,
                )
            }
        } else {
            (0, 0)
        };
        let (v_rgb_any, v_a_any) = if r >= 16 {
            unsafe {
                eq_row_masks4_split::<ALPHA>(
                    row,
                    samples.add((r - 16) * w * 4),
                    w,
                    &mut vbits_rgb[..words],
                    &mut vbits_a[..words],
                    0,
                )
            }
        } else {
            (0, 0)
        };
        let slot = r & 15;
        let vrn = v_rgb_any != 0
            && run_mask16_into(
                &vbits_rgb,
                words,
                unsafe { vring_rgb.as_mut_ptr().add(slot) },
                16,
            );
        let van = ALPHA
            && v_a_any != 0
            && run_mask16_into(
                &vbits_a,
                words,
                unsafe { vring_a.as_mut_ptr().add(slot) },
                16,
            );
        let hrn = h_rgb_any != 0
            && run_mask16_into(
                &hbits_rgb,
                words,
                unsafe { hring_rgb.as_mut_ptr().add(slot) },
                16,
            );
        let han = ALPHA
            && h_a_any != 0
            && run_mask16_into(
                &hbits_a,
                words,
                unsafe { hring_a.as_mut_ptr().add(slot) },
                16,
            );
        let flags = [vrn, van, hrn, han];
        for k in 0..4 {
            if nz[k][slot] {
                active[k] -= 1;
            }
            if flags[k] {
                active[k] += 1;
            }
            nz[k][slot] = flags[k];
        }
        if r >= 15 {
            let ay = r - 15;
            let vy = ((ay & 15) << 4) as usize;
            let vr = active[0] == 16;
            let va = active[1] == 16;
            let hr = active[2] == 16;
            let ha = active[3] == 16;
            if vr || va || hr || ha {
                let vrp = vring_rgb.as_ptr();
                let vpa = vring_a.as_ptr();
                let hrp = hring_rgb.as_ptr();
                let hpa = hring_a.as_ptr();
                let mut rgb_low = 0u64;
                let mut rgb_high = 0u64;
                let mut a_low = 0u64;
                let mut a_high = 0u64;
                for wi in 0..words {
                    let off = wi * 16;
                    let mut mr = 0u64;
                    if vr {
                        mr |= unsafe { and16_slots(vrp.add(off)) };
                    }
                    if hr {
                        mr |= unsafe { and16_slots(hrp.add(off)) };
                    }
                    let mut ma = 0u64;
                    if ALPHA {
                        if va {
                            ma |= unsafe { and16_slots(vpa.add(off)) };
                        }
                        if ha {
                            ma |= unsafe { and16_slots(hpa.add(off)) };
                        }
                    }
                    if mr != 0 {
                        let x = mr;
                        rgb_low += PHASE_BYTE_COUNTS[(x & 0xff) as usize]
                            + PHASE_BYTE_COUNTS[((x >> 16) & 0xff) as usize]
                            + PHASE_BYTE_COUNTS[((x >> 32) & 0xff) as usize]
                            + PHASE_BYTE_COUNTS[((x >> 48) & 0xff) as usize];
                        rgb_high += PHASE_BYTE_COUNTS[((x >> 8) & 0xff) as usize]
                            + PHASE_BYTE_COUNTS[((x >> 24) & 0xff) as usize]
                            + PHASE_BYTE_COUNTS[((x >> 40) & 0xff) as usize]
                            + PHASE_BYTE_COUNTS[((x >> 56) & 0xff) as usize];
                    }
                    if ALPHA && ma != 0 {
                        let x = ma;
                        a_low += PHASE_BYTE_COUNTS[(x & 0xff) as usize]
                            + PHASE_BYTE_COUNTS[((x >> 16) & 0xff) as usize]
                            + PHASE_BYTE_COUNTS[((x >> 32) & 0xff) as usize]
                            + PHASE_BYTE_COUNTS[((x >> 48) & 0xff) as usize];
                        a_high += PHASE_BYTE_COUNTS[((x >> 8) & 0xff) as usize]
                            + PHASE_BYTE_COUNTS[((x >> 24) & 0xff) as usize]
                            + PHASE_BYTE_COUNTS[((x >> 40) & 0xff) as usize]
                            + PHASE_BYTE_COUNTS[((x >> 56) & 0xff) as usize];
                    }
                }
                let add_row = |counts: &mut [u32; 256], low: u64, high: u64| {
                    if low == 0 && high == 0 {
                        return;
                    }
                    let row_counts = &mut counts[vy..vy + 16];
                    let mut lo = low;
                    let mut hi = high;
                    for p in 0..8 {
                        row_counts[p] += (lo & 0xff) as u32;
                        lo >>= 8;
                    }
                    for p in 0..8 {
                        row_counts[8 + p] += (hi & 0xff) as u32;
                        hi >>= 8;
                    }
                };
                add_row(&mut counts.rgb, rgb_low, rgb_high);
                if ALPHA {
                    add_row(&mut counts.alpha, a_low, a_high);
                }
            }
        }
    }
    counts
}

#[cfg(feature = "encoder")]
fn count_region_copy_phases_rgba_union(img: &ImageData) -> [u32; 256] {
    let split = count_region_copy_phases_rgba(img);
    let mut out = [0u32; 256];
    // Union count is only used for tests/diagnostics; sum is not the union when
    // both lanes match, so report the stronger RGB lane count.
    out.copy_from_slice(&split.rgb);
    out
}

#[cfg(feature = "encoder")]
const REGION_RGB_CHANNEL_UNITS: u64 = (REGION_TILE * REGION_TILE * 23) as u64;

#[cfg(feature = "encoder")]
const REGION_MIN_OVERHEAD_UNITS: u64 = 9 * 65536 * 2;

#[cfg(feature = "encoder")]
fn region_channel_units(alpha_mask: u32) -> [u64; 4] {
    [
        0,
        REGION_RGB_CHANNEL_UNITS,
        REGION_RGB_CHANNEL_UNITS,
        if alpha_mask == 0x1e { 512 } else { 0 },
    ]
}

#[cfg(feature = "encoder")]
fn region_tally_runs(runbuf: &[u64], totals: &mut [u32; 16]) {
    for &word in runbuf {
        let mut m = word;
        while m != 0 {
            let tz = m.trailing_zeros() as usize;
            totals[tz & 15] += 1;
            m &= m - 1;
        }
    }
}

#[cfg(feature = "encoder")]
fn region_upper_may_pass(
    totals: &[[u32; 16]; 4],
    units: &[u64; 4],
    nch: usize,
    alpha_cap: Option<u64>,
) -> bool {
    for ox in 0..16usize {
        let mut ub = 0u64;
        let rgb_nch = if alpha_cap.is_some() { nch.min(3) } else { nch };
        for c in 0..rgb_nch {
            ub += totals[c][ox] as u64 * units[c];
        }
        if let Some(cap) = alpha_cap {
            if totals[3][ox] != 0 {
                let run_ub =
                    totals[3][ox] as u64 * REGION_RGB_CHANNEL_UNITS;
                ub += cap.min(run_ub);
            }
        } else {
            for c in rgb_nch..nch {
                ub += totals[c][ox] as u64 * units[c];
            }
        }
        if ub > REGION_MIN_OVERHEAD_UNITS {
            return true;
        }
    }
    false
}

#[cfg(feature = "encoder")]
fn region_alpha_cap(img: &ImageData, alpha_mask: u32) -> Option<u64> {
    if img.channels == 4 && alpha_mask == 0x1e {
        Some(region_alpha_guaranteed_total(img))
    } else {
        None
    }
}

#[cfg(feature = "encoder")]
fn region_rgba_channel_precheck(
    img: &ImageData,
    alpha_mask: u32,
    alpha_cap: Option<u64>,
) -> bool {
    let w = img.width as usize;
    let h = img.height as usize;
    if img.bits != 8 || img.channels != 4 || w < REGION_TILE || h < REGION_TILE {
        return false;
    }
    let words = (w + 63) / 64;
    let mut bits: [Vec<u64>; 4] =
        std::array::from_fn(|_| vec![0u64; words + 1]);
    let mut runbuf = vec![0u64; words];
    let mut totals = [[0u32; 16]; 4];
    let units = region_channel_units(alpha_mask);
    let nch = if alpha_mask == 0x1e { 4 } else { 3 };
    let samples = img.samples.as_ptr();
    unsafe {
        for r in (0..h).step_by(REGION_TILE) {
            let row = samples.add(r * w * 4);
            if w > REGION_TILE {
                let [b0, b1, b2, b3] = &mut bits;
                eq_row_masks4_channels(
                    row.add(REGION_TILE * 4),
                    row,
                    w - REGION_TILE,
                    &mut b0[..words],
                    &mut b1[..words],
                    &mut b2[..words],
                    &mut b3[..words],
                    1,
                );
                for c in 0..nch {
                    run_mask16_into(&bits[c], words, runbuf.as_mut_ptr(), 1);
                    region_tally_runs(&runbuf, &mut totals[c]);
                }
                if region_upper_may_pass(&totals, &units, nch, alpha_cap) {
                    return true;
                }
            }
            if r >= REGION_TILE {
                let prev = samples.add((r - REGION_TILE) * w * 4);
                let [b0, b1, b2, b3] = &mut bits;
                eq_row_masks4_channels(
                    row,
                    prev,
                    w,
                    &mut b0[..words],
                    &mut b1[..words],
                    &mut b2[..words],
                    &mut b3[..words],
                    0,
                );
                for c in 0..nch {
                    run_mask16_into(&bits[c], words, runbuf.as_mut_ptr(), 1);
                    region_tally_runs(&runbuf, &mut totals[c]);
                }
                if region_upper_may_pass(&totals, &units, nch, alpha_cap) {
                    return true;
                }
            }
        }
    }
    false
}

#[cfg(feature = "encoder")]
fn add_region_row_counts(
    counts: &mut [u32; 256],
    vy: usize,
    low: u64,
    high: u64,
) {
    if low == 0 && high == 0 {
        return;
    }
    let row_counts = &mut counts[vy..vy + 16];
    let mut lo = low;
    let mut hi = high;
    for p in 0..8 {
        row_counts[p] += (lo & 0xff) as u32;
        lo >>= 8;
    }
    for p in 0..8 {
        row_counts[8 + p] += (hi & 0xff) as u32;
        hi >>= 8;
    }
}

#[cfg(feature = "encoder")]
fn count_region_copy_phases_rgba_channels(
    img: &ImageData,
    alpha_mask: u32,
) -> [[u32; 256]; 4] {
    let w = img.width as usize;
    let h = img.height as usize;
    let mut counts = [[0u32; 256]; 4];
    if img.bits != 8 || img.channels != 4 || w < REGION_TILE || h < REGION_TILE {
        return counts;
    }
    let words = (w + 63) / 64;
    let mut bits: [Vec<u64>; 4] =
        std::array::from_fn(|_| vec![0u64; words + 1]);
    let mut rings_h: [Vec<u64>; 4] =
        std::array::from_fn(|_| vec![0u64; 16 * words]);
    let mut rings_v: [Vec<u64>; 4] =
        std::array::from_fn(|_| vec![0u64; 16 * words]);
    let mut nz_h = [[false; 16]; 4];
    let mut nz_v = [[false; 16]; 4];
    let mut active_h = [0u32; 4];
    let mut active_v = [0u32; 4];
    let nch = if alpha_mask == 0x1e { 4 } else { 3 };
    let samples = img.samples.as_ptr();
    for r in 0..h {
        let row = unsafe { samples.add(r * w * 4) };
        let slot = r & 15;
        let h_any = if w > REGION_TILE {
            let [b0, b1, b2, b3] = &mut bits;
            unsafe {
                eq_row_masks4_channels(
                    row.add(REGION_TILE * 4),
                    row,
                    w - REGION_TILE,
                    &mut b0[..words],
                    &mut b1[..words],
                    &mut b2[..words],
                    &mut b3[..words],
                    1,
                )
            }
        } else {
            [0u16; 4]
        };
        for c in 0..nch {
            let hn = h_any[c] != 0
                && run_mask16_into(
                    &bits[c],
                    words,
                    unsafe { rings_h[c].as_mut_ptr().add(slot) },
                    16,
                );
            if nz_h[c][slot] {
                active_h[c] -= 1;
            }
            if hn {
                active_h[c] += 1;
            }
            nz_h[c][slot] = hn;
        }
        let v_any = if r >= REGION_TILE {
            let prev = unsafe { samples.add((r - REGION_TILE) * w * 4) };
            let [b0, b1, b2, b3] = &mut bits;
            unsafe {
                eq_row_masks4_channels(
                    row,
                    prev,
                    w,
                    &mut b0[..words],
                    &mut b1[..words],
                    &mut b2[..words],
                    &mut b3[..words],
                    0,
                )
            }
        } else {
            [0u16; 4]
        };
        for c in 0..nch {
            let vn = v_any[c] != 0
                && run_mask16_into(
                    &bits[c],
                    words,
                    unsafe { rings_v[c].as_mut_ptr().add(slot) },
                    16,
                );
            if nz_v[c][slot] {
                active_v[c] -= 1;
            }
            if vn {
                active_v[c] += 1;
            }
            nz_v[c][slot] = vn;
        }
        if r >= 15 {
            let ay = r - 15;
            let vy = ((ay & 15) << 4) as usize;
            for c in 0..nch {
                let vr = active_v[c] == 16;
                let hr = active_h[c] == 16;
                if vr || hr {
                    let vp = rings_v[c].as_ptr();
                    let hp = rings_h[c].as_ptr();
                    let mut low = 0u64;
                    let mut high = 0u64;
                    for wi in 0..words {
                        let off = wi * 16;
                        let mut m = 0u64;
                        if vr {
                            m |= unsafe { and16_slots(vp.add(off)) };
                        }
                        if hr {
                            m |= unsafe { and16_slots(hp.add(off)) };
                        }
                        if m != 0 {
                            let x = m;
                            low += PHASE_BYTE_COUNTS[(x & 0xff) as usize]
                                + PHASE_BYTE_COUNTS[((x >> 16) & 0xff) as usize]
                                + PHASE_BYTE_COUNTS[((x >> 32) & 0xff) as usize]
                                + PHASE_BYTE_COUNTS[((x >> 48) & 0xff) as usize];
                            high += PHASE_BYTE_COUNTS[((x >> 8) & 0xff) as usize]
                                + PHASE_BYTE_COUNTS[((x >> 24) & 0xff) as usize]
                                + PHASE_BYTE_COUNTS[((x >> 40) & 0xff) as usize]
                                + PHASE_BYTE_COUNTS[((x >> 56) & 0xff) as usize];
                        }
                    }
                    add_region_row_counts(&mut counts[c], vy, low, high);
                }
            }
        }
    }
    counts
}

#[cfg(feature = "encoder")]
fn choose_region_phase_channels(
    img: &ImageData,
    alpha_mask: u32,
    alpha_cap: Option<u64>,
) -> Option<RegionSelection> {
    let counts = count_region_copy_phases_rgba_channels(img, alpha_mask);
    let units = region_channel_units(alpha_mask);
    let nch = if alpha_mask == 0x1e { 4 } else { 3 };
    let rgb_nch = if alpha_cap.is_some() { nch.min(3) } else { nch };
    let mut scores = [0u64; 256];
    let mut max_score = 0u64;
    for p in 0..256usize {
        let mut s = 0u64;
        for c in 0..rgb_nch {
            s += counts[c][p] as u64 * units[c];
        }
        if let Some(cap) = alpha_cap {
            if counts[3][p] != 0 {
                let run_ub =
                    counts[3][p] as u64 * REGION_RGB_CHANNEL_UNITS;
                s += cap.min(run_ub);
            }
        } else {
            for c in rgb_nch..nch {
                s += counts[c][p] as u64 * units[c];
            }
        }
        scores[p] = s;
        max_score = max_score.max(s);
    }
    if max_score <= REGION_MIN_OVERHEAD_UNITS {
        return None;
    }
    let mut ranked: Vec<(u64, usize)> = (0..256usize)
        .map(|p| (scores[p], p))
        .filter(|&(s, _)| s != 0)
        .collect();
    ranked.sort_by(|a, b| b.0.cmp(&a.0).then(a.1.cmp(&b.1)));
    let mut phases: Vec<usize> = ranked.iter().take(8).map(|&(_, p)| p).collect();
    if scores[0] != 0 && !phases.contains(&0) {
        phases.push(0);
    }
    let mut base_score = None;
    let mut base_sel = None;
    let mut best_nonzero: Option<(u64, usize, Vec<u8>, Vec<u8>)> = None;
    for &phase in &phases {
        let ox = phase & 15;
        let oy = (phase >> 4) & 15;
        let (base_modes, full_res) =
            region_phase_full_modes(img, ox, oy, alpha_mask);
        let mut local: Option<(u64, Vec<u8>, Vec<u8>)> = full_res;
        if let Some(part) =
            region_phase_partial(img, ox, oy, alpha_mask, &base_modes)
        {
            if local.as_ref().map_or(true, |b| part.0 > b.0) {
                local = Some(part);
            }
        }
        if let Some((score, modes, map)) = local {
            if phase == 0 {
                base_score = Some(score);
                base_sel = Some(RegionSelection {
                    phase: (0, 0),
                    modes,
                    map,
                });
            } else {
                let replace = match best_nonzero {
                    None => true,
                    Some((bs, bp, _, _)) => {
                        score > bs || (score == bs && phase < bp)
                    }
                };
                if replace {
                    best_nonzero = Some((score, phase, modes, map));
                }
            }
        }
    }
    if let Some((score, phase, modes, map)) = best_nonzero {
        let wins = match base_score {
            Some(base) => score > base.saturating_add(32 * 65536),
            None => true,
        };
        if wins {
            return Some(RegionSelection {
                phase: (phase & 15, (phase >> 4) & 15),
                modes,
                map,
            });
        }
    }
    base_sel
}

#[cfg(feature = "encoder")]
struct RegionSelection {
    phase: (usize, usize),
    modes: Vec<u8>,
    map: Vec<u8>,
}

/// Cheap exact upper-bound precheck: a full 16x16 RGB tile match implies a
/// 16-pixel row equality run on the sampled row residue. If every x-phase
/// has fewer than 67 sampled-row runs, no phase can reach the selector's
/// 67-tile floor, so the full scan can be skipped.
#[cfg(feature = "encoder")]
fn region_rgb_run_precheck(img: &ImageData) -> bool {
    let w = img.width as usize;
    let h = img.height as usize;
    let ch = img.channels as usize;
    if img.bits != 8 || (ch != 3 && ch != 4) || w < REGION_TILE || h < REGION_TILE {
        return false;
    }
    let samples = img.samples.as_ptr();
    let words = (w + 63) / 64;
    let mut bits = vec![0u64; words + 1];
    let mut runs = vec![0u64; words];
    let mut totals = [0u32; 16];
    macro_rules! tally_runs {
        () => {{
            run_mask16_into(&bits, words, runs.as_mut_ptr(), 1);
            for wi in 0..words {
                let mut m = unsafe { *runs.get_unchecked(wi) };
                while m != 0 {
                    let tz = m.trailing_zeros() as usize;
                    let ox = (wi * 64 + tz) & 15;
                    totals[ox] += 1;
                    if totals[ox] >= 67 {
                        return true;
                    }
                    m &= m - 1;
                }
            }
        }};
    }
    unsafe {
        for r in (0..h).step_by(REGION_TILE) {
            let row = samples.add(r * w * ch);
            if w > REGION_TILE {
                if ch == 4 {
                    eq_row_masks4_split::<false>(
                        row.add(REGION_TILE * 4),
                        row,
                        w - REGION_TILE,
                        &mut bits[..words],
                        &mut [],
                        1,
                    );
                } else {
                    eq_row_masks_for::<3>(
                        row.add(REGION_TILE * 3),
                        row,
                        w - REGION_TILE,
                        &mut bits[..words],
                        1,
                    );
                }
                tally_runs!();
            }
            if r >= REGION_TILE {
                let prev = samples.add((r - REGION_TILE) * w * ch);
                if ch == 4 {
                    eq_row_masks4_split::<false>(
                        row,
                        prev,
                        w,
                        &mut bits[..words],
                        &mut [],
                        0,
                    );
                } else {
                    eq_row_masks_for::<3>(
                        row,
                        prev,
                        w,
                        &mut bits[..words],
                        0,
                    );
                }
                tally_runs!();
            }
        }
    }
    false
}

#[cfg(feature = "encoder")]
fn region_ext_header_bytes(ox: usize, oy: usize) -> u64 {
    if ox == 0 && oy == 0 {
        2
    } else {
        3
    }
}

#[cfg(feature = "encoder")]
fn region_legacy_header_bytes(ox: usize, oy: usize) -> u64 {
    let phase = (ox as u8) | ((oy as u8) << 4);
    if ox == 0 && oy == 0 {
        0
    } else if phase & 0x80 == 0 {
        2
    } else {
        3
    }
}

#[cfg(feature = "encoder")]
fn region_phase_evaluate_modes(
    img: &ImageData,
    ox: usize,
    oy: usize,
    alpha_mask: u32,
    modes: Vec<u8>,
    legacy_gate: bool,
    alpha_tiles: Option<&[u32]>,
) -> Option<(u64, Vec<u8>, Vec<u8>)> {
    let ch = img.channels as usize;
    let (cols, rows) = region_dims(img.width as usize, img.height as usize, ox, oy);
    let selected = modes.iter().filter(|&&m| m != 0).count() as u64;
    if selected == 0 {
        return None;
    }
    let guaranteed = if legacy_gate {
        selected.saturating_mul((REGION_TILE * REGION_TILE * 3 * 23) as u64)
    } else {
        region_modes_guaranteed_units(
            img,
            ox,
            oy,
            &modes,
            ch,
            alpha_mask,
            alpha_tiles,
        )
    };
    if guaranteed == 0 {
        return None;
    }
    // RGB-copy (mask 0x07) partials skip channel 0 and code alpha alone, so
    // their payload value is not bounded well by the conservative copy units.
    // Opaque streams also keep the baseline gate to preserve canonical
    // screen/screenshot selection exactly. For non-opaque prefix-preserving
    // partial masks, account for the actual compact map size in the gate.
    let uses_odd_partial = ch == 4
        && modes
            .iter()
            .any(|&m| m >= 3 && region_copied_channels(m, 4) & 1 != 0);
    let has_full_mode = modes.iter().any(|&m| m > 0 && m < 3);
    let has_partial_mode = modes.iter().any(|&m| m >= 3);
    let compact_gate_ok = !uses_odd_partial
        && (alpha_mask == 0x1e
            || (alpha_mask == 1 && (!has_full_mode || has_partial_mode)));
    if !compact_gate_ok {
        let selection_format = region_selection_map_format(&modes, ch);
        let selection_framing = match selection_format {
            RegionSelectionMapFormat::Legacy => {
                region_legacy_header_bytes(ox, oy) + 5
            }
            RegionSelectionMapFormat::FixedFull(_) => {
                region_ext_header_bytes(ox, oy) + 6
            }
            _ => region_ext_header_bytes(ox, oy) + 5,
        };
        if guaranteed <= (4 + selection_framing) * 65536 * 2 {
            return None;
        }
        let selection_map =
            encode_region_map_selection(&modes, cols, rows, selection_format);
        let overhead = (selection_map.len() as u64 + selection_framing) * 65536 * 2;
        if guaranteed <= overhead {
            return None;
        }
        let format = region_map_format(&modes, ch);
        let map = encode_region_map_with_format(&modes, cols, rows, format);
        Some((guaranteed - overhead, modes, map))
    } else {
        let format = if ch == 4 {
            region_map_format(&modes, ch)
        } else {
            RegionMapFormat::Legacy
        };
        let header_bytes = match format {
            RegionMapFormat::Legacy => region_legacy_header_bytes(ox, oy),
            RegionMapFormat::FixedPalette(_) => {
                region_ext_header_bytes(ox, oy) + 1
            }
            _ => region_ext_header_bytes(ox, oy),
        };
        let framing = header_bytes + 5;
        if guaranteed <= (4 + framing) * 65536 * 2 {
            return None;
        }
        let map = encode_region_map_with_format(&modes, cols, rows, format);
        let mut varint_len = 1u64;
        let mut v = (map.len() as u32) >> 7;
        while v != 0 {
            varint_len += 1;
            v >>= 7;
        }
        let overhead =
            (map.len() as u64 + header_bytes + varint_len) * 65536 * 2;
        if guaranteed > overhead {
            Some((guaranteed - overhead, modes, map))
        } else {
            None
        }
    }
}

#[cfg(feature = "encoder")]
fn region_phase_evaluate(
    img: &ImageData,
    ox: usize,
    oy: usize,
    alpha_mask: u32,
    modes: Vec<u8>,
    legacy_gate: bool,
) -> Option<(u64, Vec<u8>, Vec<u8>)> {
    let alpha_tiles = if !legacy_gate
        && img.channels == 4
        && alpha_mask == 0x1e
    {
        Some(region_alpha_tile_units(img, ox, oy))
    } else {
        None
    };
    let mut best = region_phase_evaluate_modes(
        img,
        ox,
        oy,
        alpha_mask,
        modes.clone(),
        legacy_gate,
        alpha_tiles.as_deref(),
    );
    if img.channels != 4 || legacy_gate {
        return best;
    }
    let mut partial_masks: Vec<u8> = Vec::new();
    for &m in &modes {
        if m >= 3 {
            let mask = region_copied_channels(m, 4);
            if !partial_masks.contains(&mask) {
                partial_masks.push(mask);
            }
        }
    }
    if partial_masks.len() < 2 {
        return best;
    }
    for mask in partial_masks {
        let trimmed: Vec<u8> = modes
            .iter()
            .map(|&m| {
                if m >= 3 && region_copied_channels(m, 4) != mask {
                    0
                } else {
                    m
                }
            })
            .collect();
        if let Some(cand) = region_phase_evaluate_modes(
            img,
            ox,
            oy,
            alpha_mask,
            trimmed,
            false,
            alpha_tiles.as_deref(),
        ) {
            if best.as_ref().map_or(true, |b| cand.0 > b.0) {
                best = Some(cand);
            }
        }
    }
    best
}

#[cfg(feature = "encoder")]
fn region_phase_full(
    img: &ImageData,
    ox: usize,
    oy: usize,
    alpha_mask: u32,
) -> Option<(u64, Vec<u8>, Vec<u8>)> {
    let modes = build_region_copy_map_full(img, ox, oy);
    region_phase_evaluate(img, ox, oy, alpha_mask, modes, true)
}

#[cfg(feature = "encoder")]
fn region_phase_full_modes(
    img: &ImageData,
    ox: usize,
    oy: usize,
    alpha_mask: u32,
) -> (Vec<u8>, Option<(u64, Vec<u8>, Vec<u8>)>) {
    let modes = build_region_copy_map_full(img, ox, oy);
    let res = region_phase_evaluate(img, ox, oy, alpha_mask, modes.clone(), true);
    (modes, res)
}

#[cfg(feature = "encoder")]
fn region_phase_partial(
    img: &ImageData,
    ox: usize,
    oy: usize,
    alpha_mask: u32,
    base_modes: &[u8],
) -> Option<(u64, Vec<u8>, Vec<u8>)> {
    let ch = img.channels as usize;
    if ch != 4 {
        return None;
    }
    let base = base_modes;
    let mut best: Option<(u64, Vec<u8>, Vec<u8>)> = None;
    let mut consider = |res: Option<(u64, Vec<u8>, Vec<u8>)>| {
        if let Some(r) = res {
            if best.as_ref().map_or(true, |b| r.0 > b.0) {
                best = Some(r);
            }
        }
    };
    let modes_rgb = if alpha_mask == 1 {
        base.to_vec()
    } else {
        build_region_copy_map(img, ox, oy, alpha_mask, 1, Some(base))
    };
    if alpha_mask != 1 && modes_rgb.iter().any(|&m| m >= 3) {
        consider(region_phase_evaluate(
            img,
            ox,
            oy,
            alpha_mask,
            modes_rgb.clone(),
            false,
        ));
    }
    let mut tried_modes = modes_rgb;
    if alpha_mask == 0x1e {
        let modes_both = build_region_copy_map(img, ox, oy, alpha_mask, 2, Some(base));
        if modes_both.iter().any(|&m| m >= 3) && modes_both != tried_modes {
            consider(region_phase_evaluate(
                img,
                ox,
                oy,
                alpha_mask,
                modes_both.clone(),
                false,
            ));
            tried_modes = modes_both;
        }
    }
    let modes_all = build_region_copy_map(img, ox, oy, alpha_mask, 3, Some(base));
    let has_extended_mask = modes_all.iter().any(|&m| {
        m >= 3
            && !matches!(
                region_copied_channels(m, 4),
                0x07 | 0x08 | 0x0c | 0x0e
            )
    });
    if modes_all.iter().any(|&m| m >= 3) && modes_all != tried_modes {
        consider(region_phase_evaluate(
            img,
            ox,
            oy,
            alpha_mask,
            modes_all.clone(),
            false,
        ));
    }
    if alpha_mask == 0x1e && has_extended_mask {
        let modes_suffix =
            build_region_copy_map(img, ox, oy, alpha_mask, 4, Some(base));
        if modes_suffix.iter().any(|&m| m >= 3) && modes_suffix != tried_modes {
            consider(region_phase_evaluate(
                img,
                ox,
                oy,
                alpha_mask,
                modes_suffix,
                false,
            ));
        }
    }
    best
}

#[cfg(feature = "encoder")]
fn choose_region_phase(img: &ImageData, alpha_mask: u32) -> Option<RegionSelection> {
    if (img.channels != 3 && img.channels != 4) || img.bits != 8 {
        return None;
    }
    if !region_rgb_run_precheck(img) {
        let alpha_cap = region_alpha_cap(img, alpha_mask);
        if img.channels == 4
            && region_rgba_channel_precheck(img, alpha_mask, alpha_cap)
        {
            return choose_region_phase_channels(img, alpha_mask, alpha_cap);
        }
        return None;
    }
    let (rgb_counts, alpha_counts, weighted, is_rgba) = if img.channels == 4 {
        let split = if alpha_mask == 1 {
            count_region_copy_phases_rgba_rgb_only(img)
        } else {
            count_region_copy_phases_rgba(img)
        };
        let RegionPhaseCounts {
            rgb: rgb_counts,
            alpha: scan_alpha,
        } = split;
        let alpha_counts = if alpha_mask == 1 {
            region_opaque_alpha_counts(img.width as usize, img.height as usize)
        } else {
            scan_alpha
        };
        let max_rgb = *rgb_counts.iter().max().unwrap_or(&0) as u64;
        // Pure alpha-only maps cannot pay the conservative map framing with
        // the route-bit lower bound, so require useful RGB repetition.
        if max_rgb < 67 {
            let alpha_cap = region_alpha_cap(img, alpha_mask);
            if region_rgba_channel_precheck(img, alpha_mask, alpha_cap) {
                return choose_region_phase_channels(img, alpha_mask, alpha_cap);
            }
            return None;
        }
        let mut weighted = [0u64; 256];
        for p in 0..256usize {
            weighted[p] = rgb_counts[p] as u64 * 34 + alpha_counts[p] as u64;
        }
        (rgb_counts, alpha_counts, weighted, true)
    } else {
        let counts = count_region_copy_phases(img);
        let mut weighted = [0u64; 256];
        for p in 0..256usize {
            weighted[p] = counts[p] as u64;
        }
        (counts, [0u32; 256], weighted, false)
    };
    let base_count = weighted[0];
    let max_count = *weighted.iter().max().unwrap_or(&0);
    // The conservative gate needs enough selected tiles to pay for its
    // framing; below 67 tiles no phase can be accepted.
    if max_count < 67 {
        let alpha_cap = region_alpha_cap(img, alpha_mask);
        if img.channels == 4
            && region_rgba_channel_precheck(img, alpha_mask, alpha_cap)
        {
            return choose_region_phase_channels(img, alpha_mask, alpha_cap);
        }
        return None;
    }
    let mut phases = vec![0usize];
    let mut ranked: Vec<(u64, usize)> = (1..256usize)
        .map(|p| (weighted[p], p))
        .filter(|&(c, _)| c != 0)
        .collect();
    ranked.sort_by(|a, b| b.0.cmp(&a.0).then(a.1.cmp(&b.1)));
    let threshold = base_count.saturating_add(if is_rgba { 16 * 34 } else { 16 });
    for &(count, phase) in ranked.iter().take(4) {
        if count >= threshold {
            phases.push(phase);
        }
    }
    if is_rgba {
        let mut base_sel = None;
        let mut best_nonzero: Option<(u64, usize, Vec<u8>, Vec<u8>)> = None;
        let mut full_winner: Option<RegionSelection> = None;
        let mut full_base_score = None;
        let mut full_modes_by_phase: Vec<(usize, Vec<u8>)> = Vec::new();
        for &phase in &phases {
            let ox = phase & 15;
            let oy = (phase >> 4) & 15;
            let (full_modes, full_res) =
                region_phase_full_modes(img, ox, oy, alpha_mask);
            full_modes_by_phase.push((phase, full_modes));
            if let Some((score, modes, map)) = full_res {
                let sel = RegionSelection {
                    phase: (ox, oy),
                    modes,
                    map,
                };
                if phase == 0 {
                    full_base_score = Some(score);
                    base_sel = Some(sel);
                } else {
                    let replace = match best_nonzero {
                        None => true,
                        Some((bs, bp, _, _)) => {
                            score > bs || (score == bs && phase < bp)
                        }
                    };
                    if replace {
                        best_nonzero = Some((score, phase, sel.modes, sel.map));
                    }
                }
            }
        }
        if let Some(sel) = base_sel.take() {
            full_winner = Some(sel);
        }
        if let Some((score, phase, modes, map)) = best_nonzero {
            let wins = match full_base_score {
                Some(base) => score > base.saturating_add(32 * 65536),
                None => true,
            };
            if wins {
                full_winner = Some(RegionSelection {
                    phase: (phase & 15, (phase >> 4) & 15),
                    modes,
                    map,
                });
            }
        }
        if let Some(sel) = full_winner {
            let phase = sel.phase;
            let idx = (phase.0 | (phase.1 << 4)) as usize;
            let selected = sel.modes.iter().filter(|&&m| m != 0).count() as u64;
            let evidence_rgb = rgb_counts[idx] as u64 > selected.saturating_add(16);
            let evidence_alpha = alpha_mask == 0x1e
                && alpha_counts[idx] as u64 > selected.saturating_add(16);
            if evidence_rgb || evidence_alpha {
                if let Some((_score, modes, map)) = region_phase_partial(
                    img,
                    phase.0,
                    phase.1,
                    alpha_mask,
                    &sel.modes,
                ) {
                    return Some(RegionSelection { phase, modes, map });
                }
            }
            return Some(sel);
        }
        let mut partial_base_score = None;
        let mut partial_base_sel = None;
        let mut partial_best_nonzero: Option<(u64, usize, Vec<u8>, Vec<u8>)> =
            None;
        for (phase, base_modes) in &full_modes_by_phase {
            let phase = *phase;
            let ox = phase & 15;
            let oy = (phase >> 4) & 15;
            if let Some((score, modes, map)) =
                region_phase_partial(img, ox, oy, alpha_mask, base_modes)
            {
                if phase == 0 {
                    partial_base_score = Some(score);
                    partial_base_sel = Some(RegionSelection {
                        phase: (0, 0),
                        modes,
                        map,
                    });
                } else {
                    let replace = match partial_best_nonzero {
                        None => true,
                        Some((bs, bp, _, _)) => {
                            score > bs || (score == bs && phase < bp)
                        }
                    };
                    if replace {
                        partial_best_nonzero = Some((score, phase, modes, map));
                    }
                }
            }
        }
        if let Some((score, phase, modes, map)) = partial_best_nonzero {
            let wins = match partial_base_score {
                Some(base) => score > base.saturating_add(32 * 65536),
                None => true,
            };
            if wins {
                return Some(RegionSelection {
                    phase: (phase & 15, (phase >> 4) & 15),
                    modes,
                    map,
                });
            }
        }
        if let Some(sel) = partial_base_sel {
            return Some(sel);
        }
        let alpha_cap = region_alpha_cap(img, alpha_mask);
        if region_rgba_channel_precheck(img, alpha_mask, alpha_cap) {
            return choose_region_phase_channels(img, alpha_mask, alpha_cap);
        }
        return None;
    }
    let mut base_score = None;
    let mut base_sel = None;
    let mut best_nonzero: Option<(u64, usize, Vec<u8>, Vec<u8>)> = None;
    for &phase in &phases {
        let ox = phase & 15;
        let oy = (phase >> 4) & 15;
        if let Some((score, modes, map)) =
            region_phase_full(img, ox, oy, alpha_mask)
        {
            if phase == 0 {
                base_score = Some(score);
                base_sel = Some(RegionSelection {
                    phase: (0, 0),
                    modes,
                    map,
                });
            } else {
                let replace = match best_nonzero {
                    None => true,
                    Some((bs, bp, _, _)) => score > bs || (score == bs && phase < bp),
                };
                if replace {
                    best_nonzero = Some((score, phase, modes, map));
                }
            }
        }
    }
    if let Some((score, phase, modes, map)) = best_nonzero {
        let wins = match base_score {
            Some(base) => score > base.saturating_add(32 * 65536),
            None => true,
        };
        if wins {
            return Some(RegionSelection {
                phase: (phase & 15, (phase >> 4) & 15),
                modes,
                map,
            });
        }
    }
    base_sel
}

#[inline(always)]
fn region_map_ctxs(
    modes: &[u8],
    cols: usize,
    ty: usize,
    tx: usize,
) -> (usize, usize) {
    let i = ty * cols + tx;
    let l = if tx > 0 { region_ctx_mode(modes[i - 1]) } else { 0 };
    let u = if ty > 0 { region_ctx_mode(modes[i - cols]) } else { 0 };
    let ll = if tx > 1 { modes[i - 2] } else { 0 };
    let uu = if ty > 1 { modes[i - cols * 2] } else { 0 };
    let ul = if ty > 0 && tx > 0 {
        region_ctx_mode(modes[i - cols - 1]) as u8
    } else {
        0
    };
    let ur = if ty > 0 && tx + 1 < cols {
        modes[i - cols + 1]
    } else {
        0
    };
    let ne = (ll != 0) as usize
        + (((uu != 0) as usize) << 1)
        + (((ul != 0) as usize) << 2)
        + (((ur != 0) as usize) << 3);
    let copy = (l * 3 + u) * 16 + ne;
    let dir = (l * 3 + u) * 3 + ul as usize;
    (copy, dir)
}

/// Contexts for non-legacy partial region maps. Direction adds the causal
/// left/up copy directions; the partial flag adds whether the second-left tile
/// is occupied, which captures partial-mask run continuations without mixing
/// the legacy full-map contexts.
#[inline(always)]
fn region_partial_ctxs(
    modes: &[u8],
    cols: usize,
    ty: usize,
    tx: usize,
    dir: usize,
) -> (usize, usize, usize) {
    let i = ty * cols + tx;
    let l = if tx > 0 { region_ctx_mode(modes[i - 1]) } else { 0 };
    let u = if ty > 0 { region_ctx_mode(modes[i - cols]) } else { 0 };
    let ll = if tx > 1 { modes[i - 2] } else { 0 };
    let uu = if ty > 1 { modes[i - cols * 2] } else { 0 };
    let ul = if ty > 0 && tx > 0 {
        region_ctx_mode(modes[i - cols - 1]) as u8
    } else {
        0
    };
    let ur = if ty > 0 && tx + 1 < cols {
        modes[i - cols + 1]
    } else {
        0
    };
    let ne = (ll != 0) as usize
        + (((uu != 0) as usize) << 1)
        + (((ul != 0) as usize) << 2)
        + (((ur != 0) as usize) << 3);
    let copy = (l * 3 + u) * 16 + ne;
    let ld = if tx > 0 && modes[i - 1] != 0 {
        region_mode_dir(modes[i - 1]) as usize
    } else {
        0
    };
    let ud = if ty > 0 && modes[i - cols] != 0 {
        region_mode_dir(modes[i - cols]) as usize
    } else {
        0
    };
    let dctx = (l * 3 + u) * 4 + ld * 2 + ud;
    let left_partial = (tx > 0 && modes[i - 1] >= 3) as usize;
    let up_partial = (ty > 0 && modes[i - cols] >= 3) as usize;
    let left2_nonzero = (tx > 1 && modes[i - 2] != 0) as usize;
    let pctx = dir | (left_partial << 1) | (up_partial << 2) | (left2_nonzero << 3);
    (copy, dctx, pctx)
}

#[inline(always)]
fn region_palette_ctx(
    modes: &[u8],
    cols: usize,
    ty: usize,
    tx: usize,
    dir: usize,
    masks: (u8, u8, u8),
) -> usize {
    let i = ty * cols + tx;
    let idx = |m: u8| -> usize {
        if m < 3 {
            3
        } else {
            let cm = region_copied_channels(m, 4);
            if cm == masks.0 {
                0
            } else if cm == masks.1 {
                1
            } else if cm == masks.2 {
                2
            } else {
                3
            }
        }
    };
    let left = if tx > 0 { idx(modes[i - 1]) } else { 3 };
    let up = if ty > 0 { idx(modes[i - cols]) } else { 3 };
    dir | (left << 1) | (up << 3)
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
enum RegionMapFormat {
    Legacy,
    General,
    Fixed(u8),
    /// Fixed partial mask mixed with legacy full-copy tiles.
    FixedFull(u8),
    /// Two fixed partial masks mixed with legacy full-copy tiles.
    FixedPair(u8, u8),
    /// Three safe suffix partial masks mixed with legacy full-copy tiles.
    FixedTriple(u8, u8, u8),
    /// Arbitrary palette of safe partial masks selected by a 7-bit mask.
    FixedPalette(u8),
}

const REGION_SUFFIX_TRIPLE: (u8, u8, u8) = (0x08, 0x0c, 0x0e);

const REGION_PALETTE_MASKS: [u8; 7] = [0x04, 0x06, 0x07, 0x08, 0x0a, 0x0c, 0x0e];

fn region_palette_mask_list(bits: u8) -> ([u8; 7], usize) {
    let mut out = [0u8; 7];
    let mut count = 0usize;
    for (i, &mask) in REGION_PALETTE_MASKS.iter().enumerate() {
        if bits & (1 << i) != 0 {
            out[count] = mask;
            count += 1;
        }
    }
    (out, count)
}

#[inline(always)]
fn region_palette_tree_ctx(
    modes: &[u8],
    cols: usize,
    ty: usize,
    tx: usize,
    dir: usize,
    palette: &[u8; 7],
    k: usize,
) -> usize {
    let i = ty * cols + tx;
    let idx = |m: u8| -> usize {
        if m < 3 {
            7
        } else {
            let cm = region_copied_channels(m, 4);
            palette[..k].iter().position(|&x| x == cm).unwrap_or(7)
        }
    };
    let left = if tx > 0 { idx(modes[i - 1]) } else { 7 };
    let up = if ty > 0 { idx(modes[i - cols]) } else { 7 };
    dir | (left << 1) | (up << 4)
}

const REGION_PAIR_MASKS: [(u8, u8); 21] = [
    (0x04, 0x06),
    (0x04, 0x07),
    (0x04, 0x08),
    (0x04, 0x0c),
    (0x04, 0x0e),
    (0x06, 0x07),
    (0x06, 0x08),
    (0x06, 0x0c),
    (0x06, 0x0e),
    (0x07, 0x08),
    (0x07, 0x0c),
    (0x07, 0x0e),
    (0x08, 0x0c),
    (0x08, 0x0e),
    (0x0c, 0x0e),
    (0x04, 0x0a),
    (0x06, 0x0a),
    (0x07, 0x0a),
    (0x08, 0x0a),
    (0x0a, 0x0c),
    (0x0a, 0x0e),
];

#[cfg(feature = "encoder")]
fn region_pair_index(a: u8, b: u8) -> Option<u8> {
    let lo = a.min(b);
    let hi = a.max(b);
    REGION_PAIR_MASKS
        .iter()
        .position(|&(x, y)| x == lo && y == hi)
        .map(|i| i as u8)
}

#[cfg(feature = "encoder")]
fn region_map_format(modes: &[u8], channels: usize) -> RegionMapFormat {
    let mut masks = [0u8; 16];
    let mut nmasks = 0usize;
    let mut has_full = false;
    let mut has_partial = false;
    let mut palette_bits = 0u8;
    let mut palette_ok = true;
    for &m in modes {
        if m == 0 {
            continue;
        }
        if m < 3 {
            has_full = true;
            continue;
        }
        has_partial = true;
        let cm = region_copied_channels(m, channels);
        if !masks[..nmasks].contains(&cm) {
            masks[nmasks] = cm;
            nmasks += 1;
        }
        if let Some(idx) = REGION_PALETTE_MASKS.iter().position(|&x| x == cm) {
            palette_bits |= 1 << idx;
        } else {
            palette_ok = false;
        }
    }
    if !has_partial {
        return RegionMapFormat::Legacy;
    }
    if nmasks == 1 && masks[0] != 0 && masks[0] < 0x0f {
        if !has_full {
            return RegionMapFormat::Fixed(masks[0]);
        }
        return RegionMapFormat::FixedFull(masks[0]);
    }
    if nmasks == 2 {
        if let Some(idx) = region_pair_index(masks[0], masks[1]) {
            let (a, b) = REGION_PAIR_MASKS[idx as usize];
            return RegionMapFormat::FixedPair(a, b);
        }
    }
    if nmasks == 3 {
        let mut sorted = [masks[0], masks[1], masks[2]];
        sorted.sort_unstable();
        if sorted
            == [
                REGION_SUFFIX_TRIPLE.0,
                REGION_SUFFIX_TRIPLE.1,
                REGION_SUFFIX_TRIPLE.2,
            ]
        {
            return RegionMapFormat::FixedTriple(
                REGION_SUFFIX_TRIPLE.0,
                REGION_SUFFIX_TRIPLE.1,
                REGION_SUFFIX_TRIPLE.2,
            );
        }
    }
    if palette_ok && palette_bits.count_ones() >= 2 {
        return RegionMapFormat::FixedPalette(palette_bits);
    }
    RegionMapFormat::General
}

#[cfg(feature = "encoder")]
fn encode_region_map_fixed(modes: &[u8], cols: usize, rows: usize) -> Vec<u8> {
    let mut enc = Encoder::with_capacity(modes.len() / 4 + 16);
    let mut copy_ctrs = [BinCounter::new(); 144];
    let mut dir_ctrs = [BinCounter::new(); 36];
    for ty in 0..rows {
        for tx in 0..cols {
            let i = ty * cols + tx;
            let mode = modes[i];
            let dir = if mode == 0 { 0 } else { region_mode_dir(mode) as usize };
            let (cctx, dctx, _) = region_partial_ctxs(modes, cols, ty, tx, dir);
            let bit = (mode != 0) as u32;
            let p = copy_ctrs[cctx].p();
            enc.encode(bit, p);
            copy_ctrs[cctx].observe(bit);
            if bit != 0 {
                let dbit = dir as u32;
                let p = dir_ctrs[dctx].p();
                enc.encode(dbit, p);
                dir_ctrs[dctx].observe(dbit);
            }
        }
    }
    enc.finish()
}

#[cfg(feature = "encoder")]
fn encode_region_map_fixed_full(
    modes: &[u8],
    cols: usize,
    rows: usize,
    mask: u8,
) -> Vec<u8> {
    let _ = mask;
    let mut enc = Encoder::with_capacity(modes.len() / 4 + 16);
    let mut copy_ctrs = [BinCounter::new(); 144];
    let mut dir_ctrs = [BinCounter::new(); 36];
    let mut part_ctrs = [BinCounter::new(); 16];
    for ty in 0..rows {
        for tx in 0..cols {
            let i = ty * cols + tx;
            let mode = modes[i];
            let dir = if mode == 0 { 0 } else { region_mode_dir(mode) as usize };
            let (cctx, dctx, pctx) =
                region_partial_ctxs(modes, cols, ty, tx, dir);
            let bit = (mode != 0) as u32;
            let p = copy_ctrs[cctx].p();
            enc.encode(bit, p);
            copy_ctrs[cctx].observe(bit);
            if bit != 0 {
                let dbit = dir as u32;
                let p = dir_ctrs[dctx].p();
                enc.encode(dbit, p);
                dir_ctrs[dctx].observe(dbit);
                let partial = (mode >= 3) as u32;
                let p = part_ctrs[pctx].p();
                enc.encode(partial, p);
                part_ctrs[pctx].observe(partial);
            }
        }
    }
    enc.finish()
}

#[cfg(feature = "encoder")]
fn encode_region_map_fixed_pair(
    modes: &[u8],
    cols: usize,
    rows: usize,
    mask_a: u8,
    mask_b: u8,
) -> Vec<u8> {
    let mut enc = Encoder::with_capacity(modes.len() / 4 + 16);
    let mut copy_ctrs = [BinCounter::new(); 144];
    let mut dir_ctrs = [BinCounter::new(); 36];
    let mut part_ctrs = [BinCounter::new(); 16];
    let mut choice_ctrs = [BinCounter::new(); 32];
    for ty in 0..rows {
        for tx in 0..cols {
            let i = ty * cols + tx;
            let mode = modes[i];
            let dir = if mode == 0 { 0 } else { region_mode_dir(mode) as usize };
            let (cctx, dctx, pctx) =
                region_partial_ctxs(modes, cols, ty, tx, dir);
            let bit = (mode != 0) as u32;
            let p = copy_ctrs[cctx].p();
            enc.encode(bit, p);
            copy_ctrs[cctx].observe(bit);
            if bit != 0 {
                let dbit = dir as u32;
                let p = dir_ctrs[dctx].p();
                enc.encode(dbit, p);
                dir_ctrs[dctx].observe(dbit);
                let partial = (mode >= 3) as u32;
                let p = part_ctrs[pctx].p();
                enc.encode(partial, p);
                part_ctrs[pctx].observe(partial);
                if partial != 0 {
                    let mask = region_copied_channels(mode, 4);
                    let choice = (mask == mask_b) as u32;
                    let lmask = if tx > 0 && modes[i - 1] >= 3 {
                        region_copied_channels(modes[i - 1], 4)
                    } else {
                        0
                    };
                    let umask = if ty > 0 && modes[i - cols] >= 3 {
                        region_copied_channels(modes[i - cols], 4)
                    } else {
                        0
                    };
                    let qctx = dir
                        | (((tx > 0 && modes[i - 1] >= 3) as usize) << 1)
                        | (((ty > 0 && modes[i - cols] >= 3) as usize) << 2)
                        | (((lmask == mask_b) as usize) << 3)
                        | (((umask == mask_b) as usize) << 4);
                    let p = choice_ctrs[qctx].p();
                    enc.encode(choice, p);
                    choice_ctrs[qctx].observe(choice);
                    let _ = mask_a;
                }
            }
        }
    }
    enc.finish()
}

#[cfg(feature = "encoder")]
fn encode_region_map_fixed_triple(
    modes: &[u8],
    cols: usize,
    rows: usize,
    masks: (u8, u8, u8),
) -> Vec<u8> {
    let mut enc = Encoder::with_capacity(modes.len() / 3 + 16);
    let mut copy_ctrs = [BinCounter::new(); 144];
    let mut dir_ctrs = [BinCounter::new(); 36];
    let mut part_ctrs = [BinCounter::new(); 16];
    let mut is_a_ctrs = [BinCounter::new(); 32];
    let mut is_b_ctrs = [BinCounter::new(); 32];
    for ty in 0..rows {
        for tx in 0..cols {
            let i = ty * cols + tx;
            let mode = modes[i];
            let dir = if mode == 0 { 0 } else { region_mode_dir(mode) as usize };
            let (cctx, dctx, pctx) =
                region_partial_ctxs(modes, cols, ty, tx, dir);
            let bit = (mode != 0) as u32;
            let p = copy_ctrs[cctx].p();
            enc.encode(bit, p);
            copy_ctrs[cctx].observe(bit);
            if bit != 0 {
                let dbit = dir as u32;
                let p = dir_ctrs[dctx].p();
                enc.encode(dbit, p);
                dir_ctrs[dctx].observe(dbit);
                let partial = (mode >= 3) as u32;
                let p = part_ctrs[pctx].p();
                enc.encode(partial, p);
                part_ctrs[pctx].observe(partial);
                if partial != 0 {
                    let mask = region_copied_channels(mode, 4);
                    let qctx = region_palette_ctx(modes, cols, ty, tx, dir, masks);
                    let is_a = (mask == masks.0) as u32;
                    let p = is_a_ctrs[qctx].p();
                    enc.encode(is_a, p);
                    is_a_ctrs[qctx].observe(is_a);
                    if is_a == 0 {
                        let is_b = (mask == masks.1) as u32;
                        let p = is_b_ctrs[qctx].p();
                        enc.encode(is_b, p);
                        is_b_ctrs[qctx].observe(is_b);
                    }
                }
            }
        }
    }
    enc.finish()
}

#[cfg(feature = "encoder")]
fn encode_region_map_fixed_palette(
    modes: &[u8],
    cols: usize,
    rows: usize,
    bits: u8,
) -> Vec<u8> {
    let (palette, k) = region_palette_mask_list(bits);
    let levels = if k <= 2 {
        1usize
    } else if k <= 4 {
        2usize
    } else {
        3usize
    };
    let mut enc = Encoder::with_capacity(modes.len() / 3 + 16);
    let mut copy_ctrs = [BinCounter::new(); 144];
    let mut dir_ctrs = [BinCounter::new(); 36];
    let mut part_ctrs = [BinCounter::new(); 16];
    let mut tree_ctrs = vec![BinCounter::new(); 1024];
    for ty in 0..rows {
        for tx in 0..cols {
            let i = ty * cols + tx;
            let mode = modes[i];
            let dir = if mode == 0 { 0 } else { region_mode_dir(mode) as usize };
            let (cctx, dctx, pctx) =
                region_partial_ctxs(modes, cols, ty, tx, dir);
            let bit = (mode != 0) as u32;
            let p = copy_ctrs[cctx].p();
            enc.encode(bit, p);
            copy_ctrs[cctx].observe(bit);
            if bit != 0 {
                let dbit = dir as u32;
                let p = dir_ctrs[dctx].p();
                enc.encode(dbit, p);
                dir_ctrs[dctx].observe(dbit);
                let partial = (mode >= 3) as u32;
                let p = part_ctrs[pctx].p();
                enc.encode(partial, p);
                part_ctrs[pctx].observe(partial);
                if partial != 0 {
                    let mask = region_copied_channels(mode, 4);
                    let idx = palette[..k]
                        .iter()
                        .position(|&x| x == mask)
                        .unwrap_or(0);
                    let tctx =
                        region_palette_tree_ctx(modes, cols, ty, tx, dir, &palette, k);
                    let base = tctx * 8;
                    let mut node = 1usize;
                    for shift in (0..levels).rev() {
                        let b = ((idx >> shift) & 1) as u32;
                        let p = tree_ctrs[base + node].p();
                        enc.encode(b, p);
                        tree_ctrs[base + node].observe(b);
                        node = node * 2 + b as usize;
                    }
                }
            }
        }
    }
    enc.finish()
}

#[cfg(feature = "encoder")]
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
enum RegionSelectionMapFormat {
    Legacy,
    General,
    Fixed(u8),
    FixedFull(u8),
}

#[cfg(feature = "encoder")]
fn region_selection_map_format(modes: &[u8], channels: usize) -> RegionSelectionMapFormat {
    let mut first = 0u8;
    let mut second = 0u8;
    let mut multi = false;
    let mut has_full = false;
    let mut has_partial = false;
    for &m in modes {
        if m == 0 {
            continue;
        }
        if m < 3 {
            has_full = true;
            continue;
        }
        has_partial = true;
        let cm = region_copied_channels(m, channels);
        if first == 0 {
            first = cm;
        } else if cm != first && second == 0 {
            second = cm;
        } else if cm != first && cm != second {
            multi = true;
        }
    }
    if !has_partial {
        return RegionSelectionMapFormat::Legacy;
    }
    if !multi && first != 0 && first < 0x0f && second == 0 {
        if !has_full {
            return RegionSelectionMapFormat::Fixed(first);
        }
        if first & 1 == 0 {
            return RegionSelectionMapFormat::FixedFull(first);
        }
    }
    RegionSelectionMapFormat::General
}

#[cfg(feature = "encoder")]
fn encode_region_map_selection_fixed(
    modes: &[u8],
    cols: usize,
    rows: usize,
) -> Vec<u8> {
    let mut enc = Encoder::with_capacity(modes.len() / 4 + 16);
    let mut copy_ctrs = [BinCounter::new(); 144];
    let mut dir_ctrs = [BinCounter::new(); 27];
    for ty in 0..rows {
        for tx in 0..cols {
            let i = ty * cols + tx;
            let (cctx, dctx) = region_map_ctxs(modes, cols, ty, tx);
            let bit = (modes[i] != 0) as u32;
            let p = copy_ctrs[cctx].p();
            enc.encode(bit, p);
            copy_ctrs[cctx].observe(bit);
            if bit != 0 {
                let dbit = region_mode_dir(modes[i]) as u32;
                let p = dir_ctrs[dctx].p();
                enc.encode(dbit, p);
                dir_ctrs[dctx].observe(dbit);
            }
        }
    }
    enc.finish()
}

#[cfg(feature = "encoder")]
fn encode_region_map_selection_fixed_full(
    modes: &[u8],
    cols: usize,
    rows: usize,
) -> Vec<u8> {
    let mut enc = Encoder::with_capacity(modes.len() / 4 + 16);
    let mut copy_ctrs = [BinCounter::new(); 144];
    let mut dir_ctrs = [BinCounter::new(); 27];
    let mut part_ctrs = [BinCounter::new(); 8];
    for ty in 0..rows {
        for tx in 0..cols {
            let i = ty * cols + tx;
            let mode = modes[i];
            let (cctx, dctx) = region_map_ctxs(modes, cols, ty, tx);
            let bit = (mode != 0) as u32;
            let p = copy_ctrs[cctx].p();
            enc.encode(bit, p);
            copy_ctrs[cctx].observe(bit);
            if bit != 0 {
                let dir = region_mode_dir(mode) as u32;
                let p = dir_ctrs[dctx].p();
                enc.encode(dir, p);
                dir_ctrs[dctx].observe(dir);
                let left_partial = (tx > 0 && modes[i - 1] >= 3) as usize;
                let up_partial = (ty > 0 && modes[i - cols] >= 3) as usize;
                let pctx = dir as usize | (left_partial << 1) | (up_partial << 2);
                let partial = (mode >= 3) as u32;
                let p = part_ctrs[pctx].p();
                enc.encode(partial, p);
                part_ctrs[pctx].observe(partial);
            }
        }
    }
    enc.finish()
}

#[cfg(feature = "encoder")]
fn encode_region_map_selection_general(
    modes: &[u8],
    cols: usize,
    rows: usize,
) -> Vec<u8> {
    let mut enc = Encoder::with_capacity(modes.len() / 3 + 16);
    let mut copy_ctrs = [BinCounter::new(); 144];
    let mut dir_ctrs = [BinCounter::new(); 27];
    let mut part_ctrs = [BinCounter::new(); 8];
    let mut mask_ctrs = [BinCounter::new(); 4];
    for ty in 0..rows {
        for tx in 0..cols {
            let i = ty * cols + tx;
            let mode = modes[i];
            let (cctx, dctx) = region_map_ctxs(modes, cols, ty, tx);
            let bit = (mode != 0) as u32;
            let p = copy_ctrs[cctx].p();
            enc.encode(bit, p);
            copy_ctrs[cctx].observe(bit);
            if bit != 0 {
                let dir = region_mode_dir(mode) as u32;
                let p = dir_ctrs[dctx].p();
                enc.encode(dir, p);
                dir_ctrs[dctx].observe(dir);
                let left_partial = (tx > 0 && modes[i - 1] >= 3) as usize;
                let up_partial = (ty > 0 && modes[i - cols] >= 3) as usize;
                let pctx = dir as usize | (left_partial << 1) | (up_partial << 2);
                let partial = (mode >= 3) as u32;
                let p = part_ctrs[pctx].p();
                enc.encode(partial, p);
                part_ctrs[pctx].observe(partial);
                if partial != 0 {
                    let mask = region_copied_channels(mode, 4);
                    let q = (mask - 1) as u32;
                    for b in 0..4usize {
                        let vb = (q >> b) & 1;
                        let p = mask_ctrs[b].p();
                        enc.encode(vb, p);
                        mask_ctrs[b].observe(vb);
                    }
                }
            }
        }
    }
    enc.finish()
}

#[cfg(feature = "encoder")]
fn encode_region_map_selection(
    modes: &[u8],
    cols: usize,
    rows: usize,
    format: RegionSelectionMapFormat,
) -> Vec<u8> {
    match format {
        RegionSelectionMapFormat::Legacy => encode_region_map_legacy(modes, cols, rows),
        RegionSelectionMapFormat::General => encode_region_map_selection_general(modes, cols, rows),
        RegionSelectionMapFormat::Fixed(_) => encode_region_map_selection_fixed(modes, cols, rows),
        RegionSelectionMapFormat::FixedFull(_) => {
            encode_region_map_selection_fixed_full(modes, cols, rows)
        }
    }
}

#[cfg(feature = "decoder")]
fn decode_region_map_fixed(
    data: &[u8],
    cols: usize,
    rows: usize,
    mask: u8,
) -> Result<Vec<u8>, String> {
    if mask == 0 || mask >= 0x0f {
        return Err("invalid fixed region channel mask".into());
    }
    let mut dec = Decoder::new(data);
    let mut copy_ctrs = [BinCounter::new(); 144];
    let mut dir_ctrs = [BinCounter::new(); 36];
    let mut modes = vec![0u8; cols * rows];
    for ty in 0..rows {
        for tx in 0..cols {
            let i = ty * cols + tx;
            let (cctx, dctx, _) = region_partial_ctxs(&modes, cols, ty, tx, 0);
            let bit = dec.decode(copy_ctrs[cctx].p());
            copy_ctrs[cctx].observe(bit);
            if bit != 0 {
                let dbit = dec.decode(dir_ctrs[dctx].p());
                dir_ctrs[dctx].observe(dbit);
                let dir = dbit as u8;
                if dir == 0 && ty == 0 {
                    return Err("invalid region copy-up on first tile row".into());
                }
                if dir == 1 && tx == 0 {
                    return Err("invalid region copy-left on first tile column".into());
                }
                modes[i] = region_partial_mode(mask, dir);
            }
        }
    }
    Ok(modes)
}

#[cfg(feature = "decoder")]
fn decode_region_map_fixed_full(
    data: &[u8],
    cols: usize,
    rows: usize,
    mask: u8,
) -> Result<Vec<u8>, String> {
    if mask == 0 || mask >= 0x0f {
        return Err("invalid fixed-full region channel mask".into());
    }
    let mut dec = Decoder::new(data);
    let mut copy_ctrs = [BinCounter::new(); 144];
    let mut dir_ctrs = [BinCounter::new(); 36];
    let mut part_ctrs = [BinCounter::new(); 16];
    let mut modes = vec![0u8; cols * rows];
    for ty in 0..rows {
        for tx in 0..cols {
            let i = ty * cols + tx;
            let (cctx, dctx, _) = region_partial_ctxs(&modes, cols, ty, tx, 0);
            let bit = dec.decode(copy_ctrs[cctx].p());
            copy_ctrs[cctx].observe(bit);
            if bit != 0 {
                let dbit = dec.decode(dir_ctrs[dctx].p());
                dir_ctrs[dctx].observe(dbit);
                let (_, _, pctx) =
                    region_partial_ctxs(&modes, cols, ty, tx, dbit as usize);
                let partial = dec.decode(part_ctrs[pctx].p());
                part_ctrs[pctx].observe(partial);
                let mode = if partial != 0 {
                    region_partial_mode(mask, dbit as u8)
                } else if dbit == 0 {
                    1
                } else {
                    2
                };
                let dir = region_mode_dir(mode);
                if dir == 0 && ty == 0 {
                    return Err("invalid region copy-up on first tile row".into());
                }
                if dir == 1 && tx == 0 {
                    return Err("invalid region copy-left on first tile column".into());
                }
                modes[i] = mode;
            }
        }
    }
    Ok(modes)
}

#[cfg(feature = "decoder")]
fn decode_region_map_fixed_pair(
    data: &[u8],
    cols: usize,
    rows: usize,
    mask_a: u8,
    mask_b: u8,
) -> Result<Vec<u8>, String> {
    if mask_a == 0
        || mask_a >= 0x0f
        || mask_b == 0
        || mask_b >= 0x0f
        || mask_a == mask_b
    {
        return Err("invalid fixed-pair region channel masks".into());
    }
    let mut dec = Decoder::new(data);
    let mut copy_ctrs = [BinCounter::new(); 144];
    let mut dir_ctrs = [BinCounter::new(); 36];
    let mut part_ctrs = [BinCounter::new(); 16];
    let mut choice_ctrs = [BinCounter::new(); 32];
    let mut modes = vec![0u8; cols * rows];
    for ty in 0..rows {
        for tx in 0..cols {
            let i = ty * cols + tx;
            let (cctx, dctx, _) = region_partial_ctxs(&modes, cols, ty, tx, 0);
            let bit = dec.decode(copy_ctrs[cctx].p());
            copy_ctrs[cctx].observe(bit);
            if bit != 0 {
                let dbit = dec.decode(dir_ctrs[dctx].p());
                dir_ctrs[dctx].observe(dbit);
                let (_, _, pctx) =
                    region_partial_ctxs(&modes, cols, ty, tx, dbit as usize);
                let partial = dec.decode(part_ctrs[pctx].p());
                part_ctrs[pctx].observe(partial);
                let mode = if partial != 0 {
                    let lmask = if tx > 0 && modes[i - 1] >= 3 {
                        region_copied_channels(modes[i - 1], 4)
                    } else {
                        0
                    };
                    let umask = if ty > 0 && modes[i - cols] >= 3 {
                        region_copied_channels(modes[i - cols], 4)
                    } else {
                        0
                    };
                    let qctx = dbit as usize
                        | (((tx > 0 && modes[i - 1] >= 3) as usize) << 1)
                        | (((ty > 0 && modes[i - cols] >= 3) as usize) << 2)
                        | (((lmask == mask_b) as usize) << 3)
                        | (((umask == mask_b) as usize) << 4);
                    let choice = dec.decode(choice_ctrs[qctx].p());
                    choice_ctrs[qctx].observe(choice);
                    let mask = if choice != 0 { mask_b } else { mask_a };
                    region_partial_mode(mask, dbit as u8)
                } else if dbit == 0 {
                    1
                } else {
                    2
                };
                let dir = region_mode_dir(mode);
                if dir == 0 && ty == 0 {
                    return Err("invalid region copy-up on first tile row".into());
                }
                if dir == 1 && tx == 0 {
                    return Err("invalid region copy-left on first tile column".into());
                }
                modes[i] = mode;
            }
        }
    }
    Ok(modes)
}

#[cfg(feature = "encoder")]
fn encode_region_map_legacy(modes: &[u8], cols: usize, rows: usize) -> Vec<u8> {
    let mut enc = Encoder::with_capacity(modes.len() / 4 + 16);
    let mut copy_ctrs = [BinCounter::new(); 144];
    let mut dir_ctrs = [BinCounter::new(); 27];
    for ty in 0..rows {
        for tx in 0..cols {
            let i = ty * cols + tx;
            let (cctx, dctx) = region_map_ctxs(modes, cols, ty, tx);
            let bit = (modes[i] != 0) as u32;
            let p = copy_ctrs[cctx].p();
            enc.encode(bit, p);
            copy_ctrs[cctx].observe(bit);
            if bit != 0 {
                let dbit = (modes[i] == 2) as u32;
                let p = dir_ctrs[dctx].p();
                enc.encode(dbit, p);
                dir_ctrs[dctx].observe(dbit);
            }
        }
    }
    enc.finish()
}

#[cfg(feature = "encoder")]
fn encode_region_map_extended(modes: &[u8], cols: usize, rows: usize) -> Vec<u8> {
    let mut enc = Encoder::with_capacity(modes.len() / 3 + 16);
    let mut copy_ctrs = [BinCounter::new(); 144];
    let mut dir_ctrs = [BinCounter::new(); 36];
    let mut part_ctrs = [BinCounter::new(); 16];
    let mut mask_ctrs = [BinCounter::new(); 4];
    for ty in 0..rows {
        for tx in 0..cols {
            let i = ty * cols + tx;
            let mode = modes[i];
            let dir = if mode == 0 { 0 } else { region_mode_dir(mode) as usize };
            let (cctx, dctx, pctx) =
                region_partial_ctxs(modes, cols, ty, tx, dir);
            let bit = (mode != 0) as u32;
            let p = copy_ctrs[cctx].p();
            enc.encode(bit, p);
            copy_ctrs[cctx].observe(bit);
            if bit != 0 {
                let dbit = dir as u32;
                let p = dir_ctrs[dctx].p();
                enc.encode(dbit, p);
                dir_ctrs[dctx].observe(dbit);
                let partial = (mode >= 3) as u32;
                let p = part_ctrs[pctx].p();
                enc.encode(partial, p);
                part_ctrs[pctx].observe(partial);
                if partial != 0 {
                    let mask = region_copied_channels(mode, 4);
                    let q = (mask - 1) as u32;
                    for b in 0..4usize {
                        let vb = (q >> b) & 1;
                        let p = mask_ctrs[b].p();
                        enc.encode(vb, p);
                        mask_ctrs[b].observe(vb);
                    }
                }
            }
        }
    }
    enc.finish()
}

#[cfg(feature = "encoder")]
fn encode_region_map_with_format(
    modes: &[u8],
    cols: usize,
    rows: usize,
    format: RegionMapFormat,
) -> Vec<u8> {
    match format {
        RegionMapFormat::Legacy => encode_region_map_legacy(modes, cols, rows),
        RegionMapFormat::General => encode_region_map_extended(modes, cols, rows),
        RegionMapFormat::Fixed(mask) => {
            let _ = mask;
            encode_region_map_fixed(modes, cols, rows)
        }
        RegionMapFormat::FixedFull(mask) => {
            encode_region_map_fixed_full(modes, cols, rows, mask)
        }
        RegionMapFormat::FixedPair(a, b) => {
            encode_region_map_fixed_pair(modes, cols, rows, a, b)
        }
        RegionMapFormat::FixedTriple(a, b, c) => {
            encode_region_map_fixed_triple(modes, cols, rows, (a, b, c))
        }
        RegionMapFormat::FixedPalette(bits) => {
            encode_region_map_fixed_palette(modes, cols, rows, bits)
        }
    }
}

#[cfg(feature = "decoder")]
fn decode_region_map_fixed_triple(
    data: &[u8],
    cols: usize,
    rows: usize,
    masks: (u8, u8, u8),
) -> Result<Vec<u8>, String> {
    if masks.0 == 0
        || masks.1 == 0
        || masks.2 == 0
        || masks.0 >= 0x0f
        || masks.1 >= 0x0f
        || masks.2 >= 0x0f
        || masks.0 == masks.1
        || masks.0 == masks.2
        || masks.1 == masks.2
    {
        return Err("invalid fixed-triple region channel masks".into());
    }
    let mut dec = Decoder::new(data);
    let mut copy_ctrs = [BinCounter::new(); 144];
    let mut dir_ctrs = [BinCounter::new(); 36];
    let mut part_ctrs = [BinCounter::new(); 16];
    let mut is_a_ctrs = [BinCounter::new(); 32];
    let mut is_b_ctrs = [BinCounter::new(); 32];
    let mut modes = vec![0u8; cols * rows];
    for ty in 0..rows {
        for tx in 0..cols {
            let i = ty * cols + tx;
            let (cctx, dctx, _) = region_partial_ctxs(&modes, cols, ty, tx, 0);
            let bit = dec.decode(copy_ctrs[cctx].p());
            copy_ctrs[cctx].observe(bit);
            if bit != 0 {
                let dbit = dec.decode(dir_ctrs[dctx].p());
                dir_ctrs[dctx].observe(dbit);
                let dir = dbit as usize;
                let (_, _, pctx) =
                    region_partial_ctxs(&modes, cols, ty, tx, dir);
                let partial = dec.decode(part_ctrs[pctx].p());
                part_ctrs[pctx].observe(partial);
                let mode = if partial != 0 {
                    let qctx = region_palette_ctx(&modes, cols, ty, tx, dir, masks);
                    let is_a = dec.decode(is_a_ctrs[qctx].p());
                    is_a_ctrs[qctx].observe(is_a);
                    let mask = if is_a != 0 {
                        masks.0
                    } else {
                        let is_b = dec.decode(is_b_ctrs[qctx].p());
                        is_b_ctrs[qctx].observe(is_b);
                        if is_b != 0 {
                            masks.1
                        } else {
                            masks.2
                        }
                    };
                    region_partial_mode(mask, dbit as u8)
                } else if dbit == 0 {
                    1
                } else {
                    2
                };
                let idir = region_mode_dir(mode);
                if idir == 0 && ty == 0 {
                    return Err("invalid region copy-up on first tile row".into());
                }
                if idir == 1 && tx == 0 {
                    return Err("invalid region copy-left on first tile column".into());
                }
                modes[i] = mode;
            }
        }
    }
    Ok(modes)
}

#[cfg(feature = "decoder")]
fn decode_region_map_fixed_palette(
    data: &[u8],
    cols: usize,
    rows: usize,
    bits: u8,
) -> Result<Vec<u8>, String> {
    let (palette, k) = region_palette_mask_list(bits);
    if k < 2 || bits & !0x7f != 0 {
        return Err("invalid fixed-palette region masks".into());
    }
    let levels = if k <= 2 {
        1usize
    } else if k <= 4 {
        2usize
    } else {
        3usize
    };
    let mut dec = Decoder::new(data);
    let mut copy_ctrs = [BinCounter::new(); 144];
    let mut dir_ctrs = [BinCounter::new(); 36];
    let mut part_ctrs = [BinCounter::new(); 16];
    let mut tree_ctrs = vec![BinCounter::new(); 1024];
    let mut modes = vec![0u8; cols * rows];
    for ty in 0..rows {
        for tx in 0..cols {
            let i = ty * cols + tx;
            let (cctx, dctx, _) = region_partial_ctxs(&modes, cols, ty, tx, 0);
            let bit = dec.decode(copy_ctrs[cctx].p());
            copy_ctrs[cctx].observe(bit);
            if bit != 0 {
                let dbit = dec.decode(dir_ctrs[dctx].p());
                dir_ctrs[dctx].observe(dbit);
                let dir = dbit as usize;
                let (_, _, pctx) =
                    region_partial_ctxs(&modes, cols, ty, tx, dir);
                let partial = dec.decode(part_ctrs[pctx].p());
                part_ctrs[pctx].observe(partial);
                let mode = if partial != 0 {
                    let tctx =
                        region_palette_tree_ctx(&modes, cols, ty, tx, dir, &palette, k);
                    let base = tctx * 8;
                    let mut node = 1usize;
                    let mut idx = 0usize;
                    for _ in 0..levels {
                        let b = dec.decode(tree_ctrs[base + node].p());
                        tree_ctrs[base + node].observe(b);
                        idx = (idx << 1) | b as usize;
                        node = node * 2 + b as usize;
                    }
                    if idx >= k {
                        return Err("invalid region palette index".into());
                    }
                    region_partial_mode(palette[idx], dbit as u8)
                } else if dbit == 0 {
                    1
                } else {
                    2
                };
                let idir = region_mode_dir(mode);
                if idir == 0 && ty == 0 {
                    return Err("invalid region copy-up on first tile row".into());
                }
                if idir == 1 && tx == 0 {
                    return Err("invalid region copy-left on first tile column".into());
                }
                modes[i] = mode;
            }
        }
    }
    Ok(modes)
}

#[cfg(feature = "decoder")]
fn decode_region_map_legacy(
    data: &[u8],
    cols: usize,
    rows: usize,
) -> Result<Vec<u8>, String> {
    let mut dec = Decoder::new(data);
    let mut copy_ctrs = [BinCounter::new(); 144];
    let mut dir_ctrs = [BinCounter::new(); 27];
    let mut modes = vec![0u8; cols * rows];
    for ty in 0..rows {
        for tx in 0..cols {
            let i = ty * cols + tx;
            let (cctx, dctx) = region_map_ctxs(&modes, cols, ty, tx);
            let bit = dec.decode(copy_ctrs[cctx].p());
            copy_ctrs[cctx].observe(bit);
            if bit != 0 {
                let dbit = dec.decode(dir_ctrs[dctx].p());
                dir_ctrs[dctx].observe(dbit);
                let mode = if dbit == 0 { 1 } else { 2 };
                if mode == 1 && ty == 0 {
                    return Err("invalid region copy-up on first tile row".into());
                }
                if mode == 2 && tx == 0 {
                    return Err("invalid region copy-left on first tile column".into());
                }
                modes[i] = mode;
            }
        }
    }
    Ok(modes)
}

#[cfg(feature = "decoder")]
fn decode_region_map_extended(
    data: &[u8],
    cols: usize,
    rows: usize,
) -> Result<Vec<u8>, String> {
    let mut dec = Decoder::new(data);
    let mut copy_ctrs = [BinCounter::new(); 144];
    let mut dir_ctrs = [BinCounter::new(); 36];
    let mut part_ctrs = [BinCounter::new(); 16];
    let mut mask_ctrs = [BinCounter::new(); 4];
    let mut modes = vec![0u8; cols * rows];
    for ty in 0..rows {
        for tx in 0..cols {
            let i = ty * cols + tx;
            let (cctx, dctx, _) = region_partial_ctxs(&modes, cols, ty, tx, 0);
            let bit = dec.decode(copy_ctrs[cctx].p());
            copy_ctrs[cctx].observe(bit);
            if bit != 0 {
                let dbit = dec.decode(dir_ctrs[dctx].p());
                dir_ctrs[dctx].observe(dbit);
                let (_, _, pctx) =
                    region_partial_ctxs(&modes, cols, ty, tx, dbit as usize);
                let partial = dec.decode(part_ctrs[pctx].p());
                part_ctrs[pctx].observe(partial);
                let mode = if partial != 0 {
                    let mut q = 0u32;
                    for b in 0..4usize {
                        let vb = dec.decode(mask_ctrs[b].p());
                        mask_ctrs[b].observe(vb);
                        q |= vb << b;
                    }
                    if q >= 14 {
                        return Err("invalid region partial channel mask".into());
                    }
                    region_partial_mode((q + 1) as u8, dbit as u8)
                } else if dbit == 0 {
                    1
                } else {
                    2
                };
                let dir = region_mode_dir(mode);
                if dir == 0 && ty == 0 {
                    return Err("invalid region copy-up on first tile row".into());
                }
                if dir == 1 && tx == 0 {
                    return Err("invalid region copy-left on first tile column".into());
                }
                modes[i] = mode;
            }
        }
    }
    Ok(modes)
}

#[cfg(feature = "decoder")]
fn decode_region_map_with_format(
    data: &[u8],
    cols: usize,
    rows: usize,
    format: RegionMapFormat,
) -> Result<Vec<u8>, String> {
    match format {
        RegionMapFormat::Legacy => decode_region_map_legacy(data, cols, rows),
        RegionMapFormat::General => decode_region_map_extended(data, cols, rows),
        RegionMapFormat::Fixed(mask) => decode_region_map_fixed(data, cols, rows, mask),
        RegionMapFormat::FixedFull(mask) => {
            decode_region_map_fixed_full(data, cols, rows, mask)
        }
        RegionMapFormat::FixedPair(a, b) => {
            decode_region_map_fixed_pair(data, cols, rows, a, b)
        }
        RegionMapFormat::FixedTriple(a, b, c) => {
            decode_region_map_fixed_triple(data, cols, rows, (a, b, c))
        }
        RegionMapFormat::FixedPalette(bits) => {
            decode_region_map_fixed_palette(data, cols, rows, bits)
        }
    }
}

#[cfg(feature = "encoder")]
fn encode_current_stream(
    img: &ImageData,
    work: &ImageData,
    suggest_ext: &str,
    feature_mask: u32,
    flat_mode: u8,
    color: ColorMode,
    flat_config: FlatConfig,
    orient: u8,
    region_sel: Option<RegionSelection>,
) -> Result<Vec<u8>, String> {
    let crc = crc32_image(img);
    let mut payload = encode_payload(work, feature_mask, flat_mode, color, flat_config, region_sel)?;
    if orient != 0 {
        let mut with_orient = Vec::with_capacity(payload.len() + 1);
        with_orient.push(orient);
        with_orient.extend_from_slice(&payload);
        payload = with_orient;
    }
    let header = Header {
        width: img.width,
        height: img.height,
        channels: img.channels,
        bits: img.bits,
        color,
        crc,
        suggest_ext: suggest_ext.to_string(),
        kind: KIND_FLAT_V2,
        feature_mask,
        flat_mode,
        flat_config,
    };
    let mut out = write_header(&header);
    out.extend_from_slice(&payload);
    Ok(out)
}

#[cfg(feature = "encoder")]
fn encode_payload(
    img: &ImageData,
    feature_mask: u32,
    flat_mode: u8,
    color: ColorMode,
    flat_config: FlatConfig,
    region_sel: Option<RegionSelection>,
) -> Result<Vec<u8>, String> {
    if img.bits != 8 || img.samples.len() != img.expected_samples() {
        return Err("internal error: expected an 8-bit plane".into());
    }
    encode_stream(img, feature_mask, flat_mode, color, flat_config, region_sel)
}

/// Adaptive binary counter for the Worker B route tests. Starts at (1,1),
/// predicts success (bit 1) with floor(4096*yes/(yes+no)) clamped to 1..4095,
/// and halves both counts rounded up whenever their sum reaches 4096.
#[derive(Clone, Copy, Debug)]
struct BinCounter {
    yes: u32,
    no: u32,
    limit: u32,
}

impl BinCounter {
    const fn new() -> Self {
        Self { yes: 1, no: 1, limit: 4096 }
    }

    #[inline]
    fn p(&self) -> u32 {
        let p = (4096u32 * self.yes) / (self.yes + self.no);
        p.clamp(1, 4095)
    }

    #[inline]
    fn observe(&mut self, bit: u32) {
        if bit != 0 {
            self.yes += 1;
        } else {
            self.no += 1;
        }
        if self.yes + self.no >= self.limit {
            self.yes = (self.yes + 1) / 2;
            self.no = (self.no + 1) / 2;
        }
    }
}

#[derive(Clone, Copy, Debug)]
struct ResidualCounters {
    sign: [BinCounter; 2],
    mag1: [BinCounter; 2],
    mag2: [BinCounter; 2],
}

impl ResidualCounters {
    const fn new() -> Self {
        Self {
            sign: [BinCounter::new(); 2],
            mag1: [BinCounter::new(); 2],
            mag2: [BinCounter::new(); 2],
        }
    }
}

struct AlphaRouteState {
    mask: u32,
    r07: [BinCounter; 2],
    r08: [BinCounter; 16],
    r09: [BinCounter; 4],
    r10_eq: [BinCounter; 2],
    residual: ResidualCounters,
}

impl AlphaRouteState {
    fn new(mask: u32) -> Self {
        Self {
            mask,
            r07: [BinCounter::new(); 2],
            r08: [BinCounter::new(); 16],
            r09: [BinCounter::new(); 4],
            r10_eq: [BinCounter::new(); 2],
            residual: ResidualCounters::new(),
        }
    }
}

trait BitIo {
    fn bit(&mut self, p: u32, bit: u32) -> u32;
}

#[cfg(feature = "encoder")]
struct EncIo<'a> {
    enc: &'a mut Encoder,
}

#[cfg(feature = "encoder")]
impl BitIo for EncIo<'_> {
    #[inline]
    fn bit(&mut self, p: u32, bit: u32) -> u32 {
        self.enc.encode(bit, p);
        bit
    }
}

#[cfg(feature = "decoder")]
struct DecIo<'a, 'b> {
    dec: &'a mut Decoder<'b>,
}

#[cfg(feature = "decoder")]
impl BitIo for DecIo<'_, '_> {
    #[inline]
    fn bit(&mut self, p: u32, _bit: u32) -> u32 {
        self.dec.decode(p)
    }
}

#[inline]
fn code_bin<IO: BitIo>(io: &mut IO, counter: &mut BinCounter, actual: Option<bool>) -> bool {
    let p = counter.p();
    let bit = match actual {
        Some(hit) => io.bit(p, hit as u32),
        None => io.bit(p, 0),
    };
    counter.observe(bit);
    bit != 0
}

#[inline]
fn alpha_d(a: u8, b: u8) -> i32 {
    ((a.wrapping_sub(b).wrapping_add(128)) as i32) - 128
}

fn code_alpha_residual<IO: BitIo>(
    io: &mut IO,
    counters: &mut ResidualCounters,
    t: u8,
    actual: Option<u8>,
) -> Result<u8, String> {
    let key = (t == 255) as usize;
    let r = match actual {
        Some(a) => {
            let r = alpha_d(a, t);
            if r == 0 {
                return Err("internal error: zero alpha residual".into());
            }
            Some(r)
        }
        None => None,
    };
    let positive = code_bin(io, &mut counters.sign[key], r.map(|v| v > 0));
    let mag_actual = r.map(|v| v.unsigned_abs());
    let is_one = code_bin(io, &mut counters.mag1[key], mag_actual.map(|m| m == 1));
    let mag = if is_one {
        1u32
    } else {
        let is_two = code_bin(io, &mut counters.mag2[key], mag_actual.map(|m| m == 2));
        if is_two {
            2u32
        } else {
            match mag_actual {
                Some(m) => {
                    if m < 3 || m > 128 || (m == 128 && positive) {
                        return Err("invalid alpha residual magnitude".into());
                    }
                    let q = m - 3;
                    for shift in (0..7u32).rev() {
                        let bit = (q >> shift) & 1;
                        let _ = io.bit(2048, bit);
                    }
                    m
                }
                None => {
                    let mut q = 0u32;
                    for _ in 0..7 {
                        q = (q << 1) | io.bit(2048, 0);
                    }
                    q + 3
                }
            }
        }
    };
    if mag > 128 || (mag == 128 && positive) {
        return Err("invalid alpha residual magnitude".into());
    }
    let r = if positive {
        mag as i32
    } else {
        -(mag as i32)
    };
    Ok(((t as i32 + r).rem_euclid(256)) as u8)
}

/// Test and code one kind-6 alpha byte. Returns the recovered byte when a
/// route fully handled the byte (caller bypasses all eight model bits), or
/// None when ordinary model bits must code it. `actual` is Some(byte) while
/// encoding and None while decoding, keeping both state machines identical.
fn code_alpha_byte<IO: BitIo>(
    io: &mut IO,
    img: &ImageData,
    x: usize,
    y: usize,
    c: usize,
    actual: Option<u8>,
    st: &mut AlphaRouteState,
) -> Result<Option<u8>, String> {
    let mask = st.mask;
    if mask & 1 != 0 {
        // R06: implicit opaque channel; verified all-255 at selection.
        if let Some(a) = actual {
            if a != 255 {
                return Err("implicit opaque alpha with non-opaque sample".into());
            }
        }
        return Ok(Some(255));
    }
    if x == 0 || y == 0 {
        return Ok(None);
    }
    let w = img.width as usize;
    let ch = img.channels as usize;
    let px = (y * w + x) * ch + c;
    let l = img.samples[px - ch] as u8;
    let u = img.samples[px - w * ch] as u8;
    let ul = img.samples[px - w * ch - ch] as u8;
    let ll = if x >= 2 {
        Some(img.samples[px - 2 * ch] as u8)
    } else {
        None
    };

    let r07_on = mask & (1 << 1) != 0;
    let r08_on = mask & (1 << 2) != 0;
    let r09_on = mask & (1 << 3) != 0;
    let r10_on = mask & (1 << 4) != 0;

    if r07_on && l == 255 && l == u && u == ul {
        // R07: opaque plateau test, keyed by LL==255 (false at x<2).
        let key = (ll == Some(255)) as usize;
        let t = 255u8;
        let hit = code_bin(io, &mut st.r07[key], actual.map(|a| a == t));
        if hit {
            return Ok(Some(t));
        }
        if r10_on {
            return Ok(Some(code_alpha_residual(
                io,
                &mut st.residual,
                t,
                actual,
            )?));
        }
        return Ok(None);
    }
    if r08_on && l == u && u == ul && l != 255 {
        // R08: nonopaque plateau continuation.
        let key = ((l >> 5) as usize) * 2
            + ((x >= 2 && ll == Some(l)) as usize);
        let t = l;
        let hit = code_bin(io, &mut st.r08[key], actual.map(|a| a == t));
        if hit {
            return Ok(Some(t));
        }
        if r10_on {
            return Ok(Some(code_alpha_residual(
                io,
                &mut st.residual,
                t,
                actual,
            )?));
        }
        return Ok(None);
    }
    if r09_on && l != u && (ul == l || ul == u) {
        // R09: directional alpha edge.
        let t = if ul == l { u } else { l };
        let key = 2 * ((ul == l) as usize) + ((t == 255) as usize);
        let hit = code_bin(io, &mut st.r09[key], actual.map(|a| a == t));
        if hit {
            return Ok(Some(t));
        }
        if r10_on {
            return Ok(Some(code_alpha_residual(
                io,
                &mut st.residual,
                t,
                actual,
            )?));
        }
        return Ok(None);
    }
    if r10_on {
        // R10: otherwise unclaimed shallow-residual case with T=M.
        let dl = (l as i32 - u as i32).abs();
        let du = (u as i32 - ul as i32).abs();
        if dl.max(du) <= 2 {
            let t = med_predict(l as u32, u as u32, ul as u32) as u8;
            let key = (t == 255) as usize;
            let hit = code_bin(io, &mut st.r10_eq[key], actual.map(|a| a == t));
            if hit {
                return Ok(Some(t));
            }
            return Ok(Some(code_alpha_residual(
                io,
                &mut st.residual,
                t,
                actual,
            )?));
        }
    }
    Ok(None)
}

#[inline(always)]
#[cfg(feature = "encoder")]
fn encode_rgb_flat_stream<const SMALL: bool, const EXT: bool, const DEFAULT_SCHED: bool, const GFIRST: bool, const LGFX: bool, const S2: bool>(
    img: &ImageData,
    model: &mut Model::<N_MODELS_V11, N_PRED_EXPERTS_V14, N_INPUTS_V14>,
    enc: &mut Encoder,
    w: usize,
    h: usize,
) -> Result<(), String> {
    let need = w.saturating_mul(h).saturating_mul(3);
    if img.samples.len() < need {
        return Err("image sample buffer is too short".into());
    }
    let samples = img.samples.as_ptr();
    macro_rules! encode_px {
        ($y:expr, $x:expr, $px:expr, $interior:expr, $feat:expr) => {{
            let x = $x;
            let y = $y;
            let px = $px;
            let byte = unsafe { *samples.add(px) as u8 };
            model.start_byte_flat_full_c_flags::<0, SMALL, EXT, GFIRST, LGFX, S2>(
                img, x, y, $interior, $feat,
            );
            model.encode_flat_full_byte_fast::<SMALL, EXT, false, DEFAULT_SCHED>(enc, byte);
            model.end_byte_fast::<SMALL, EXT, 0>(byte, x);
            let byte = unsafe { *samples.add(px + 1) as u8 };
            model.start_byte_flat_full_c_flags::<1, SMALL, EXT, GFIRST, LGFX, S2>(
                img, x, y, $interior, $feat,
            );
            // The small profile spends its mixer lanes on five residual
            // maps and omits the extra context lane.
            if SMALL {
                model.encode_flat_full_byte_fast::<true, EXT, false, DEFAULT_SCHED>(enc, byte);
            } else {
                model.encode_flat_full_byte_fast::<false, EXT, true, DEFAULT_SCHED>(enc, byte);
            }
            model.end_byte_fast::<SMALL, EXT, 1>(byte, x);
            let byte = unsafe { *samples.add(px + 2) as u8 };
            model.start_byte_flat_full_c_flags::<2, SMALL, EXT, GFIRST, LGFX, S2>(
                img, x, y, $interior, $feat,
            );
            // The small profile spends its mixer lanes on five residual
            // maps and omits the extra context lane.
            if SMALL {
                model.encode_flat_full_byte_fast::<true, EXT, false, DEFAULT_SCHED>(enc, byte);
            } else {
                model.encode_flat_full_byte_fast::<false, EXT, true, DEFAULT_SCHED>(enc, byte);
            }
            model.end_byte_fast::<SMALL, EXT, 2>(byte, x);
        }};
    }
    if img.bits <= 8 && w >= 15 && h >= 5 {
        for y in 0..h {
            let row_off = y * w * 3;
            if y < 4 {
                for x in 0..w {
                    encode_px!(y, x, row_off + x * 3, false, false);
                }
            } else {
                for x in 0..5 {
                    encode_px!(y, x, row_off + x * 3, false, false);
                }
                if SMALL {
                    for x in 5..w - 2 {
                        encode_px!(y, x, row_off + x * 3, true, true);
                    }
                } else {
                    for x in 5..w - 9 {
                        encode_px!(y, x, row_off + x * 3, true, true);
                    }
                    for x in w - 9..w - 2 {
                        encode_px!(y, x, row_off + x * 3, true, false);
                    }
                }
                for x in w - 2..w {
                    encode_px!(y, x, row_off + x * 3, false, false);
                }
            }
        }
    } else {
        for y in 0..h {
            let row_off = y * w * 3;
            let row_interior = img.bits <= 8 && y >= 4;
            for x in 0..w {
                let interior = row_interior && x >= 5 && x + 2 < w;
                let feat = SMALL || (interior && x + 9 < w);
                let feat = feat && interior;
                encode_px!(y, x, row_off + x * 3, interior, feat);
            }
        }
    }
    Ok(())
}

#[cfg(feature = "encoder")]
#[inline(never)]
fn encode_rgb_region_stream<const SMALL: bool, const EXT: bool, const DEFAULT_SCHED: bool, const GFIRST: bool, const LGFX: bool, const S2: bool>(
    img: &ImageData,
    model: &mut Model::<N_MODELS_V11, N_PRED_EXPERTS_V14, N_INPUTS_V14>,
    enc: &mut Encoder,
    w: usize,
    h: usize,
    modes: &[u8],
    phase: (usize, usize),
) -> Result<(), String> {
    let need = w.saturating_mul(h).saturating_mul(3);
    if img.samples.len() < need {
        return Err("image sample buffer is too short".into());
    }
    let samples = img.samples.as_ptr();
    let (ox, oy) = phase;
    let (cols, rows) = region_dims(w, h, ox, oy);
    macro_rules! enc_chan {
        ($y:expr, $x:expr, $px:expr, $interior:expr, $feat:expr, $c:literal) => {{
            let x = $x;
            let y = $y;
            let px = $px;
            let byte = unsafe { *samples.add(px) as u8 };
            model.start_byte_flat_full_c_flags::<$c, SMALL, EXT, GFIRST, LGFX, S2>(
                img, x, y, $interior, $feat,
            );
            if SMALL {
                model.encode_flat_full_byte_fast::<true, EXT, false, DEFAULT_SCHED>(enc, byte);
            } else if $c == 0 {
                model.encode_flat_full_byte_fast::<false, EXT, false, DEFAULT_SCHED>(enc, byte);
            } else {
                model.encode_flat_full_byte_fast::<false, EXT, true, DEFAULT_SCHED>(enc, byte);
            }
            model.end_byte_fast::<SMALL, EXT, $c>(byte, x);
        }};
    }
    for y in 0..h {
        let Some(first_x) = first_region_model_x(modes, cols, rows, ox, oy, w, y) else {
            continue;
        };
        if first_x != 0 {
            model.begin_region_row(y);
        }
        let row_off = y * w * 3;
        let row_interior = img.bits <= 8 && y >= 4;
        #[cfg(any(target_arch = "x86_64", target_arch = "aarch64"))]
        {
            let grid_y =
                rows != 0 && cols != 0 && y >= oy && y < oy + rows * REGION_TILE;
            let grid_end = ox + cols * REGION_TILE;
            let ty = if grid_y { (y - oy) / REGION_TILE } else { 0 };
            #[cfg(target_arch = "aarch64")]
            let mut x = first_x;
            #[cfg(not(target_arch = "aarch64"))]
            let mut x = 0usize;
            while x < w {
                let (mode, x_end) = if !grid_y {
                    (0u8, w)
                } else if x < ox {
                    (0u8, ox)
                } else if x >= grid_end {
                    (0u8, w)
                } else {
                    let tx = (x - ox) / REGION_TILE;
                    (modes[ty * cols + tx], ox + (tx + 1) * REGION_TILE)
                };
                if mode == 0 {
                    for x in x..x_end {
                        let interior = row_interior && x >= 5 && x + 2 < w;
                        let feat = interior && (SMALL || x + 9 < w);
                        let px = row_off + x * 3;
                        enc_chan!(y, x, px, interior, feat, 0);
                        enc_chan!(y, x, px + 1, interior, feat, 1);
                        enc_chan!(y, x, px + 2, interior, feat, 2);
                    }
                }
                x = x_end;
            }
        }
        #[cfg(not(any(target_arch = "x86_64", target_arch = "aarch64")))]
        for x in 0..w {
            if region_mode_at(modes, cols, rows, ox, oy, x, y) != 0 {
                continue;
            }
            let interior = row_interior && x >= 5 && x + 2 < w;
            let feat = interior && (SMALL || x + 9 < w);
            let px = row_off + x * 3;
            enc_chan!(y, x, px, interior, feat, 0);
            enc_chan!(y, x, px + 1, interior, feat, 1);
            enc_chan!(y, x, px + 2, interior, feat, 2);
        }
    }
    Ok(())
}

#[cfg(feature = "encoder")]
fn encode_stream(
    img: &ImageData,
    feature_mask: u32,
    _flat_mode: u8,
    color: ColorMode,
    flat_config: FlatConfig,
    region_sel: Option<RegionSelection>,
) -> Result<Vec<u8>, String> {
    let mut model = Model::<N_MODELS_V11, N_PRED_EXPERTS_V14, N_INPUTS_V14>::new_with_config(
        img.samples.len(),
        flat_config,
    );
    model.configure_layout(img.width as usize, img.channels as usize, false);
    model.set_tile14_region(feature_mask & REGION_COPY_FEATURE != 0);
    model.set_tile14_fine_activity(matches!(color, ColorMode::RawBGR | ColorMode::Diff));
    let (w, h, ch) = (
        img.width as usize,
        img.height as usize,
        img.channels as usize,
    );
    let coded_sample_count = w.saturating_mul(h).saturating_mul(ch);
    let capacity = (coded_sample_count / 2 + 16).max(64);
    let mut enc = Encoder::with_capacity(capacity);
    let mut alpha = if feature_mask & ALPHA_FEATURES_IMPLEMENTED != 0 {
        Some(AlphaRouteState::new(feature_mask))
    } else {
        None
    };
    let region = feature_mask & REGION_COPY_FEATURE != 0;
    let (rox, roy, pre_modes, pre_map) = match region_sel {
        Some(sel) if region => (
            sel.phase.0,
            sel.phase.1,
            Some(sel.modes),
            Some(sel.map),
        ),
        _ => (0, 0, None, None),
    };
    let (rcols, rrows) = region_dims(w, h, rox, roy);
    let modes = if region {
        Some(pre_modes.unwrap_or_else(|| {
            build_region_copy_map(
                img,
                rox,
                roy,
                feature_mask & ALPHA_FEATURES_IMPLEMENTED,
                3,
                None,
            )
        }))
    } else {
        None
    };
    if ch == 3 {
        let def = model.schedule_is_default();
        let gfirst = matches!(color, ColorMode::Diff | ColorMode::DiffGFirst | ColorMode::MixGR | ColorMode::DiffRCenter | ColorMode::DiffGFlipB);
        let lgfx = matches!(color, ColorMode::DiffGFlipB | ColorMode::DiffGFirst | ColorMode::DiffRCenter);
        let s2 = gfirst || matches!(color, ColorMode::RawBGR | ColorMode::MixBGR);
        if let Some(modes) = modes.as_deref() {
            if model.is_small28() {
                if def {
                    if gfirst {
                        encode_rgb_region_stream::<true, false, true, true, false, false>(
                            img, &mut model, &mut enc, w, h, modes, (rox, roy),
                        )?;
                    } else {
                        encode_rgb_region_stream::<true, false, true, false, false, false>(
                            img, &mut model, &mut enc, w, h, modes, (rox, roy),
                        )?;
                    }
                } else if gfirst {
                    encode_rgb_region_stream::<true, false, false, true, false, false>(
                        img, &mut model, &mut enc, w, h, modes, (rox, roy),
                    )?;
                } else {
                    encode_rgb_region_stream::<true, false, false, false, false, false>(
                        img, &mut model, &mut enc, w, h, modes, (rox, roy),
                    )?;
                }
            } else if def {
                if gfirst {
                    if lgfx {
                        encode_rgb_region_stream::<false, true, true, true, true, true>(
                            img, &mut model, &mut enc, w, h, modes, (rox, roy),
                        )?;
                    } else {
                        encode_rgb_region_stream::<false, true, true, true, false, true>(
                            img, &mut model, &mut enc, w, h, modes, (rox, roy),
                        )?;
                    }
                } else if s2 {
                    encode_rgb_region_stream::<false, true, true, false, false, true>(
                        img, &mut model, &mut enc, w, h, modes, (rox, roy),
                    )?;
                } else {
                    encode_rgb_region_stream::<false, true, true, false, false, false>(
                        img, &mut model, &mut enc, w, h, modes, (rox, roy),
                    )?;
                }
            } else if gfirst {
                if lgfx {
                    encode_rgb_region_stream::<false, true, false, true, true, true>(
                        img, &mut model, &mut enc, w, h, modes, (rox, roy),
                    )?;
                } else {
                    encode_rgb_region_stream::<false, true, false, true, false, true>(
                        img, &mut model, &mut enc, w, h, modes, (rox, roy),
                    )?;
                }
            } else if s2 {
                encode_rgb_region_stream::<false, true, false, false, false, true>(
                    img, &mut model, &mut enc, w, h, modes, (rox, roy),
                )?;
            } else {
                encode_rgb_region_stream::<false, true, false, false, false, false>(
                    img, &mut model, &mut enc, w, h, modes, (rox, roy),
                )?;
            }
        } else if model.is_small28() {
            if def {
                if gfirst {
                    encode_rgb_flat_stream::<true, false, true, true, false, false>(img, &mut model, &mut enc, w, h)?;
                } else {
                    encode_rgb_flat_stream::<true, false, true, false, false, false>(img, &mut model, &mut enc, w, h)?;
                }
            } else if gfirst {
                encode_rgb_flat_stream::<true, false, false, true, false, false>(img, &mut model, &mut enc, w, h)?;
            } else {
                encode_rgb_flat_stream::<true, false, false, false, false, false>(img, &mut model, &mut enc, w, h)?;
            }
        } else if def {
            if gfirst {
                if lgfx {
                    encode_rgb_flat_stream::<false, true, true, true, true, true>(img, &mut model, &mut enc, w, h)?;
                } else {
                    encode_rgb_flat_stream::<false, true, true, true, false, true>(img, &mut model, &mut enc, w, h)?;
                }
            } else if s2 {
                encode_rgb_flat_stream::<false, true, true, false, false, true>(img, &mut model, &mut enc, w, h)?;
            } else {
                encode_rgb_flat_stream::<false, true, true, false, false, false>(img, &mut model, &mut enc, w, h)?;
            }
        } else if gfirst {
            if lgfx {
                encode_rgb_flat_stream::<false, true, false, true, true, true>(img, &mut model, &mut enc, w, h)?;
            } else {
                encode_rgb_flat_stream::<false, true, false, true, false, true>(img, &mut model, &mut enc, w, h)?;
            }
        } else if s2 {
            encode_rgb_flat_stream::<false, true, false, false, false, true>(img, &mut model, &mut enc, w, h)?;
        } else {
            encode_rgb_flat_stream::<false, true, false, false, false, false>(img, &mut model, &mut enc, w, h)?;
        }
    } else if ch == 4 {
        if let Some(modes) = modes.as_deref() {
            encode_rgba_region_stream(
                img,
                &mut model,
                &mut enc,
                alpha,
                w,
                h,
                modes,
                (rox, roy),
            )?;
        } else {
            encode_non_rgb_stream(img, &mut model, &mut enc, alpha)?;
        }
    } else {
        encode_non_rgb_stream(img, &mut model, &mut enc, alpha)?;
    }
    let coded = enc.finish();
    if let Some(modes) = modes.as_deref() {
        let format = if ch == 4 {
            region_map_format(modes, ch)
        } else {
            RegionMapFormat::Legacy
        };
        let map = pre_map.unwrap_or_else(|| {
            encode_region_map_with_format(modes, rcols, rrows, format)
        });
        let mut out = Vec::with_capacity(coded.len() + map.len() + 10);
        let phase_code = (rox as u8) | ((roy as u8) << 4);
        let mut palette_bits = None;
        let extended_code = match format {
            RegionMapFormat::Legacy => None,
            RegionMapFormat::General => Some(0u8),
            RegionMapFormat::Fixed(mask) => Some(mask),
            RegionMapFormat::FixedFull(mask) => Some(15 + mask),
            RegionMapFormat::FixedPair(a, b) => {
                let idx = region_pair_index(a, b).unwrap_or(0);
                if idx < 15 {
                    Some(32 + idx)
                } else {
                    Some(49 + (idx - 15))
                }
            }
            RegionMapFormat::FixedTriple(_, _, _) => Some(48),
            RegionMapFormat::FixedPalette(bits) => {
                palette_bits = Some(bits);
                Some(55)
            }
        };
        if let Some(code) = extended_code {
            out.push(0);
            if rox == 0 && roy == 0 {
                out.push(0x80 | code);
            } else {
                out.push(0xC0 | code);
                out.push(phase_code);
            }
            if let Some(bits) = palette_bits {
                out.push(bits);
            }
        } else if rox != 0 || roy != 0 {
            if phase_code & 0x80 == 0 {
                out.push(0);
                out.push(phase_code);
            } else {
                out.push(0);
                out.push(0xC0 | 63);
                out.push(phase_code);
            }
        }
        let mut v = map.len() as u32;
        loop {
            let mut b = (v & 0x7f) as u8;
            v >>= 7;
            if v != 0 {
                b |= 0x80;
            }
            out.push(b);
            if v == 0 {
                break;
            }
        }
        out.extend_from_slice(&map);
        out.extend_from_slice(&coded);
        return Ok(out);
    }
    Ok(coded)
}

#[inline(never)]
#[cfg(feature = "encoder")]
fn encode_rgba_region_stream(
    img: &ImageData,
    model: &mut Model::<N_MODELS_V11, N_PRED_EXPERTS_V14, N_INPUTS_V14>,
    enc: &mut Encoder,
    mut alpha: Option<AlphaRouteState>,
    w: usize,
    h: usize,
    modes: &[u8],
    phase: (usize, usize),
) -> Result<(), String> {
    let ch = img.channels as usize;
    let full_mask = ((1u16 << ch) - 1) as u8;
    let samples = img.samples.as_ptr();
    let (ox, oy) = phase;
    let (cols, rows) = region_dims(w, h, ox, oy);
    let partial_rgb = region_has_partial_rgb(modes, ch);
    for y in 0..h {
        let Some((first_x, first_c)) =
            first_region_model_byte(modes, cols, rows, ox, oy, w, y, ch)
        else {
            continue;
        };
        if first_x != 0 || first_c != 0 {
            model.begin_region_row(y);
        }
        let row_base = y * w * ch;
        #[cfg(any(target_arch = "x86_64", target_arch = "aarch64"))]
        {
            let grid_y =
                rows != 0 && cols != 0 && y >= oy && y < oy + rows * REGION_TILE;
            let grid_end = ox + cols * REGION_TILE;
            let ty = if grid_y { (y - oy) / REGION_TILE } else { 0 };
            #[cfg(target_arch = "aarch64")]
            let mut x = first_x;
            #[cfg(not(target_arch = "aarch64"))]
            let mut x = 0usize;
            while x < w {
                let (mode, x_end) = if !grid_y {
                    (0u8, w)
                } else if x < ox {
                    (0u8, ox)
                } else if x >= grid_end {
                    (0u8, w)
                } else {
                    let tx = (x - ox) / REGION_TILE;
                    (modes[ty * cols + tx], ox + (tx + 1) * REGION_TILE)
                };
                let mask = region_copied_channels(mode, ch);
                if mask != full_mask {
                    for x in x..x_end {
                        let px = row_base + x * ch;
                        for c in 0..ch {
                            if mask & (1 << c) != 0 {
                                continue;
                            }
                            let byte = unsafe { *samples.add(px + c) as u8 };
                            if partial_rgb && (c == 1 || c == 2) {
                                model.start_byte_partial_channel(img, x, y, c, 0);
                            } else {
                                model.start_byte(img, x, y, c, 0);
                            }
                            if c == 0 {
                                model.set_flat_route(0, 0);
                            }
                            let handled = if c == 3 {
                                if let Some(st) = alpha.as_mut() {
                                    let mut io = EncIo { enc };
                                    code_alpha_byte(&mut io, img, x, y, c, Some(byte), st)?
                                } else {
                                    None
                                }
                            } else {
                                None
                            };
                            if let Some(rec) = handled {
                                if rec != byte {
                                    return Err("internal error: shortcut mismatch".into());
                                }
                                model.bypass_byte(rec);
                            } else {
                                #[cfg(any(target_arch = "aarch64", target_arch = "x86_64"))]
                                model.encode_generic_byte(enc, byte);

                                #[cfg(not(any(target_arch = "aarch64", target_arch = "x86_64")))]
                                for k in 0..8 {
                                    let bit = ((byte >> (7 - k)) & 1) as u32;
                                    let p = model.predict() as u32;
                                    enc.encode(bit, p);
                                    model.update(bit);
                                }
                            }
                            model.end_byte(byte);
                        }
                    }
                }
                x = x_end;
            }
        }
        #[cfg(not(any(target_arch = "x86_64", target_arch = "aarch64")))]
        for x in 0..w {
            let mode = region_mode_at(modes, cols, rows, ox, oy, x, y);
            let mask = region_copied_channels(mode, ch);
            if mask == full_mask {
                continue;
            }
            let px = row_base + x * ch;
            for c in 0..ch {
                if mask & (1 << c) != 0 {
                    continue;
                }
                let byte = unsafe { *samples.add(px + c) as u8 };
                if partial_rgb && (c == 1 || c == 2) {
                    model.start_byte_partial_channel(img, x, y, c, 0);
                } else {
                    model.start_byte(img, x, y, c, 0);
                }
                if c == 0 {
                    model.set_flat_route(0, 0);
                }
                let handled = if c == 3 {
                    if let Some(st) = alpha.as_mut() {
                        let mut io = EncIo { enc };
                        code_alpha_byte(&mut io, img, x, y, c, Some(byte), st)?
                    } else {
                        None
                    }
                } else {
                    None
                };
                if let Some(rec) = handled {
                    if rec != byte {
                        return Err("internal error: shortcut mismatch".into());
                    }
                    model.bypass_byte(rec);
                } else {
                    #[cfg(any(target_arch = "aarch64", target_arch = "x86_64"))]
                    model.encode_generic_byte(enc, byte);

                    #[cfg(not(any(target_arch = "aarch64", target_arch = "x86_64")))]
                    for k in 0..8 {
                        let bit = ((byte >> (7 - k)) & 1) as u32;
                        let p = model.predict() as u32;
                        enc.encode(bit, p);
                        model.update(bit);
                    }
                }
                model.end_byte(byte);
            }
        }
    }
    Ok(())
}

#[inline(never)]
#[cfg(feature = "encoder")]
fn encode_non_rgb_stream(
    img: &ImageData,
    model: &mut Model::<N_MODELS_V11, N_PRED_EXPERTS_V14, N_INPUTS_V14>,
    enc: &mut Encoder,
    mut alpha: Option<AlphaRouteState>,
) -> Result<(), String> {
    let w = img.width as usize;
    let h = img.height as usize;
    let ch = img.channels as usize;
    let mut idx = 0usize;
    for y in 0..h {
        for x in 0..w {
            for c in 0..ch {
                let byte = img.samples[idx] as u8;
                idx += 1;
                model.start_byte(img, x, y, c, 0);
                if c == 0 {
                    model.set_flat_route(0, 0);
                }
                let handled = if c == 3 {
                    if let Some(st) = alpha.as_mut() {
                        let mut io = EncIo { enc };
                        code_alpha_byte(&mut io, img, x, y, c, Some(byte), st)?
                    } else {
                        None
                    }
                } else {
                    None
                };
                if let Some(rec) = handled {
                    if rec != byte {
                        return Err("internal error: shortcut mismatch".into());
                    }
                    model.bypass_byte(rec);
                } else {
                    #[cfg(any(target_arch = "aarch64", target_arch = "x86_64"))]
                    model.encode_generic_byte(enc, byte);

                    #[cfg(not(any(target_arch = "aarch64", target_arch = "x86_64")))]
                    for k in 0..8 {
                        let bit = ((byte >> (7 - k)) & 1) as u32;
                        let p = model.predict() as u32;
                        enc.encode(bit, p);
                        model.update(bit);
                    }
                }
                model.end_byte(byte);
            }
        }
    }
    Ok(())
}

/// Decode a `.paq` container back to raw pixels. The model configuration is
/// read from the file header, so decoding only needs the file itself.
#[cfg(feature = "decoder")]
pub fn decode(data: &[u8]) -> Result<(ImageData, Header), String> {
    let (header, off) = parse_header(data)?;
    let payload = &data[off..];
    let (w, h, ch) = (
        header.width as usize,
        header.height as usize,
        header.channels as usize,
    );
    let total_samples = w
        .checked_mul(h)
        .and_then(|n| n.checked_mul(ch))
        .ok_or("image dimensions overflow")?;
    if total_samples > MAX_SAMPLES {
        return Err("image is too large to decode".into());
    }
    let mut payload = payload;
    let mut orient = false;
    let (decode_w, decode_h) = if header.kind == KIND_FLAT_V2
        && header.feature_mask & FLAT_ORIENT_FEATURE != 0
    {
        if payload.is_empty() {
            return Err("missing orientation code".into());
        }
        if payload[0] != 1 {
            return Err(format!("unsupported orientation code {}", payload[0]));
        }
        payload = &payload[1..];
        orient = true;
        (header.height, header.width)
    } else {
        (header.width, header.height)
    };
    let samples: Vec<u16> = if header.kind <= 5 {
        decode_structural(
            header.width,
            header.height,
            header.channels,
            header.kind,
            header.feature_mask,
            payload,
        )?
    } else {
        decode_payload(
            decode_w,
            decode_h,
            header.channels,
            payload,
            header.feature_mask,
            header.flat_mode,
            header.color,
            header.flat_config,
        )?
    };
    let mut img = ImageData {
        width: decode_w,
        height: decode_h,
        channels: header.channels,
        bits: header.bits,
        samples,
    };
    match header.color {
        ColorMode::None => {}
        color => color_inverse(&mut img, color),
    }
    if orient {
        img = transpose_image(&img);
    }
    let got = crc32_image(&img);
    if got != header.crc {
        return Err(format!(
            "checksum mismatch: expected {:08x}, got {:08x} (corrupt file?)",
            header.crc, got
        ));
    }
    Ok((img, header))
}

#[cfg(feature = "decoder")]
fn decode_payload(
    width: u32,
    height: u32,
    channels: u8,
    payload: &[u8],
    feature_mask: u32,
    flat_mode: u8,
    color: ColorMode,
    flat_config: FlatConfig,
) -> Result<Vec<u16>, String> {
    let total = (width as usize)
        .checked_mul(height as usize)
        .and_then(|n| n.checked_mul(channels as usize))
        .ok_or("image dimensions overflow")?;
    let mut img = ImageData {
        width,
        height,
        channels,
        bits: 8,
        samples: vec![0u16; total],
    };
    decode_stream(&mut img, payload, feature_mask, flat_mode, color, flat_config)?;
    Ok(img.samples)
}

#[inline(always)]
#[cfg(feature = "decoder")]
fn decode_rgb_flat_stream<const SMALL: bool, const EXT: bool, const DEFAULT_SCHED: bool, const GFIRST: bool, const LGFX: bool, const S2: bool>(
    img: &mut ImageData,
    model: &mut Model::<N_MODELS_V11, N_PRED_EXPERTS_V14, N_INPUTS_V14>,
    dec: &mut Decoder,
) -> Result<(), String> {
    let w = img.width as usize;
    let h = img.height as usize;
    let need = w.saturating_mul(h).saturating_mul(3);
    if img.samples.len() < need {
        return Err("image sample buffer is too short".into());
    }
    let samples = img.samples.as_mut_ptr();
    macro_rules! decode_px {
        ($y:expr, $x:expr, $px:expr, $interior:expr, $feat:expr) => {{
            let x = $x;
            let y = $y;
            let px = $px;
            model.start_byte_flat_full_c_flags::<0, SMALL, EXT, GFIRST, LGFX, S2>(
                img, x, y, $interior, $feat,
            );
            let byte = model.decode_flat_full_byte_outlined::<SMALL, EXT, false, DEFAULT_SCHED>(dec);
            model.end_byte_fast::<SMALL, EXT, 0>(byte, x);
            unsafe {
                *samples.add(px) = byte as u16;
            }
            model.start_byte_flat_full_c_flags::<1, SMALL, EXT, GFIRST, LGFX, S2>(
                img, x, y, $interior, $feat,
            );
            // Mirrors the encoder's small-profile lane layout.
            let byte = if SMALL {
                model.decode_flat_full_byte_outlined::<true, EXT, false, DEFAULT_SCHED>(dec)
            } else {
                model.decode_flat_full_byte_outlined::<false, EXT, true, DEFAULT_SCHED>(dec)
            };
            model.end_byte_fast::<SMALL, EXT, 1>(byte, x);
            unsafe {
                *samples.add(px + 1) = byte as u16;
            }
            model.start_byte_flat_full_c_flags::<2, SMALL, EXT, GFIRST, LGFX, S2>(
                img, x, y, $interior, $feat,
            );
            // Mirrors the encoder's small-profile lane layout.
            let byte = if SMALL {
                model.decode_flat_full_byte_outlined::<true, EXT, false, DEFAULT_SCHED>(dec)
            } else {
                model.decode_flat_full_byte_outlined::<false, EXT, true, DEFAULT_SCHED>(dec)
            };
            model.end_byte_fast::<SMALL, EXT, 2>(byte, x);
            unsafe {
                *samples.add(px + 2) = byte as u16;
            }
        }};
    }
    if img.bits <= 8 && w >= 15 && h >= 5 {
        for y in 0..h {
            let row_off = y * w * 3;
            if y < 4 {
                for x in 0..w {
                    decode_px!(y, x, row_off + x * 3, false, false);
                }
            } else {
                for x in 0..5 {
                    decode_px!(y, x, row_off + x * 3, false, false);
                }
                if SMALL {
                    for x in 5..w - 2 {
                        decode_px!(y, x, row_off + x * 3, true, true);
                    }
                } else {
                    for x in 5..w - 9 {
                        decode_px!(y, x, row_off + x * 3, true, true);
                    }
                    for x in w - 9..w - 2 {
                        decode_px!(y, x, row_off + x * 3, true, false);
                    }
                }
                for x in w - 2..w {
                    decode_px!(y, x, row_off + x * 3, false, false);
                }
            }
        }
    } else {
        for y in 0..h {
            let row_off = y * w * 3;
            let row_interior = img.bits <= 8 && y >= 4;
            for x in 0..w {
                let interior = row_interior && x >= 5 && x + 2 < w;
                let feat = (SMALL || x + 9 < w) && interior;
                decode_px!(y, x, row_off + x * 3, interior, feat);
            }
        }
    }
    Ok(())
}

#[inline(never)]
#[cfg(feature = "decoder")]
fn decode_rgb_flat_small_stream<const DEFAULT_SCHED: bool, const GFIRST: bool>(
    img: &mut ImageData,
    model: &mut Model::<N_MODELS_V11, N_PRED_EXPERTS_V14, N_INPUTS_V14>,
    dec: &mut Decoder,
) -> Result<(), String> {
    decode_rgb_flat_stream::<true, false, DEFAULT_SCHED, GFIRST, false, false>(img, model, dec)
}

#[cfg(feature = "decoder")]
#[inline(never)]
fn decode_rgb_region_stream<const SMALL: bool, const EXT: bool, const DEFAULT_SCHED: bool, const GFIRST: bool, const LGFX: bool, const S2: bool>(
    img: &mut ImageData,
    model: &mut Model::<N_MODELS_V11, N_PRED_EXPERTS_V14, N_INPUTS_V14>,
    dec: &mut Decoder,
    w: usize,
    h: usize,
    modes: &[u8],
    phase: (usize, usize),
) -> Result<(), String> {
    let need = w.saturating_mul(h).saturating_mul(3);
    if img.samples.len() < need {
        return Err("image sample buffer is too short".into());
    }
    let samples = img.samples.as_mut_ptr();
    let (ox, oy) = phase;
    let (cols, rows) = region_dims(w, h, ox, oy);
    macro_rules! dec_chan {
        ($y:expr, $x:expr, $px:expr, $interior:expr, $feat:expr, $c:literal) => {{
            let x = $x;
            let y = $y;
            let px = $px;
            model.start_byte_flat_full_c_flags::<$c, SMALL, EXT, GFIRST, LGFX, S2>(
                img, x, y, $interior, $feat,
            );
            let byte = if SMALL {
                model.decode_flat_full_byte_outlined::<true, EXT, false, DEFAULT_SCHED>(dec)
            } else if $c == 0 {
                model.decode_flat_full_byte_outlined::<false, EXT, false, DEFAULT_SCHED>(dec)
            } else {
                model.decode_flat_full_byte_outlined::<false, EXT, true, DEFAULT_SCHED>(dec)
            };
            model.end_byte_fast::<SMALL, EXT, $c>(byte, x);
            unsafe {
                *samples.add(px) = byte as u16;
            }
        }};
    }
    for y in 0..h {
        let first_x = first_region_model_x(modes, cols, rows, ox, oy, w, y);
        if let Some(first_x) = first_x {
            if first_x != 0 {
                model.begin_region_row(y);
            }
        }
        let row_off = y * w * 3;
        let row_interior = img.bits <= 8 && y >= 4;
        let grid_y = rows != 0 && cols != 0 && y >= oy && y < oy + rows * REGION_TILE;
        let grid_end = ox + cols * REGION_TILE;
        let ty = if grid_y { (y - oy) / REGION_TILE } else { 0 };
        let mut x = 0usize;
        while x < w {
            let (mode, x_end) = if !grid_y {
                (0u8, w)
            } else if x < ox {
                (0u8, ox)
            } else if x >= grid_end {
                (0u8, w)
            } else {
                let tx = (x - ox) / REGION_TILE;
                (modes[ty * cols + tx], ox + (tx + 1) * REGION_TILE)
            };
            if mode == 0 {
                for x in x..x_end {
                    let px = row_off + x * 3;
                    let interior = row_interior && x >= 5 && x + 2 < w;
                    let feat = interior && (SMALL || x + 9 < w);
                    dec_chan!(y, x, px, interior, feat, 0);
                    dec_chan!(y, x, px + 1, interior, feat, 1);
                    dec_chan!(y, x, px + 2, interior, feat, 2);
                }
            } else if mode == 1 {
                let sy = y
                    .checked_sub(REGION_TILE)
                    .ok_or("region copy-up above image")?;
                let src = (sy * w + x) * 3;
                let dst = row_off + x * 3;
                let count = x_end - x;
                unsafe {
                    std::ptr::copy_nonoverlapping(samples.add(src), samples.add(dst), count * 3);
                }
            } else if mode == 2 {
                let sx = x
                    .checked_sub(REGION_TILE)
                    .ok_or("region copy-left at image edge")?;
                let src = (y * w + sx) * 3;
                let dst = row_off + x * 3;
                let count = x_end - x;
                unsafe {
                    std::ptr::copy_nonoverlapping(samples.add(src), samples.add(dst), count * 3);
                }
            } else {
                return Err("invalid region mode".into());
            }
            x = x_end;
        }
    }
    Ok(())
}

#[cfg(feature = "decoder")]
fn decode_stream(
    img: &mut ImageData,
    payload: &[u8],
    feature_mask: u32,
    _flat_mode: u8,
    color: ColorMode,
    flat_config: FlatConfig,
) -> Result<(), String> {
    let w = img.width as usize;
    let h = img.height as usize;
    let ch = img.channels as usize;
    let mut model = Model::<N_MODELS_V11, N_PRED_EXPERTS_V14, N_INPUTS_V14>::new_with_config(
        img.samples.len(),
        flat_config,
    );
    model.configure_layout(img.width as usize, img.channels as usize, false);
    model.set_tile14_region(feature_mask & REGION_COPY_FEATURE != 0);
    model.set_tile14_fine_activity(matches!(color, ColorMode::RawBGR | ColorMode::Diff));
    let region = feature_mask & REGION_COPY_FEATURE != 0;
    let mut modes = None;
    let mut region_phase = (0usize, 0usize);
    let mut coded = payload;
    if region {
        let mut pos = 0usize;
        let mut extended = false;
        let mut region_format = RegionMapFormat::Legacy;
        if !payload.is_empty() && payload[0] == 0 {
            if payload.len() < 2 {
                return Err("truncated region grid phase".into());
            }
            let tag = payload[1];
            if tag & 0x80 == 0 {
                let code = tag as usize;
                let ox = code & 15;
                let oy = (code >> 4) & 15;
                if ox == 0 && oy == 0 {
                    return Err("invalid zero region grid phase".into());
                }
                region_phase = (ox, oy);
                pos = 2;
            } else {
                let code = tag & 0x3f;
                let has_phase = tag & 0x40 != 0;
                if has_phase {
                    if payload.len() < 3 {
                        return Err("truncated extended region grid phase".into());
                    }
                    let phase = payload[2] as usize;
                    region_phase = (phase & 15, (phase >> 4) & 15);
                    pos = 3;
                }
                if code == 63 {
                    if !has_phase {
                        return Err("invalid legacy region grid phase".into());
                    }
                    region_format = RegionMapFormat::Legacy;
                    extended = false;
                } else if code == 55 {
                    if pos >= payload.len() {
                        return Err("truncated fixed-palette region map submode".into());
                    }
                    let bits = payload[pos];
                    pos += 1;
                    if bits.count_ones() < 2 {
                        return Err("invalid fixed-palette region map submode".into());
                    }
                    extended = true;
                    region_format = RegionMapFormat::FixedPalette(bits);
                } else {
                    extended = true;
                    region_format = if code == 0 {
                        RegionMapFormat::General
                    } else if code < 0x0f {
                        RegionMapFormat::Fixed(code as u8)
                    } else if (16..=29).contains(&code) {
                        RegionMapFormat::FixedFull((code - 15) as u8)
                    } else if (32..=46).contains(&code) {
                        let (a, b) = REGION_PAIR_MASKS[(code - 32) as usize];
                        RegionMapFormat::FixedPair(a, b)
                    } else if (49..=54).contains(&code) {
                        let idx = 15 + (code - 49) as usize;
                        let (a, b) = REGION_PAIR_MASKS[idx];
                        RegionMapFormat::FixedPair(a, b)
                    } else if code == 48 {
                        RegionMapFormat::FixedTriple(
                            REGION_SUFFIX_TRIPLE.0,
                            REGION_SUFFIX_TRIPLE.1,
                            REGION_SUFFIX_TRIPLE.2,
                        )
                    } else {
                        return Err("invalid extended region map submode".into());
                    };
                    pos = if has_phase { 3 } else { 2 };
                }
            }
        }
        let mut len = 0usize;
        let mut shift = 0u32;
        loop {
            if pos >= payload.len() || shift >= 32 {
                return Err("truncated region map length".into());
            }
            let b = payload[pos];
            pos += 1;
            len |= ((b & 0x7f) as usize) << shift;
            if b & 0x80 == 0 {
                break;
            }
            shift += 7;
        }
        if pos + len > payload.len() {
            return Err("truncated region map".into());
        }
        if extended && ch != 4 {
            return Err("extended region map requires RGBA input".into());
        }
        let (cols, rows) = region_dims(w, h, region_phase.0, region_phase.1);
        let map = decode_region_map_with_format(
            &payload[pos..pos + len],
            cols,
            rows,
            region_format,
        )?;
        modes = Some(map);
        coded = &payload[pos + len..];
    }
    let mut dec = Decoder::new(coded);
    let mut alpha = if feature_mask & ALPHA_FEATURES_IMPLEMENTED != 0 {
        Some(AlphaRouteState::new(feature_mask))
    } else {
        None
    };
    if ch == 3 {
        let def = model.schedule_is_default();
        let gfirst = matches!(color, ColorMode::Diff | ColorMode::DiffGFirst | ColorMode::MixGR | ColorMode::DiffRCenter | ColorMode::DiffGFlipB);
        let lgfx = matches!(color, ColorMode::DiffGFlipB | ColorMode::DiffGFirst | ColorMode::DiffRCenter);
        let s2 = gfirst || matches!(color, ColorMode::RawBGR | ColorMode::MixBGR);
        if let Some(modes) = modes.as_deref() {
            if model.is_small28() {
                if def {
                    if gfirst {
                        decode_rgb_region_stream::<true, false, true, true, false, false>(
                            img, &mut model, &mut dec, w, h, modes, region_phase,
                        )?;
                    } else {
                        decode_rgb_region_stream::<true, false, true, false, false, false>(
                            img, &mut model, &mut dec, w, h, modes, region_phase,
                        )?;
                    }
                } else if gfirst {
                    decode_rgb_region_stream::<true, false, false, true, false, false>(
                        img, &mut model, &mut dec, w, h, modes, region_phase,
                    )?;
                } else {
                    decode_rgb_region_stream::<true, false, false, false, false, false>(
                        img, &mut model, &mut dec, w, h, modes, region_phase,
                    )?;
                }
            } else if def {
                if gfirst {
                    if lgfx {
                        decode_rgb_region_stream::<false, true, true, true, true, true>(
                            img, &mut model, &mut dec, w, h, modes, region_phase,
                        )?;
                    } else {
                        decode_rgb_region_stream::<false, true, true, true, false, true>(
                            img, &mut model, &mut dec, w, h, modes, region_phase,
                        )?;
                    }
                } else if s2 {
                    decode_rgb_region_stream::<false, true, true, false, false, true>(
                        img, &mut model, &mut dec, w, h, modes, region_phase,
                    )?;
                } else {
                    decode_rgb_region_stream::<false, true, true, false, false, false>(
                        img, &mut model, &mut dec, w, h, modes, region_phase,
                    )?;
                }
            } else if gfirst {
                if lgfx {
                    decode_rgb_region_stream::<false, true, false, true, true, true>(
                        img, &mut model, &mut dec, w, h, modes, region_phase,
                    )?;
                } else {
                    decode_rgb_region_stream::<false, true, false, true, false, true>(
                        img, &mut model, &mut dec, w, h, modes, region_phase,
                    )?;
                }
            } else if s2 {
                decode_rgb_region_stream::<false, true, false, false, false, true>(
                    img, &mut model, &mut dec, w, h, modes, region_phase,
                )?;
            } else {
                decode_rgb_region_stream::<false, true, false, false, false, false>(
                    img, &mut model, &mut dec, w, h, modes, region_phase,
                )?;
            }
        } else if model.is_small28() {
            if def {
                if gfirst {
                    decode_rgb_flat_small_stream::<true, true>(img, &mut model, &mut dec)?;
                } else {
                    decode_rgb_flat_small_stream::<true, false>(img, &mut model, &mut dec)?;
                }
            } else if gfirst {
                decode_rgb_flat_small_stream::<false, true>(img, &mut model, &mut dec)?;
            } else {
                decode_rgb_flat_small_stream::<false, false>(img, &mut model, &mut dec)?;
            }
        } else if def {
            if gfirst {
                if lgfx {
                    decode_rgb_flat_stream::<false, true, true, true, true, true>(img, &mut model, &mut dec)?;
                } else {
                    decode_rgb_flat_stream::<false, true, true, true, false, true>(img, &mut model, &mut dec)?;
                }
            } else if s2 {
                decode_rgb_flat_stream::<false, true, true, false, false, true>(img, &mut model, &mut dec)?;
            } else {
                decode_rgb_flat_stream::<false, true, true, false, false, false>(img, &mut model, &mut dec)?;
            }
        } else if gfirst {
            if lgfx {
                decode_rgb_flat_stream::<false, true, false, true, true, true>(img, &mut model, &mut dec)?;
            } else {
                decode_rgb_flat_stream::<false, true, false, true, false, true>(img, &mut model, &mut dec)?;
            }
        } else if s2 {
            decode_rgb_flat_stream::<false, true, false, false, false, true>(img, &mut model, &mut dec)?;
        } else {
            decode_rgb_flat_stream::<false, true, false, false, false, false>(img, &mut model, &mut dec)?;
        }
    } else if ch == 4 {
        if let Some(modes) = modes.as_deref() {
            decode_rgba_region_stream(
                img,
                &mut model,
                &mut dec,
                alpha,
                w,
                h,
                modes,
                region_phase,
            )?;
        } else {
            decode_non_rgb_stream(img, &mut model, &mut dec, alpha)?;
        }
    } else {
        decode_non_rgb_stream(img, &mut model, &mut dec, alpha)?;
    }
    Ok(())
}

#[inline(never)]
#[cfg(feature = "decoder")]
fn decode_rgba_region_stream(
    img: &mut ImageData,
    model: &mut Model::<N_MODELS_V11, N_PRED_EXPERTS_V14, N_INPUTS_V14>,
    dec: &mut Decoder,
    mut alpha: Option<AlphaRouteState>,
    w: usize,
    h: usize,
    modes: &[u8],
    phase: (usize, usize),
) -> Result<(), String> {
    let ch = img.channels as usize;
    let full_mask = ((1u16 << ch) - 1) as u8;
    let samples = img.samples.as_mut_ptr();
    let (ox, oy) = phase;
    let (cols, rows) = region_dims(w, h, ox, oy);
    let partial_rgb = region_has_partial_rgb(modes, ch);
    for y in 0..h {
        let first = first_region_model_byte(modes, cols, rows, ox, oy, w, y, ch);
        if let Some((first_x, first_c)) = first {
            if first_x != 0 || first_c != 0 {
                model.begin_region_row(y);
            }
        }
        let row_base = y * w * ch;
        let grid_y = rows != 0 && cols != 0 && y >= oy && y < oy + rows * REGION_TILE;
        let grid_end = ox + cols * REGION_TILE;
        let ty = if grid_y { (y - oy) / REGION_TILE } else { 0 };
        let mut x = 0usize;
        while x < w {
            let (mode, x_end) = if !grid_y {
                (0u8, w)
            } else if x < ox {
                (0u8, ox)
            } else if x >= grid_end {
                (0u8, w)
            } else {
                let tx = (x - ox) / REGION_TILE;
                (modes[ty * cols + tx], ox + (tx + 1) * REGION_TILE)
            };
            let mask = region_copied_channels(mode, ch);
            let count = x_end - x;
            let dst = row_base + x * ch;
            let mut src = dst;
            if mode != 0 {
                if region_mode_dir(mode) == 0 {
                    let sy = y
                        .checked_sub(REGION_TILE)
                        .ok_or("region copy-up above image")?;
                    src = (sy * w + x) * ch;
                } else {
                    let sx = x
                        .checked_sub(REGION_TILE)
                        .ok_or("region copy-left at image edge")?;
                    src = row_base + sx * ch;
                }
                if mask == full_mask {
                    unsafe {
                        std::ptr::copy_nonoverlapping(
                            samples.add(src),
                            samples.add(dst),
                            count * ch,
                        );
                    }
                    x = x_end;
                    continue;
                }
            }
            for x in x..x_end {
                let px = row_base + x * ch;
                for c in 0..ch {
                    if mask & (1 << c) != 0 {
                        unsafe {
                            *samples.add(px + c) = *samples.add(src + c);
                        }
                        continue;
                    }
                    if partial_rgb && (c == 1 || c == 2) {
                        model.start_byte_partial_channel(&*img, x, y, c, 0);
                    } else {
                        model.start_byte(&*img, x, y, c, 0);
                    }
                    if c == 0 {
                        model.set_flat_route(0, 0);
                    }
                    let handled = if c == 3 {
                        if let Some(st) = alpha.as_mut() {
                            let mut io = DecIo { dec };
                            code_alpha_byte(&mut io, &*img, x, y, c, None, st)?
                        } else {
                            None
                        }
                    } else {
                        None
                    };
                    let byte = if let Some(rec) = handled {
                        model.bypass_byte(rec);
                        rec
                    } else {
                        model.decode_generic_byte(dec)
                    };
                    model.end_byte(byte);
                    unsafe {
                        *samples.add(px + c) = byte as u16;
                    }
                }
                src += ch;
            }
            x = x_end;
        }
    }
    Ok(())
}

#[inline(never)]
#[cfg(feature = "decoder")]
fn decode_non_rgb_stream(
    img: &mut ImageData,
    model: &mut Model::<N_MODELS_V11, N_PRED_EXPERTS_V14, N_INPUTS_V14>,
    dec: &mut Decoder,
    mut alpha: Option<AlphaRouteState>,
) -> Result<(), String> {
    let w = img.width as usize;
    let h = img.height as usize;
    let ch = img.channels as usize;
    let mut idx = 0usize;
    for y in 0..h {
        for x in 0..w {
            for c in 0..ch {
                model.start_byte(img, x, y, c, 0);
                if c == 0 {
                    model.set_flat_route(0, 0);
                }
                let handled = if c == 3 {
                    if let Some(st) = alpha.as_mut() {
                        let mut io = DecIo { dec };
                        code_alpha_byte(&mut io, &*img, x, y, c, None, st)?
                    } else {
                        None
                    }
                } else {
                    None
                };
                let byte = if let Some(rec) = handled {
                    model.bypass_byte(rec);
                    rec
                } else {
                    model.decode_generic_byte(dec)
                };
                model.end_byte(byte);
                img.samples[idx] = byte as u16;
                idx += 1;
            }
        }
    }
    Ok(())
}

/// Read just the container header (for `paqi info`).
#[cfg(feature = "decoder")]
pub fn read_header(data: &[u8]) -> Result<Header, String> {
    parse_header(data).map(|(h, _)| h)
}

#[cfg(all(test, feature = "encoder", feature = "decoder"))]
mod tests {
    use super::*;

    fn rgb_image(width: u32, height: u32) -> ImageData {
        let mut samples = Vec::with_capacity((width * height * 3) as usize);
        for y in 0..height {
            for x in 0..width {
                samples.extend_from_slice(&[
                    ((x * 37 + y * 17) & 0xff) as u16,
                    ((x * 91 + y * 53) & 0xff) as u16,
                    ((x * 13 + y * 29) & 0xff) as u16,
                ]);
            }
        }
        ImageData {
            width,
            height,
            channels: 3,
            bits: 8,
            samples,
        }
    }

    fn rgba_image(width: u32, height: u32, opaque: bool) -> ImageData {
        let mut samples = Vec::with_capacity((width * height * 4) as usize);
        for y in 0..height {
            for x in 0..width {
                samples.extend_from_slice(&[
                    ((x * 37 + y * 17) & 0xff) as u16,
                    ((x * 91 + y * 53) & 0xff) as u16,
                    ((x * 13 + y * 29) & 0xff) as u16,
                    if opaque { 255 } else { ((x * 11 + y * 7) & 0xff) as u16 },
                ]);
            }
        }
        ImageData {
            width,
            height,
            channels: 4,
            bits: 8,
            samples,
        }
    }

    #[test]
    fn current_flat_top5_roundtrips_rgb_and_rgba() {
        for img in [
            rgb_image(37, 29),
            rgb_image(2, 2),
            rgba_image(37, 29, true),
            rgba_image(37, 29, false),
            rgba_image(3, 3, false),
        ] {
            let coded = encode(&img, EncodeOptions::default(), "png").unwrap();
            let header = read_header(&coded).unwrap();
            assert_eq!(header.kind, KIND_FLAT_V2);
            assert_eq!(header.flat_mode, CURRENT_FLAT_MODE);
            assert_eq!(header.feature_mask & ALPHA_FEATURES_IMPLEMENTED,
                       if img.channels == 4 {
                           if img.samples.chunks_exact(4).all(|px| px[3] == 255) {
                               1
                           } else if img.width >= 4 && img.height >= 4 {
                               0x1e
                           } else {
                               0
                           }
                       } else {
                           0
                       });
            let (back, decoded_header) = decode(&coded).unwrap();
            assert_eq!(back, img);
            assert_eq!(decoded_header.kind, KIND_FLAT_V2);
            assert_eq!(decoded_header.flat_mode, CURRENT_FLAT_MODE);
        }
    }

    #[test]
    fn structural_shortcuts_roundtrip() {
        let solid = ImageData {
            width: 80,
            height: 80,
            channels: 3,
            bits: 8,
            samples: [7u16, 19, 31].repeat(80 * 80),
        };
        let coded = encode(&solid, EncodeOptions::default(), "png").unwrap();
        let header = read_header(&coded).unwrap();
        assert!((1..=5).contains(&header.kind));
        assert_eq!(decode(&coded).unwrap().0, solid);
    }

    #[test]
    fn rejects_legacy_versions_kinds_and_modes() {
        let img = rgb_image(24, 16);
        let coded = encode(&img, EncodeOptions::default(), "png").unwrap();
        for version in [8u8, 9, 10, 11, 12, 13, 14, 15, 16, 17, 18, 20] {
            let mut bad = coded.clone();
            bad[5] = version;
            assert!(decode(&bad).is_err(), "version {version}");
        }
        for kind in [0u8, 6, 7, 9] {
            let mut bad = coded.clone();
            bad[30] = kind;
            assert!(decode(&bad).is_err(), "kind {kind}");
        }
        let mut bad_mode = coded.clone();
        bad_mode[35] = CURRENT_FLAT_MODE - 1;
        assert!(decode(&bad_mode).is_err());
        let mut bad_mask = coded.clone();
        bad_mask[31] ^= 1;
        assert!(decode(&bad_mask).is_err());
        let mut bad_reserved = coded.clone();
        bad_reserved[42] = 1;
        assert!(decode(&bad_reserved).is_err());
        let mut bad_large_menu = coded.clone();
        bad_large_menu[40] = 1;
        assert!(decode(&bad_large_menu).is_err());
        let mut bad_large_init = coded.clone();
        bad_large_init[41] = 1;
        assert!(decode(&bad_large_init).is_err());
        let mut bad_config = coded.clone();
        bad_config[36] = 0x80;
        assert!(decode(&bad_config).is_err());
        let mut bad_cadence = coded.clone();
        bad_cadence[37] = 0x40;
        assert!(decode(&bad_cadence).is_err());
        let mut bad_iter_hi = coded.clone();
        bad_iter_hi[39] = 0x08;
        assert!(decode(&bad_iter_hi).is_err());
    }

    #[test]
    fn wide_small_flat_config_roundtrips() {
        let (w, h) = (360u32, 320u32);
        let mut samples = Vec::with_capacity((w * h * 3) as usize);
        let mut seed = 0x1234_5678u32;
        for _ in 0..w * h {
            let mut px = [0u16; 3];
            for v in px.iter_mut() {
                seed = seed.wrapping_mul(1_664_525).wrapping_add(1_013_904_223);
                *v = ((seed >> 24) & 0xff) as u16;
            }
            samples.extend_from_slice(&px);
        }
        let img = ImageData {
            width: w,
            height: h,
            channels: 3,
            bits: 8,
            samples,
        };
        let coded = encode(&img, EncodeOptions::default(), "png").unwrap();
        let header = read_header(&coded).unwrap();
        assert_eq!(header.kind, KIND_FLAT_V2);
        assert!(header.flat_config.wide_tables);
        assert_eq!(header.flat_config.cadence, [1, 1, 1]);
        assert_eq!(header.flat_config.solver_iters, [4, 4, 4]);
        assert_eq!(header.flat_config.solver_init, [0, 0, 0]);
        let (back, decoded_header) = decode(&coded).unwrap();
        assert_eq!(back, img);
        assert_eq!(decoded_header.flat_config, header.flat_config);
    }

    #[test]
    fn large_low_energy_graphics_selector_handles_rgb_and_rgba() {
        let (w, h) = (1024u32, 768u32);
        let rgb = ImageData {
            width: w,
            height: h,
            channels: 3,
            bits: 8,
            samples: [10u16, 20, 30].repeat((w * h) as usize),
        };
        let cfg = choose_flat_config(&rgb, &rgb, true);
        assert_eq!(cfg.schedules, [1, 2, 2]);
        assert_eq!(cfg.solver_iters, [1, 5, 5]);
        assert_eq!(cfg.neighbor_weight, [1, 1, 1]);
        assert_eq!(cfg.candidate, 1);
        assert_eq!(cfg.solver_init, [1, 1, 1]);
        let off = choose_flat_config(&rgb, &rgb, false);
        assert_eq!(off.schedules, [2, 2, 2]);
        assert_eq!(off.solver_iters, [0, 0, 0]);
        assert_eq!(off.neighbor_weight, [0, 0, 0]);
        assert_eq!(off.candidate, 0);
        assert_eq!(off.solver_init, [0, 0, 0]);

        let rgba = ImageData {
            width: w,
            height: h,
            channels: 4,
            bits: 8,
            samples: [10u16, 20, 30, 255].repeat((w * h) as usize),
        };
        let cfg = choose_flat_config(&rgba, &rgba, true);
        assert_eq!(cfg.schedules, [2, 2, 2]);
        assert_eq!(cfg.solver_iters, [1, 5, 5]);
        assert_eq!(cfg.neighbor_weight, [1, 1, 1]);
        assert_eq!(cfg.candidate, 1);
        assert_eq!(cfg.solver_init, [1, 1, 1]);
        assert_eq!(choose_flat_config(&rgba, &rgba, false), FlatConfig::default());
        assert!(is_medium_graphics(3.47, 0.61, &[3.65, 3.46, 3.31]));
        assert!(is_medium_graphics(3.14, 0.63, &[3.34, 3.12, 2.97]));
        assert!(!is_medium_graphics(3.47, 0.33, &[3.65, 3.46, 3.31]));
        assert!(!is_medium_graphics(1.43, 0.66, &[1.14, 1.33, 1.82]));
        assert!(!is_medium_graphics(1.48, 0.84, &[1.35, 1.61, 1.47]));
        assert!(!is_medium_graphics(3.47, 0.61, &[3.31, 3.46, 3.65]));
        assert!(is_balanced_rgb_graphics(2.94, 0.70, &[2.98, 2.97, 2.88]));
        assert!(!is_balanced_rgb_graphics(2.93, 0.67, &[2.94, 3.00, 2.84]));
        assert!(is_green_dominant_rgb_graphics(3.23, 0.65, &[3.20, 3.31, 3.18]));
        assert!(!is_green_dominant_rgb_graphics(1.48, 0.84, &[1.35, 1.61, 1.47]));
        assert!(is_dense_high_activity_graphics(3.02, 0.00));
        assert!(is_dense_high_activity_graphics(5.33, 0.019));
        assert!(!is_dense_high_activity_graphics(1.48, 0.84));
        assert!(!is_dense_high_activity_graphics(7.99, 0.004));
        assert_eq!(dense_rgb_schedules(3.18, &[2.55, 3.22, 3.78]), [2, 2, 2]);
        assert_eq!(dense_rgb_schedules(2.84, &[2.25, 3.03, 3.25]), [1, 1, 1]);
        assert_eq!(dense_rgb_schedules(5.06, &[4.19, 4.61, 6.39]), [2, 2, 2]);
        assert_eq!(dense_rgb_schedules(2.36, &[1.56, 2.06, 3.46]), [2, 2, 2]);
        assert!(is_near_low_energy_graphics(1.37, 0.876, &[1.33, 1.40, 1.38]));
        assert!(is_near_low_energy_graphics(1.65, 0.842, &[1.61, 1.68, 1.66]));
        assert!(!is_near_low_energy_graphics(1.48, 0.842, &[1.35, 1.61, 1.47]));
        assert!(!is_near_low_energy_graphics(1.37, 0.876, &[1.20, 1.50, 1.40]));
        assert!(is_near_low_energy_rgba_ui(1.48, 0.84, &[1.35, 1.61, 1.47]));
        assert!(is_near_low_energy_rgba_ui(1.60, 0.82, &[1.49, 1.81, 1.50]));
        assert!(!is_near_low_energy_rgba_ui(1.41, 0.67, &[1.12, 1.30, 1.80]));
        assert!(!is_near_low_energy_rgba_ui(2.20, 0.84, &[1.35, 1.61, 1.47]));
        assert!(!is_near_low_energy_rgba_ui(1.60, 0.82, &[1.70, 1.60, 1.50]));
        assert!(is_sparse_alpha_rgba_ui(1.10, 0.89));
        assert!(is_sparse_alpha_rgba_ui(1.30, 0.88));
        assert!(!is_sparse_alpha_rgba_ui(0.95, 0.90));
        assert!(!is_sparse_alpha_rgba_ui(1.23, 0.84));
        assert!(!is_sparse_alpha_rgba_ui(1.48, 0.84));
        assert!(is_dense_medium_rgb_graphics(
            3.25,
            0.65,
            &[3.38, 3.25, 3.11],
            &[0.99, 0.97, 0.95]
        ));
        assert!(!is_dense_medium_rgb_graphics(
            3.29,
            0.62,
            &[3.49, 3.25, 3.13],
            &[0.99, 0.97, 0.95]
        ));
        assert!(!is_dense_medium_rgb_graphics(
            3.25,
            0.65,
            &[3.38, 3.25, 3.11],
            &[0.60, 0.97, 0.95]
        ));
    }

    #[test]
    fn region_grid_phase_repeated_strips_roundtrip() {
        let (w, h) = (512u32, 512u32);
        let mut samples = vec![0u16; (w * h * 3) as usize];
        let mut seed = 0x1234_5678u32;
        for v in samples.iter_mut() {
            seed = seed.wrapping_mul(1_664_525).wrapping_add(1_013_904_223);
            *v = ((seed >> 24) & 0xff) as u16;
        }
        let ww = w as usize;
        let hh = h as usize;
        let mut x0 = 5usize;
        while x0 + 16 <= ww {
            for y in 7..hh {
                let r = (y + 9) % 16;
                for c in 0..16usize {
                    let base = (y * ww + x0 + c) * 3;
                    for ch in 0..3usize {
                        samples[base + ch] =
                            ((r * 37 + c * 53 + ch * 91 + r * c * 7) & 0xff) as u16;
                    }
                }
            }
            x0 += 64;
        }
        let img = ImageData {
            width: w,
            height: h,
            channels: 3,
            bits: 8,
            samples,
        };
        let coded = encode(&img, EncodeOptions::default(), "png").unwrap();
        let header = read_header(&coded).unwrap();
        assert_ne!(header.feature_mask & REGION_COPY_FEATURE, 0);
        assert_eq!(coded[HEADER_LEN], 0);
        assert_eq!(decode(&coded).unwrap().0, img);
    }

    #[test]
    fn large_region_copy_stream_matches_canonical_hash() {
        // Large EXT profiles store an 11-byte RM error record per sample.
        // Overwriting the following record used to leak into skipped
        // region-copy pixels and alter the stream on AArch64 only.
        let (w, h) = (896u32, 750u32);
        let mut samples = Vec::with_capacity((w * h * 3) as usize);
        for y in 0..h as usize {
            let ly = y % 16;
            for x in 0..w as usize {
                let lx = x % 16;
                let v = ((lx * 37 + ly * 53 + lx * ly * 7) & 0xff) as u16;
                samples.extend_from_slice(&[
                    v,
                    ((v * 3 + 17) & 0xff) as u16,
                    ((v * 5 + ly as u16 * 11) & 0xff) as u16,
                ]);
            }
        }
        let img = ImageData {
            width: w,
            height: h,
            channels: 3,
            bits: 8,
            samples,
        };
        assert!(img.samples.len() >= 2_000_000);
        let coded = encode(&img, EncodeOptions::default(), "png").unwrap();
        let header = read_header(&coded).unwrap();
        assert_ne!(header.feature_mask & REGION_COPY_FEATURE, 0);
        assert_eq!(coded.len(), 824);
        let mut hash = 0xcbf2_9ce4_8422_2325u64;
        for &b in &coded {
            hash ^= b as u64;
            hash = hash.wrapping_mul(0x100_0000_01b3);
        }
        assert_eq!(hash, 0x1a3c_e6b5_8539_f323);
        assert_eq!(decode(&coded).unwrap().0, img);
    }

    #[cfg(all(feature = "encoder", target_arch = "x86_64"))]
    #[test]
    fn region_phase_masks_avx2_match_scalar() {
        if !crate::x86simd::has_avx2() {
            return;
        }
        fn check<const CH: usize>(
            a: &[u16],
            b: &[u16],
            n: usize,
            start: usize,
        ) {
            let words = (start * 16 + n + 63) / 64;
            let mut scalar = vec![0xfeed_face_dead_beefu64; words];
            let mut vector = scalar.clone();
            let any_s = unsafe {
                eq_row_masks_for_scalar::<CH>(
                    a.as_ptr(),
                    b.as_ptr(),
                    n,
                    &mut scalar,
                    start,
                )
            };
            let any_v = unsafe {
                eq_row_masks_for::<CH>(
                    a.as_ptr(),
                    b.as_ptr(),
                    n,
                    &mut vector,
                    start,
                )
            };
            assert_eq!(any_v, any_s);
            assert_eq!(vector, scalar);
        }
        let mut seed = 0x1234_5678u32;
        let mut next = || {
            seed ^= seed << 13;
            seed ^= seed >> 17;
            seed ^= seed << 5;
            (seed >> 24) as u16
        };
        let len = 320usize;
        let mut a3 = vec![0u16; len * 3 + 16];
        let mut b3 = vec![0u16; len * 3 + 16];
        let mut a4 = vec![0u16; len * 4 + 16];
        let mut b4 = vec![0u16; len * 4 + 16];
        for v in a3.iter_mut() {
            *v = next();
        }
        for v in b3.iter_mut() {
            *v = next();
        }
        for v in a4.iter_mut() {
            *v = next();
        }
        for v in b4.iter_mut() {
            *v = next();
        }
        // Mix exact pixels into noise so runs exercise both hits and misses.
        for p in (3..len).step_by(7) {
            b3[p * 3..p * 3 + 3].copy_from_slice(&a3[p * 3..p * 3 + 3]);
        }
        for p in (5..len).step_by(9) {
            b4[p * 4..p * 4 + 4].copy_from_slice(&a4[p * 4..p * 4 + 4]);
        }
        for &(n, start) in &[
            (1usize, 0usize),
            (7, 0),
            (15, 0),
            (16, 0),
            (17, 0),
            (31, 0),
            (33, 0),
            (64, 0),
            (103, 0),
            (255, 0),
            (16, 1),
            (17, 1),
            (63, 1),
            (64, 1),
            (103, 1),
            (256, 1),
            (17, 3),
        ] {
            check::<3>(&a3, &b3, n, start);
            check::<4>(&a4, &b4, n, start);
        }
    }

    #[cfg(all(feature = "encoder", target_arch = "x86_64"))]
    #[test]
    fn region_split_and_channel_masks_avx2_match_scalar() {
        if !crate::x86simd::has_avx2() {
            return;
        }
        let mut seed = 0x9e37_79b9u32;
        let mut next = || {
            seed ^= seed << 13;
            seed ^= seed >> 17;
            seed ^= seed << 5;
            (seed >> 24) as u16
        };
        let len = 320usize;
        let mut a = vec![0u16; len * 4 + 16];
        let mut b = vec![0u16; len * 4 + 16];
        for v in a.iter_mut() {
            *v = next();
        }
        for i in 0..len * 4 {
            b[i] = a[i];
            if (i * 7 + i / 4 * 3) % 11 == 0 {
                b[i] = b[i].wrapping_add(1);
            }
        }
        for &(n, start) in &[
            (0usize, 0usize),
            (1, 0),
            (7, 0),
            (15, 0),
            (16, 0),
            (17, 0),
            (31, 0),
            (32, 0),
            (63, 0),
            (64, 0),
            (103, 1),
            (255, 2),
            (256, 3),
            (17, 3),
        ] {
            let words = (start * 16 + n + 63) / 64;
            let mut sr0 = vec![0xfeed_face_dead_beefu64; words];
            let mut sa0 = sr0.clone();
            let mut vr0 = sr0.clone();
            let mut va0 = sr0.clone();
            let (sr_f, sa_f) = unsafe {
                eq_row_masks4_split_scalar::<false>(
                    a.as_ptr(),
                    b.as_ptr(),
                    n,
                    &mut sr0,
                    &mut sa0,
                    start,
                )
            };
            let (vr_f, va_f) = unsafe {
                eq_row_masks4_split::<false>(
                    a.as_ptr(),
                    b.as_ptr(),
                    n,
                    &mut vr0,
                    &mut va0,
                    start,
                )
            };
            assert_eq!((vr_f, va_f), (sr_f, sa_f), "split false n={n} start={start}");
            assert_eq!(vr0, sr0, "split false rgb n={n} start={start}");
            assert_eq!(va0, sa0, "split false alpha n={n} start={start}");
            let mut sr1 = vec![0xfeed_face_dead_beefu64; words];
            let mut sa1 = sr1.clone();
            let mut vr1 = sr1.clone();
            let mut va1 = sr1.clone();
            let (sr_t, sa_t) = unsafe {
                eq_row_masks4_split_scalar::<true>(
                    a.as_ptr(),
                    b.as_ptr(),
                    n,
                    &mut sr1,
                    &mut sa1,
                    start,
                )
            };
            let (vr_t, va_t) = unsafe {
                eq_row_masks4_split::<true>(
                    a.as_ptr(),
                    b.as_ptr(),
                    n,
                    &mut vr1,
                    &mut va1,
                    start,
                )
            };
            assert_eq!((vr_t, va_t), (sr_t, sa_t), "split true n={n} start={start}");
            assert_eq!(vr1, sr1, "split true rgb n={n} start={start}");
            assert_eq!(va1, sa1, "split true alpha n={n} start={start}");
            let mut so = [vec![0xfeed_face_dead_beefu64; words], vec![0u64; words], vec![0u64; words], vec![0u64; words]];
            let mut vo = so.clone();
            for c in 0..4 {
                for v in so[c].iter_mut() {
                    *v = 0x1234_5678_9abc_def0 ^ (c as u64);
                }
                vo[c].copy_from_slice(&so[c]);
            }
            let [s0, s1, s2, s3] = &mut so;
            let sany = unsafe {
                eq_row_masks4_channels_scalar(
                    a.as_ptr(),
                    b.as_ptr(),
                    n,
                    s0,
                    s1,
                    s2,
                    s3,
                    start,
                )
            };
            let [v0, v1, v2, v3] = &mut vo;
            let vany = unsafe {
                eq_row_masks4_channels(
                    a.as_ptr(),
                    b.as_ptr(),
                    n,
                    v0,
                    v1,
                    v2,
                    v3,
                    start,
                )
            };
            assert_eq!(vany, sany, "channels any n={n} start={start}");
            for c in 0..4 {
                assert_eq!(vo[c], so[c], "channels c={c} n={n} start={start}");
            }
        }
    }

    fn region_phase_counts_reference(img: &ImageData) -> [u32; 256] {
        let w = img.width as usize;
        let h = img.height as usize;
        let ch = img.channels as usize;
        let mut counts = [0u32; 256];
        if w < REGION_TILE || h < REGION_TILE {
            return counts;
        }
        let s = &img.samples;
        let row = w * ch;
        let span = REGION_TILE * ch;
        for ay in 0..=h - REGION_TILE {
            for ax in 0..=w - REGION_TILE {
                let mut ok = false;
                if ay >= REGION_TILE {
                    let mut eq = true;
                    for r in 0..REGION_TILE {
                        let a = ((ay + r) * w + ax) * ch;
                        let b = a - REGION_TILE * row;
                        if s[a..a + span] != s[b..b + span] {
                            eq = false;
                            break;
                        }
                    }
                    ok = eq;
                }
                if !ok && ax >= REGION_TILE {
                    let mut eq = true;
                    for r in 0..REGION_TILE {
                        let a = ((ay + r) * w + ax) * ch;
                        let b = a - span;
                        if s[a..a + span] != s[b..b + span] {
                            eq = false;
                            break;
                        }
                    }
                    ok = eq;
                }
                if ok {
                    counts[(ax & 15) | ((ay & 15) << 4)] += 1;
                }
            }
        }
        counts
    }

    #[test]
    fn region_grid_phase_counts_match_reference() {
        let (w, h) = (103usize, 71usize);
        let mut samples = vec![0u16; w * h * 3];
        let mut seed = 0x9e37_79b9u32;
        for v in samples.iter_mut() {
            seed = seed.wrapping_mul(1_664_525).wrapping_add(1_013_904_223);
            *v = ((seed >> 24) & 0xff) as u16;
        }
        // Horizontal region repeated at x offset 3 and vertical region at
        // y offset 7, plus an overlapping copy to exercise mixed phases.
        for y in 5..40 {
            for x in 19..75 {
                let src = (y * w + x - 16) * 3;
                let dst = (y * w + x) * 3;
                for ch in 0..3 {
                    samples[dst + ch] = samples[src + ch];
                }
            }
        }
        for y in (37..67).rev() {
            for x in 4..90 {
                let src = ((y - 16) * w + x) * 3;
                let dst = (y * w + x) * 3;
                for ch in 0..3 {
                    samples[dst + ch] = samples[src + ch];
                }
            }
        }
        let img = ImageData {
            width: w as u32,
            height: h as u32,
            channels: 3,
            bits: 8,
            samples,
        };
        assert_eq!(count_region_copy_phases(&img), region_phase_counts_reference(&img));

        let (w, h) = (64usize, 64usize);
        let mut samples = vec![0u16; w * h * 3];
        for y in 0..h {
            for x in 0..w {
                let px = y * w + x;
                for ch in 0..3 {
                    samples[px * 3 + ch] = if x >= 5 && y >= 7 {
                        let tx = (x - 5) % 16;
                        let ty = (y - 7) % 16;
                        ((tx * 37 + ty * 53 + ch * 71 + tx * ty * 3) & 0xff) as u16
                    } else {
                        ((x * 13 + y * 29 + ch * 7) & 0xff) as u16
                    };
                }
            }
        }
        let img = ImageData {
            width: w as u32,
            height: h as u32,
            channels: 3,
            bits: 8,
            samples,
        };
        assert_eq!(count_region_copy_phases(&img), region_phase_counts_reference(&img));
    }

    #[test]
    fn region_grid_phase_repeated_strips_rgba_roundtrip() {
        let mut route_alpha = vec![0u16; 16 * 16];
        for r in 0..16usize {
            for c in 0..16usize {
                route_alpha[r * 16 + c] = if r < 6 && c < 6 {
                    255
                } else if r < 6 && c >= 8 {
                    128
                } else if r < 6 {
                    201 + (r & 1) as u16
                } else if r >= 10 {
                    190 + (c % 4) as u16
                } else {
                    200
                };
            }
        }
        for mode in [0u8, 1, 2] {
            let opaque = mode == 0;
            let (w, h) = (512u32, 512u32);
            let mut samples = vec![0u16; (w * h * 4) as usize];
            let mut seed = 0x1234_5678u32;
            for v in samples.iter_mut() {
                seed = seed.wrapping_mul(1_664_525).wrapping_add(1_013_904_223);
                *v = ((seed >> 24) & 0xff) as u16;
            }
            let ww = w as usize;
            let hh = h as usize;
            let mut x0 = 5usize;
            while x0 + 16 <= ww {
                for y in 7..hh {
                    let r = (y + 9) % 16;
                    for c in 0..16usize {
                        let base = (y * ww + x0 + c) * 4;
                        for ch in 0..3usize {
                            samples[base + ch] =
                                ((r * 37 + c * 53 + ch * 91 + r * c * 7) & 0xff) as u16;
                        }
                        samples[base + 3] = match mode {
                            0 => 255,
                            1 => ((r * 29 + c * 47 + 11) & 0xff) as u16,
                            _ => route_alpha[r * 16 + c],
                        };
                    }
                }
                x0 += 64;
            }
            if mode == 0 {
                for px in samples.chunks_exact_mut(4) {
                    px[3] = 255;
                }
            } else if mode == 2 {
                for y in 0..hh {
                    for x in 0..ww {
                        samples[(y * ww + x) * 4 + 3] =
                            route_alpha[(y % 16) * 16 + (x % 16)];
                    }
                }
            }
            let img = ImageData {
                width: w,
                height: h,
                channels: 4,
                bits: 8,
                samples,
            };
            let coded = encode(&img, EncodeOptions::default(), "png").unwrap();
            let header = read_header(&coded).unwrap();
            assert_ne!(
                header.feature_mask & REGION_COPY_FEATURE,
                0,
                "mode {mode} len {} first {}",
                coded.len(),
                coded[HEADER_LEN]
            );
            assert_eq!(
                header.feature_mask & ALPHA_FEATURES_IMPLEMENTED,
                if opaque { 1 } else { 0x1e }
            );
            assert_eq!(coded[HEADER_LEN], 0, "mode {mode}");
            assert_eq!(decode(&coded).unwrap().0, img);
        }
    }

    #[test]
    fn region_partial_channel_submodes_roundtrip() {
        let (w, h) = (256usize, 256usize);
        let mut base_rgb = vec![0u16; 16 * 16 * 3];
        let mut px = 0usize;
        for y in 0..16usize {
            for x in 0..16usize {
                base_rgb[px] = ((x * 53 + y * 29) & 0xff) as u16;
                base_rgb[px + 1] = ((x * 17 + y * 71) & 0xff) as u16;
                base_rgb[px + 2] = ((x * 37 + y * 43 + x * y) & 0xff) as u16;
                px += 3;
            }
        }
        // RGB repeats every 16 pixels; alpha is tile-specific so every copy
        // tile is an RGB-only partial mask (fixed mask 0x07 submode).
        let mut samples = vec![0u16; w * h * 4];
        for y in 0..h {
            for x in 0..w {
                let src = ((y % 16) * 16 + (x % 16)) * 3;
                let dst = (y * w + x) * 4;
                samples[dst..dst + 3].copy_from_slice(&base_rgb[src..src + 3]);
                let a = (((x / 16) * 13 + (y / 16) * 7) & 0xff) as u16;
                samples[dst + 3] = a;
            }
        }
        let img = ImageData {
            width: w as u32,
            height: h as u32,
            channels: 4,
            bits: 8,
            samples,
        };
        let coded = encode(&img, EncodeOptions::default(), "png").unwrap();
        let header = read_header(&coded).unwrap();
        assert_ne!(header.feature_mask & REGION_COPY_FEATURE, 0);
        assert_eq!(coded[HEADER_LEN], 0);
        assert_eq!(coded[HEADER_LEN + 1], 0x80 | 7);
        assert_eq!(decode(&coded).unwrap().0, img);

        // Mix full RGBA tiles in the top half with RGB-only tiles below,
        // forcing the general per-tile partial map submode.
        let (mw, mh) = (512usize, 512usize);
        let mut samples = vec![0u16; mw * mh * 4];
        for y in 0..mh {
            for x in 0..mw {
                let src = ((y % 16) * 16 + (x % 16)) * 3;
                let dst = (y * mw + x) * 4;
                samples[dst..dst + 3].copy_from_slice(&base_rgb[src..src + 3]);
                samples[dst + 3] = if y < 256 {
                    let tx = x % 16;
                    let ty = y % 16;
                    ((tx * 23 + ty * 31 + tx * ty * 5) & 0xff) as u16
                } else {
                    (((x / 16) * 13 + (y / 16) * 7 + 3) & 0xff) as u16
                };
            }
        }
        let img = ImageData {
            width: mw as u32,
            height: mh as u32,
            channels: 4,
            bits: 8,
            samples,
        };
        let coded = encode(&img, EncodeOptions::default(), "png").unwrap();
        let header = read_header(&coded).unwrap();
        assert_ne!(header.feature_mask & REGION_COPY_FEATURE, 0);
        assert_eq!(coded[HEADER_LEN], 0);
        assert_eq!(coded[HEADER_LEN + 1], 0x80 | (15 + 7));
        assert_eq!(decode(&coded).unwrap().0, img);

        // Pure alpha repetition with non-repetitive RGB stays on baseline.
        let mut samples = vec![0u16; w * h * 4];
        let mut seed = 0x1357_9bdfu32;
        for y in 0..h {
            for x in 0..w {
                let dst = (y * w + x) * 4;
                for c in 0..3 {
                    seed = seed.wrapping_mul(1_664_525).wrapping_add(1_013_904_223);
                    samples[dst + c] = ((seed >> 24) & 0xff) as u16;
                }
                samples[dst + 3] = (((x / 16) * 17 + (y / 16) * 5) & 0xff) as u16;
            }
        }
        let img = ImageData {
            width: w as u32,
            height: h as u32,
            channels: 4,
            bits: 8,
            samples,
        };
        let coded = encode(&img, EncodeOptions::default(), "png").unwrap();
        let header = read_header(&coded).unwrap();
        assert_eq!(header.feature_mask & REGION_COPY_FEATURE, 0);
        assert_eq!(decode(&coded).unwrap().0, img);

        // Top half full RGBA repetition plus bottom half alpha-only
        // repetition with non-repetitive RGB exercises mask 0x08 copies.
        let (aw, ah) = (512usize, 512usize);
        let mut samples = vec![0u16; aw * ah * 4];
        let mut seed = 0x2468_ace1u32;
        for y in 0..ah {
            for x in 0..aw {
                let dst = (y * aw + x) * 4;
                let src = ((y % 16) * 16 + (x % 16)) * 3;
                if y < 256 {
                    samples[dst..dst + 3].copy_from_slice(&base_rgb[src..src + 3]);
                } else {
                    for c in 0..3 {
                        seed = seed.wrapping_mul(1_664_525).wrapping_add(1_013_904_223);
                        samples[dst + c] = ((seed >> 24) & 0xff) as u16;
                    }
                }
                let tx = x % 16;
                let ty = y % 16;
                samples[dst + 3] =
                    ((tx * 23 + ty * 31 + tx * ty * 5 + 7) & 0xff) as u16;
            }
        }
        let img = ImageData {
            width: aw as u32,
            height: ah as u32,
            channels: 4,
            bits: 8,
            samples,
        };
        let modes = build_region_copy_map(&img, 0, 0, 0x1e, 2, None);
        assert!(modes
            .iter()
            .any(|&m| m >= 3 && region_copied_channels(m, 4) == 0x08));
        let coded = encode(&img, EncodeOptions::default(), "png").unwrap();
        let header = read_header(&coded).unwrap();
        assert_ne!(header.feature_mask & REGION_COPY_FEATURE, 0);
        assert_eq!(coded[HEADER_LEN], 0);
        assert_eq!(coded[HEADER_LEN + 1], 0x80 | (15 + 8));
        assert_eq!(decode(&coded).unwrap().0, img);
    }

    #[test]
    fn region_alpha_only_repetition_adopts_and_roundtrips() {
        let (w, h) = (512usize, 512usize);
        let mut samples = vec![0u16; w * h * 4];
        let mut seed = 0x1357_9bdfu32;
        for y in 0..h {
            let ty = y % 16;
            for x in 0..w {
                let tx = x % 16;
                let dst = (y * w + x) * 4;
                for c in 0..3 {
                    seed = seed.wrapping_mul(1_664_525).wrapping_add(1_013_904_223);
                    samples[dst + c] = ((seed >> 24) & 0xff) as u16;
                }
                samples[dst + 3] = ((tx * 37 + ty * 53 + tx * ty * 11 + 1) % 250 + 1) as u16;
            }
        }
        let img = ImageData {
            width: w as u32,
            height: h as u32,
            channels: 4,
            bits: 8,
            samples,
        };
        let coded = encode(&img, EncodeOptions::default(), "png").unwrap();
        let header = read_header(&coded).unwrap();
        assert_ne!(header.feature_mask & REGION_COPY_FEATURE, 0);
        assert_eq!(coded[HEADER_LEN], 0);
        assert_eq!(coded[HEADER_LEN + 1], 0x80 | 0x08);
        assert_eq!(decode(&coded).unwrap().0, img);
    }

    #[test]
    fn region_opaque_mixed_partial_gate_adopts_and_roundtrips() {
        let (w, h) = (320usize, 320usize);
        let mut samples = vec![0u16; w * h * 4];
        let bands = [(0usize, 64usize, 0x07u8), (64, 224, 0x06), (224, 320, 0x04)];
        for y in 0..h {
            let ty = y % 16;
            let tiley = y / 16;
            for x in 0..w {
                let tx = x % 16;
                let tilex = x / 16;
                let dst = (y * w + x) * 4;
                for c in 0..3 {
                    let bi = bands.iter().position(|&(y0, y1, _)| y >= y0 && y < y1).unwrap();
                    let (_, _, mask) = bands[bi];
                    let base = (tx * 37 + ty * 53 + c * 71 + bi * 29 + tx * ty * 7) & 0xff;
                    let val = if mask & (1 << c) != 0 {
                        base
                    } else {
                        (base + tilex * 13 + tiley * 17 + 1) & 0xff
                    };
                    samples[dst + c] = val as u16;
                }
                samples[dst + 3] = 255;
            }
        }
        let img = ImageData {
            width: w as u32,
            height: h as u32,
            channels: 4,
            bits: 8,
            samples,
        };
        let coded = encode(&img, EncodeOptions::default(), "png").unwrap();
        let header = read_header(&coded).unwrap();
        assert_ne!(header.feature_mask & REGION_COPY_FEATURE, 0);
        assert_eq!(coded[HEADER_LEN], 0);
        assert_eq!(coded[HEADER_LEN + 1], 0x80 | (15 + 0x06));
        assert_eq!(decode(&coded).unwrap().0, img);
    }

    #[test]
    fn region_alpha_only_near_gate_adopts_and_roundtrips() {
        let (w, h) = (320usize, 320usize);
        let mut samples = vec![0u16; w * h * 4];
        let mut seed = 0x2468_ace1u32;
        let mut pat = [0u16; 16 * 16];
        for v in pat.iter_mut() {
            seed = seed.wrapping_mul(1_664_525).wrapping_add(1_013_904_223);
            *v = (((seed >> 24) & 0xff) % 250 + 1) as u16;
        }
        for y in 0..h {
            for x in 0..w {
                let dst = (y * w + x) * 4;
                for c in 0..3 {
                    seed = seed.wrapping_mul(1_664_525).wrapping_add(1_013_904_223);
                    samples[dst + c] = ((seed >> 24) & 0xff) as u16;
                }
                samples[dst + 3] = pat[(y % 16) * 16 + (x % 16)];
            }
        }
        let img = ImageData {
            width: w as u32,
            height: h as u32,
            channels: 4,
            bits: 8,
            samples,
        };
        let coded = encode(&img, EncodeOptions::default(), "png").unwrap();
        let header = read_header(&coded).unwrap();
        assert_ne!(header.feature_mask & REGION_COPY_FEATURE, 0);
        assert_eq!(coded[HEADER_LEN], 0);
        assert_eq!(coded[HEADER_LEN + 1], 0x80 | 0x08);
        assert_eq!(decode(&coded).unwrap().0, img);
    }

    #[test]
    fn region_partial_only_suffix_selector_roundtrip() {
        let (w, h) = (512usize, 512usize);
        let mut samples = vec![0u16; w * h * 4];
        for y in 0..h {
            let ty = y % 16;
            let tiley = y / 16;
            for x in 0..w {
                let tx = x % 16;
                let tilex = x / 16;
                let t0 = ((tx * 53 + ty * 71 + 11
                    + tilex * 13
                    + tiley * 19)
                    & 255) as i32;
                let t1 = ((tx * 17 + ty * 31 + tx * ty * 3) & 255) as i32;
                let t2 = ((tx * 43 + ty * 29 + tx * ty * 7) & 255) as i32;
                let t3 = (tx * 23 + ty * 41 + tx * ty * 5 + 7) & 255;
                let dst = (y * w + x) * 4;
                samples[dst] = ((t0 + t1) & 255) as u16;
                samples[dst + 1] = t1 as u16;
                samples[dst + 2] = ((t2 + t1) & 255) as u16;
                samples[dst + 3] = t3 as u16;
            }
        }
        let img = ImageData {
            width: w as u32,
            height: h as u32,
            channels: 4,
            bits: 8,
            samples,
        };
        let coded = encode(&img, EncodeOptions::default(), "png").unwrap();
        let header = read_header(&coded).unwrap();
        assert_ne!(header.feature_mask & REGION_COPY_FEATURE, 0);
        assert_eq!(coded[HEADER_LEN], 0);
        assert_eq!(coded[HEADER_LEN + 1], 0x80 | 14);
        assert_eq!(decode(&coded).unwrap().0, img);
    }

    #[test]
    fn region_fixed_pair_and_odd_full_maps_roundtrip() {
        let (cols, rows) = (8usize, 8usize);
        let mut modes = vec![0u8; cols * rows];
        for ty in 0..rows {
            for tx in 0..cols {
                let i = ty * cols + tx;
                if tx == 0 || ty == 0 {
                    continue;
                }
                let dir = ((tx + ty) & 1) as u8;
                modes[i] = match (tx + ty) % 3 {
                    0 => 1,
                    1 => region_partial_mode(0x0e, dir),
                    _ => region_partial_mode(0x07, dir),
                };
            }
        }
        let format = region_map_format(&modes, 4);
        assert_eq!(format, RegionMapFormat::FixedPair(0x07, 0x0e));
        let map = encode_region_map_with_format(&modes, cols, rows, format);
        assert_eq!(
            decode_region_map_with_format(&map, cols, rows, format).unwrap(),
            modes
        );
        let mut odd = vec![0u8; cols * rows];
        for ty in 1..rows {
            for tx in 1..cols {
                odd[ty * cols + tx] = if (tx + ty) % 2 == 0 {
                    1
                } else {
                    region_partial_mode(0x07, (tx & 1) as u8)
                };
            }
        }
        let format = region_map_format(&odd, 4);
        assert_eq!(format, RegionMapFormat::FixedFull(0x07));
        let map = encode_region_map_with_format(&odd, cols, rows, format);
        assert_eq!(
            decode_region_map_with_format(&map, cols, rows, format).unwrap(),
            odd
        );
        let mut reversed = vec![0u8; cols * rows];
        for ty in 1..rows {
            for tx in 1..cols {
                let dir = ((tx + ty) & 1) as u8;
                let mask = if (tx + ty) & 1 == 0 { 0x0c } else { 0x0e };
                reversed[ty * cols + tx] = region_partial_mode(mask, dir);
            }
        }
        let format = region_map_format(&reversed, 4);
        assert_eq!(format, RegionMapFormat::FixedPair(0x0c, 0x0e));
        let map = encode_region_map_with_format(&reversed, cols, rows, format);
        assert_eq!(
            decode_region_map_with_format(&map, cols, rows, format).unwrap(),
            reversed
        );
        let mut palette = vec![0u8; cols * rows];
        for ty in 1..rows {
            for tx in 1..cols {
                let dir = ((tx + ty) & 1) as u8;
                palette[ty * cols + tx] = match (tx + ty) % 5 {
                    0 => 1,
                    1 => region_partial_mode(0x08, dir),
                    2 => region_partial_mode(0x0a, dir),
                    3 => region_partial_mode(0x0c, dir),
                    _ => region_partial_mode(0x0e, dir),
                };
            }
        }
        let format = region_map_format(&palette, 4);
        assert_eq!(format, RegionMapFormat::FixedPalette(120));
        let map = encode_region_map_with_format(&palette, cols, rows, format);
        assert_eq!(
            decode_region_map_with_format(&map, cols, rows, format).unwrap(),
            palette
        );
        let mut triple = vec![0u8; cols * rows];
        for ty in 1..rows {
            for tx in 1..cols {
                let dir = ((tx + ty) & 1) as u8;
                triple[ty * cols + tx] = match (tx + ty) % 4 {
                    0 => 2,
                    1 => region_partial_mode(0x08, dir),
                    2 => region_partial_mode(0x0c, dir),
                    _ => region_partial_mode(0x0e, dir),
                };
            }
        }
        let format = region_map_format(&triple, 4);
        assert_eq!(format, RegionMapFormat::FixedTriple(0x08, 0x0c, 0x0e));
        let map = encode_region_map_with_format(&triple, cols, rows, format);
        assert_eq!(
            decode_region_map_with_format(&map, cols, rows, format).unwrap(),
            triple
        );
    }

    #[test]
    fn region_compact_gate_pair_and_triple_adoption() {
        let make = |kind: u8| -> ImageData {
            let (w, h) = if kind == 3 {
                (1024usize, 1024usize)
            } else {
                (512usize, 512usize)
            };
            let half = h / 2;
            let mut samples = vec![0u16; w * h * 4];
            for y in 0..h {
                let ty = y % 16;
                let tiley = y / 16;
                for x in 0..w {
                    let tx = x % 16;
                    let tilex = x / 16;
                    let b0 = ((tx * 53 + ty * 71 + 11) & 255) as i32;
                    let b1 = ((tx * 17 + ty * 31 + tx * ty * 3) & 255) as i32;
                    let b2 = ((tx * 43 + ty * 29 + tx * ty * 7) & 255) as i32;
                    let b3 = ((tx * 23 + ty * 41 + tx * ty * 5 + 7) & 255) as i32;
                    let (t0, t1, t2, t3) = match kind {
                        0 => (
                            if (128..256).contains(&y) {
                                (b0 + tilex as i32 * 13 + tiley as i32 * 19) & 255
                            } else if y >= 256 {
                                (b0 + tilex as i32 * 17 + tiley as i32 * 11) & 255
                            } else {
                                b0
                            },
                            if (128..256).contains(&y) {
                                (b1 + tilex as i32 * 29 + tiley as i32 * 31) & 255
                            } else {
                                b1
                            },
                            b2,
                            b3,
                        ),
                        1 => (
                            if y >= 256 {
                                (b0 + tilex as i32 * 13 + tiley as i32 * 19) & 255
                            } else {
                                b0
                            },
                            b1,
                            b2,
                            if (128..256).contains(&y) {
                                (b3 + tilex as i32 * 7 + tiley as i32 * 23) & 255
                            } else {
                                b3
                            },
                        ),
                        2 => (
                            if (128..256).contains(&y) {
                                (b0 + tilex as i32 * 13 + tiley as i32 * 19) & 255
                            } else if (256..384).contains(&y) {
                                (b0 + tilex as i32 * 17 + tiley as i32 * 11) & 255
                            } else if y >= 384 {
                                (b0 + tilex as i32 * 7 + tiley as i32 * 3) & 255
                            } else {
                                b0
                            },
                            if (128..256).contains(&y) {
                                (b1 + tilex as i32 * 29 + tiley as i32 * 31) & 255
                            } else if y >= 384 {
                                (b1 + tilex as i32 * 19 + tiley as i32 * 7) & 255
                            } else {
                                b1
                            },
                            if (128..256).contains(&y) {
                                (b2 + tilex as i32 * 23 + tiley as i32 * 13) & 255
                            } else {
                                b2
                            },
                            b3,
                        ),
                        4 => (
                            (b0 + tilex as i32 * 13 + tiley as i32 * 19) & 255,
                            b1,
                            (b2 + tilex as i32 * 23 + tiley as i32 * 13) & 255,
                            b3,
                        ),
                        _ => (
                            if y < half {
                                (b0 + tilex as i32 * 13 + tiley as i32 * 19) & 255
                            } else {
                                (b0 + tilex as i32 * 17 + tiley as i32 * 11) & 255
                            },
                            if y < half {
                                b1
                            } else {
                                (b1 + tilex as i32 * 29 + tiley as i32 * 31) & 255
                            },
                            b2,
                            255,
                        ),
                    };
                    let dst = (y * w + x) * 4;
                    samples[dst] = ((t0 + t1) & 255) as u16;
                    samples[dst + 1] = t1 as u16;
                    samples[dst + 2] = ((t2 + t1) & 255) as u16;
                    samples[dst + 3] = t3 as u16;
                }
            }
            ImageData {
                width: w as u32,
                height: h as u32,
                channels: 4,
                bits: 8,
                samples,
            }
        };
        for (kind, expected_code) in
            [(0u8, 32u8 + 14), (1, 15 + 14), (2, 48), (3, 32), (4, 10)]
        {
            let img = make(kind);
            let coded = encode(&img, EncodeOptions::default(), "png").unwrap();
            let header = read_header(&coded).unwrap();
            assert_ne!(header.feature_mask & REGION_COPY_FEATURE, 0);
            assert_eq!(coded[HEADER_LEN], 0);
            assert_eq!(
                coded[HEADER_LEN + 1],
                0x80 | expected_code,
                "kind {kind}"
            );
            assert_eq!(decode(&coded).unwrap().0, img);
        }
    }

    #[test]
    fn region_grid_phase_counts_match_reference_rgba() {
        for chn in [3usize, 4usize] {
            let (w, h) = (103usize, 71usize);
            let mut samples = vec![0u16; w * h * chn];
            let mut seed = 0x9e37_79b9u32;
            for v in samples.iter_mut() {
                seed = seed.wrapping_mul(1_664_525).wrapping_add(1_013_904_223);
                *v = ((seed >> 24) & 0xff) as u16;
            }
            for y in 5..40 {
                for x in 19..75 {
                    let src = (y * w + x - 16) * chn;
                    let dst = (y * w + x) * chn;
                    for ch in 0..chn {
                        samples[dst + ch] = samples[src + ch];
                    }
                }
            }
            for y in (37..67).rev() {
                for x in 4..90 {
                    let src = ((y - 16) * w + x) * chn;
                    let dst = (y * w + x) * chn;
                    for ch in 0..chn {
                        samples[dst + ch] = samples[src + ch];
                    }
                }
            }
            let img = ImageData {
                width: w as u32,
                height: h as u32,
                channels: chn as u8,
                bits: 8,
                samples,
            };
            assert_eq!(
                count_region_copy_phases(&img),
                region_phase_counts_reference(&img)
            );
        }
        // Non-repetitive RGBA should stay on the baseline path.
        let mut samples = vec![0u16; 64 * 64 * 4];
        let mut seed = 0x2468_ace1u32;
        for v in samples.iter_mut() {
            seed = seed.wrapping_mul(1_664_525).wrapping_add(1_013_904_223);
            *v = ((seed >> 24) & 0xff) as u16;
        }
        let img = ImageData {
            width: 64,
            height: 64,
            channels: 4,
            bits: 8,
            samples,
        };
        let coded = encode(&img, EncodeOptions::default(), "png").unwrap();
        let header = read_header(&coded).unwrap();
        assert_eq!(header.feature_mask & REGION_COPY_FEATURE, 0);
        assert_eq!(decode(&coded).unwrap().0, img);
    }

    #[test]
    fn orientation_transpose_roundtrips_and_identity_stays_baseline() {
        let (w, h) = (128u32, 96u32);
        let mut samples = Vec::with_capacity((w * h * 3) as usize);
        for y in 0..h as usize {
            for x in 0..w as usize {
                let v = ((x / 2) * 37 + y * 53 + (x / 2) * y * 7) & 0xff;
                samples.extend_from_slice(&[
                    v as u16,
                    ((v * 3 + 17) & 0xff) as u16,
                    ((v * 5 + y * 11) & 0xff) as u16,
                ]);
            }
        }
        let img = ImageData {
            width: w,
            height: h,
            channels: 3,
            bits: 8,
            samples,
        };
        let coded = encode(&img, EncodeOptions::default(), "png").unwrap();
        let header = read_header(&coded).unwrap();
        assert_ne!(header.feature_mask & FLAT_ORIENT_FEATURE, 0);
        assert_eq!((header.width, header.height), (w, h));
        let (back, decoded_header) = decode(&coded).unwrap();
        assert_eq!(back, img);
        assert_eq!(decoded_header.feature_mask, header.feature_mask);
        assert_eq!(coded[HEADER_LEN], 1);
        let mut bad = coded.clone();
        bad[HEADER_LEN] = 2;
        assert!(decode(&bad).is_err());

        let plain = rgb_image(96, 80);
        let coded = encode(&plain, EncodeOptions::default(), "png").unwrap();
        let header = read_header(&coded).unwrap();
        assert_eq!(header.feature_mask & FLAT_ORIENT_FEATURE, 0);
        assert_eq!(decode(&coded).unwrap().0, plain);
    }

    #[test]
    fn region_copy_map_roundtrips_and_small_maps_fall_back() {
        let (w, h) = (320u32, 320u32);
        let mut samples = Vec::with_capacity((w * h * 3) as usize);
        for y in 0..h as usize {
            for x in 0..w as usize {
                let lx = x % 16;
                let ly = y % 16;
                let v = ((lx * 37 + ly * 53 + lx * ly * 7) & 0xff) as u16;
                samples.extend_from_slice(&[
                    v,
                    ((v * 3 + 17) & 0xff) as u16,
                    ((v * 5 + ly as u16 * 11) & 0xff) as u16,
                ]);
            }
        }
        let img = ImageData {
            width: w,
            height: h,
            channels: 3,
            bits: 8,
            samples,
        };
        let coded = encode(&img, EncodeOptions::default(), "png").unwrap();
        let header = read_header(&coded).unwrap();
        assert_ne!(header.feature_mask & REGION_COPY_FEATURE, 0);
        assert_eq!(decode(&coded).unwrap().0, img);

        // A small map whose guaranteed savings cannot pay for its framing
        // must fall back to the ordinary model stream.
        let small = rgb_image(64, 64);
        let coded = encode(&small, EncodeOptions::default(), "png").unwrap();
        let header = read_header(&coded).unwrap();
        assert_eq!(header.feature_mask & REGION_COPY_FEATURE, 0);
        assert_eq!(decode(&coded).unwrap().0, small);
    }

    #[test]
    fn rejects_unsupported_encode_inputs_and_tuning() {
        let gray = ImageData {
            width: 8,
            height: 8,
            channels: 1,
            bits: 8,
            samples: vec![0; 64],
        };
        // Small non-structural grayscale is outside the current flat-top5 format.
        assert!(encode(&gray, EncodeOptions::default(), "pgm").is_err());
        let rgb = rgb_image(8, 8);
        assert!(encode(&rgb, EncodeOptions { color: ColorMode::None }, "png").is_err());
    }
}
