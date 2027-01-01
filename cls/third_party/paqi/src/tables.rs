//! Probability tables shared by the mixing model.
//!
//! All probabilities in the coder are 12 bit (0..4096). The mixer works in the
//! logistic (stretch) domain scaled by 256, i.e. `stretch(p) = ln(p/(1-p))*256`.

use std::sync::LazyLock;

pub const P_SCALE: i32 = 4096;
pub const STRETCH_SCALE: i32 = 256;

fn build_squash() -> [i16; 4096] {
    let mut t = [0i16; 4096];
    for (i, slot) in t.iter_mut().enumerate() {
        let x = i as f64 - 2048.0;
        let p = 4096.0 / (1.0 + libm::exp(-x / 256.0));
        *slot = p.round().clamp(1.0, 4095.0) as i16;
    }
    t
}

fn build_stretch() -> [i16; 4096] {
    let mut t = [0i16; 4096];
    for (p, slot) in t.iter_mut().enumerate() {
        let pf = p.clamp(1, 4095) as f64;
        let x = libm::log(pf / (4096.0 - pf)) * 256.0;
        *slot = x.round().clamp(-2047.0, 2047.0) as i16;
    }
    t
}

pub static SQUASH: LazyLock<[i16; 4096]> = LazyLock::new(build_squash);
pub static STRETCH: LazyLock<[i16; 4096]> = LazyLock::new(build_stretch);

fn build_stretch_padded() -> [i16; 4097] {
    let stretch = LazyLock::force(&STRETCH);
    let mut t = [0i16; 4097];
    let mut i = 0usize;
    while i <= 4096 {
        t[i] = stretch[i.clamp(1, 4095)];
        i += 1;
    }
    t
}

/// Flat-top5 padded stretch table: raw counter indices 0..=4096 map exactly to
/// the clamped 1..=4095 stretch lookup without a per-call branch.
pub static STRETCH_PADDED: LazyLock<[i16; 4097]> = LazyLock::new(build_stretch_padded);

fn build_flat_squash() -> [i16; 4096] {
    let mut t = [0i16; 4096];
    for (i, slot) in t.iter_mut().enumerate() {
        let x = i as f64 - 2048.0;
        let p = 4096.0 / (1.0 + libm::exp(-x / 244.0));
        *slot = p.round().clamp(1.0, 4095.0) as i16;
    }
    // Signed 12-bit saturation maps the low end to -2048; keep it
    // identical to the previous -2047 clamp entry.
    t[0] = t[1];
    t
}

fn build_flat_stretch() -> [i16; 4096] {
    let mut t = [0i16; 4096];
    for (p, slot) in t.iter_mut().enumerate() {
        let pf = p.clamp(1, 4095) as f64;
        let x = libm::log(pf / (4096.0 - pf)) * 244.0;
        *slot = x.round().clamp(-2047.0, 2047.0) as i16;
    }
    t
}

fn build_flat_stretch_padded() -> [i16; 4097] {
    let stretch = LazyLock::force(&FLAT_STRETCH);
    let mut t = [0i16; 4097];
    for i in 0..=4096usize {
        t[i] = stretch[i.clamp(1, 4095)];
    }
    t
}

fn build_flat_gate_logit() -> [i16; 4096] {
    let squash = LazyLock::force(&FLAT_SQUASH);
    let stretch = LazyLock::force(&FLAT_STRETCH);
    let mut t = [0i16; 4096];
    let mut i = 0usize;
    while i < 4096 {
        let p = (squash[i] as u16 as usize).min(4095);
        t[i] = stretch[p];
        i += 1;
    }
    t[0] = t[1];
    t
}

pub static FLAT_SQUASH: LazyLock<[i16; 4096]> = LazyLock::new(build_flat_squash);
pub static FLAT_STRETCH: LazyLock<[i16; 4096]> = LazyLock::new(build_flat_stretch);
pub static FLAT_STRETCH_PADDED: LazyLock<[i16; 4097]> = LazyLock::new(build_flat_stretch_padded);

fn build_flat_stretch_slot() -> [i16; 65536] {
    let stretch = LazyLock::force(&FLAT_STRETCH);
    let mut t = [0i16; 65536];
    let mut off = 0usize;
    while off < 65536 {
        t[off..off + 4096].copy_from_slice(&stretch[..]);
        off += 4096;
    }
    t
}

/// Flat-top5 compact-slot stretch table indexed by the full 16-bit packed
/// probability/count word so large-profile decode lookups need no mask.
pub static FLAT_STRETCH_SLOT: LazyLock<[i16; 65536]> = LazyLock::new(build_flat_stretch_slot);
pub static FLAT_GATE_LOGIT: LazyLock<[i16; 4096]> = LazyLock::new(build_flat_gate_logit);

pub(crate) const FLAT_L3_MIN: i32 = -10235;
pub(crate) const FLAT_L3_LEN: usize = 20471;
const fn build_flat_l3_clamp() -> [i16; 2 * FLAT_L3_LEN] {
    let mut t = [0i16; 2 * FLAT_L3_LEN];
    let mut i = 0usize;
    while i < FLAT_L3_LEN {
        let x = (FLAT_L3_MIN + i as i32) / 2;
        let c448 = if x < -448 {
            -448
        } else if x > 448 {
            448
        } else {
            x
        };
        let c640 = if x < -640 {
            -640
        } else if x > 640 {
            640
        } else {
            x
        };
        t[i] = c448 as i16;
        t[FLAT_L3_LEN + i] = c640 as i16;
        i += 1;
    }
    t
}

/// Exact combined output-gate logits clamped to both bit-position limits.
pub(crate) static FLAT_L3_CLAMP: [i16; 2 * FLAT_L3_LEN] = build_flat_l3_clamp();

/// Map a logit (scaled by 256) to a 12 bit probability.
#[inline]
pub fn squash(x: i32) -> i32 {
    SQUASH[(x.clamp(-2047, 2047) + 2048) as usize] as i32
}

/// Map a 12 bit probability to a logit scaled by 256.
#[inline]
pub fn stretch(p: i32) -> i32 {
    STRETCH[p.clamp(0, 4095) as usize] as i32
}

/// 4-bit logarithmic quantiser for 8 bit sample values.
#[inline]
pub fn quant(v: u32) -> u32 {
    if v < 8 {
        v
    } else {
        let b = 31 - v.leading_zeros(); // 3..7 for v in 8..255
        (8 + 2 * (b - 3) + ((v >> (b - 1)) & 1)).min(15)
    }
}

/// Hint a cache line into L1 for a soon-to-be-accessed 32-bit slot.
#[inline(always)]
pub(crate) fn prefetch_l1_ptr(ptr: *const u32) {
    #[cfg(target_arch = "aarch64")]
    unsafe {
        core::arch::asm!(
            "prfm pldl1keep, [{0}]",
            in(reg) ptr,
            options(nostack, preserves_flags)
        );
    }
    #[cfg(target_arch = "x86_64")]
    unsafe {
        core::arch::x86_64::_mm_prefetch(
            ptr as *const i8,
            core::arch::x86_64::_MM_HINT_T0,
        );
    }
    #[cfg(not(any(target_arch = "aarch64", target_arch = "x86_64")))]
    let _ = ptr;
}

/// L1 prefetch hint without a compiler memory clobber.
#[inline(always)]
pub(crate) fn prefetch_l1_ptr_nomem(ptr: *const u32) {
    #[cfg(target_arch = "aarch64")]
    unsafe {
        core::arch::asm!(
            "prfm pldl1keep, [{0}]",
            in(reg) ptr,
            options(nostack, preserves_flags, nomem)
        );
    }
    #[cfg(target_arch = "x86_64")]
    unsafe {
        core::arch::x86_64::_mm_prefetch(
            ptr as *const i8,
            core::arch::x86_64::_MM_HINT_T0,
        );
    }
    #[cfg(not(any(target_arch = "aarch64", target_arch = "x86_64")))]
    let _ = ptr;
}

/// A 256 entry table version of [`quant`], cheaper in inner loops.
pub static QUANT8: LazyLock<[u8; 256]> = LazyLock::new(|| {
    let mut t = [0u8; 256];
    for (v, slot) in t.iter_mut().enumerate() {
        *slot = quant(v as u32) as u8;
    }
    t
});

#[inline]
pub fn q8(v: u32) -> u32 {
    QUANT8[(v & 255) as usize] as u32
}

/// Quantise a signed gradient into a 4 bit code (sign + magnitude bucket).
#[inline]
const fn grad_code(d: i32) -> u32 {
    let a = d.unsigned_abs();
    let m = match a {
        0 => 0,
        1 => 1,
        2 => 2,
        3..=4 => 3,
        5..=7 => 4,
        8..=15 => 5,
        16..=31 => 6,
        _ => 7,
    };
    m | ((d < 0) as u32) << 3
}

/// Scalar form, valid for any `i32` difference (out-of-range callers use the
/// branch chain below).
#[inline]
pub fn grad(d: i32) -> u32 {
    grad_code(d)
}

/// Lookup form for byte differences in `-255..=255`, the only range the pixel
/// model produces. Bit-identical to [`grad`] in range; other inputs fall back.
const fn build_grad_signed() -> [u8; 511] {
    let mut t = [0u8; 511];
    let mut i = 0usize;
    while i < 511 {
        t[i] = grad_code(i as i32 - 255) as u8;
        i += 1;
    }
    t
}

pub(crate) static GRAD_SIGNED: [u8; 511] = build_grad_signed();

#[inline]
pub fn grad8(d: i32) -> u32 {
    if (-255..=255).contains(&d) {
        unsafe { *GRAD_SIGNED.get_unchecked((d + 255) as usize) as u32 }
    } else {
        grad(d)
    }
}

#[inline(always)]
pub fn grad8_byte(d: i32) -> u32 {
    debug_assert!((-128..=127).contains(&d));
    unsafe { *GRAD_SIGNED.get_unchecked((d + 255) as usize) as u32 }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn squash_stretch_roundtrip() {
        for p in (1..4095).step_by(7) {
            let x = stretch(p);
            let q = squash(x);
            assert!((p - q).abs() <= 2, "p={p} q={q}");
        }
    }

    #[test]
    fn grad_lookup_matches_branch_form() {
        for d in -1024..=1024 {
            assert_eq!(grad8(d), grad(d), "d={d}");
        }
        for d in -128..=127 {
            assert_eq!(grad8_byte(d), grad(d), "d={d}");
        }
    }

    #[test]
    fn quant_monotonic() {
        let mut last = 0;
        for v in 0..256u32 {
            let q = quant(v);
            assert!(q >= last, "quant not monotonic at {v}");
            assert!(q < 16);
            last = q;
        }
    }

    #[test]
    fn quant_matches_table() {
        for v in 0..256usize {
            assert_eq!(QUANT8[v] as u32, quant(v as u32));
        }
    }
}
