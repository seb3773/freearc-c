//! Compact 16-bit probability counters for the flat compact profile.
//!
//! Each slot packs a 12-bit probability and a 4-bit observation count. The
//! probability update follows a count-scheduled exponential moving average
//! with round-to-nearest steps so the smaller field does not stall in a
//! truncation dead zone.

pub const SCHED_LARGE: [u8; 16] = [
    254, 254, 254, 254, 254, 253, 253, 253, 253, 253, 253, 253, 253, 253, 253, 251,
];
pub const SCHED_SMALL: [u8; 16] = [
    255, 255, 255, 254, 254, 254, 254, 254, 253, 253, 253, 253, 253, 253, 253, 251,
];
/// Per-image configuration menu for compact counter adaptation:
/// fast-update preset (shifts 1,1 then 2 through count 7).
pub const SCHED_FAST: [u8; 16] = [
    255, 255, 254, 254, 254, 254, 254, 254, 253, 253, 253, 253, 253, 253, 253, 251,
];
/// Very fast initial adaptation for low-entropy/flat graphics.
pub const SCHED_VERY_FAST: [u8; 16] = [
    255, 255, 255, 255, 255, 255, 255, 255, 254, 254, 254, 254, 254, 254, 254, 251,
];
/// Slow adaptation preset for high-entropy channels.
pub const SCHED_SLOW: [u8; 16] = [
    253, 253, 253, 253, 253, 253, 253, 253, 253, 253, 253, 253, 253, 253, 253, 251,
];

#[cfg(target_os = "linux")]
struct SlotStorage {
    ptr: *mut u16,
    len: usize,
}

#[cfg(target_os = "linux")]
impl SlotStorage {
    fn new_uninit(len: usize) -> Self {
        const ALIGN: usize = 2 * 1024 * 1024;
        let layout = std::alloc::Layout::from_size_align(len * 2, ALIGN).unwrap();
        let ptr = unsafe { std::alloc::alloc(layout) } as *mut u16;
        if ptr.is_null() {
            std::alloc::handle_alloc_error(layout);
        }
        Self { ptr, len }
    }
}

#[cfg(target_os = "linux")]
impl Drop for SlotStorage {
    fn drop(&mut self) {
        const ALIGN: usize = 2 * 1024 * 1024;
        let layout = std::alloc::Layout::from_size_align(self.len * 2, ALIGN).unwrap();
        unsafe { std::alloc::dealloc(self.ptr as *mut u8, layout) };
    }
}

#[cfg(target_os = "linux")]
impl std::ops::Deref for SlotStorage {
    type Target = [u16];
    fn deref(&self) -> &[u16] {
        unsafe { std::slice::from_raw_parts(self.ptr, self.len) }
    }
}

#[cfg(target_os = "linux")]
impl std::ops::DerefMut for SlotStorage {
    fn deref_mut(&mut self) -> &mut [u16] {
        unsafe { std::slice::from_raw_parts_mut(self.ptr, self.len) }
    }
}

pub struct Compact16 {
    #[cfg(target_os = "linux")]
    slots: SlotStorage,
    #[cfg(not(target_os = "linux"))]
    slots: Vec<u16>,
    mask: usize,
    pub(crate) sched: &'static [u8; 16],
}

#[cfg(target_arch = "aarch64")]
macro_rules! st1_lane_u16 {
    (0, $p:expr, $v:expr) => {
        vst1q_lane_u16::<0>($p, $v)
    };
    (1, $p:expr, $v:expr) => {
        core::arch::asm!(
            "st1 {{v0.h}}[1], [{0}]",
            in(reg) $p,
            in("v0") $v,
            options(nostack, preserves_flags)
        )
    };
    (2, $p:expr, $v:expr) => {
        core::arch::asm!(
            "st1 {{v0.h}}[2], [{0}]",
            in(reg) $p,
            in("v0") $v,
            options(nostack, preserves_flags)
        )
    };
    (3, $p:expr, $v:expr) => {
        core::arch::asm!(
            "st1 {{v0.h}}[3], [{0}]",
            in(reg) $p,
            in("v0") $v,
            options(nostack, preserves_flags)
        )
    };
    (4, $p:expr, $v:expr) => {
        core::arch::asm!(
            "st1 {{v0.h}}[4], [{0}]",
            in(reg) $p,
            in("v0") $v,
            options(nostack, preserves_flags)
        )
    };
    (5, $p:expr, $v:expr) => {
        core::arch::asm!(
            "st1 {{v0.h}}[5], [{0}]",
            in(reg) $p,
            in("v0") $v,
            options(nostack, preserves_flags)
        )
    };
    (6, $p:expr, $v:expr) => {
        core::arch::asm!(
            "st1 {{v0.h}}[6], [{0}]",
            in(reg) $p,
            in("v0") $v,
            options(nostack, preserves_flags)
        )
    };
    (7, $p:expr, $v:expr) => {
        core::arch::asm!(
            "st1 {{v0.h}}[7], [{0}]",
            in(reg) $p,
            in("v0") $v,
            options(nostack, preserves_flags)
        )
    };
}

#[cfg(target_arch = "aarch64")]
#[inline(always)]
unsafe fn st1_lanes2(
    out: std::arch::aarch64::uint16x8_t,
    p0: *mut u16, p1: *mut u16,
) {
    core::arch::asm!(
            "st1 {{v0.h}}[0], [{p0}]",
            "st1 {{v0.h}}[1], [{p1}]",
        in("v0") out,
        p0 = in(reg) p0, p1 = in(reg) p1,
        options(nostack, preserves_flags)
    );
}

#[cfg(target_arch = "aarch64")]
#[inline(always)]
unsafe fn st1_lanes3(
    out: std::arch::aarch64::uint16x8_t,
    p0: *mut u16, p1: *mut u16, p2: *mut u16,
) {
    core::arch::asm!(
            "st1 {{v0.h}}[0], [{p0}]",
            "st1 {{v0.h}}[1], [{p1}]",
            "st1 {{v0.h}}[2], [{p2}]",
        in("v0") out,
        p0 = in(reg) p0, p1 = in(reg) p1, p2 = in(reg) p2,
        options(nostack, preserves_flags)
    );
}

#[cfg(target_arch = "aarch64")]
#[inline(always)]
unsafe fn st1_lanes5(
    out: std::arch::aarch64::uint16x8_t,
    p0: *mut u16, p1: *mut u16, p2: *mut u16, p3: *mut u16, p4: *mut u16,
) {
    core::arch::asm!(
            "st1 {{v0.h}}[0], [{p0}]",
            "st1 {{v0.h}}[1], [{p1}]",
            "st1 {{v0.h}}[2], [{p2}]",
            "st1 {{v0.h}}[3], [{p3}]",
            "st1 {{v0.h}}[4], [{p4}]",
        in("v0") out,
        p0 = in(reg) p0, p1 = in(reg) p1, p2 = in(reg) p2, p3 = in(reg) p3, p4 = in(reg) p4,
        options(nostack, preserves_flags)
    );
}

#[cfg(target_arch = "aarch64")]
#[inline(always)]
unsafe fn st1_lanes6(
    out: std::arch::aarch64::uint16x8_t,
    p0: *mut u16, p1: *mut u16, p2: *mut u16, p3: *mut u16, p4: *mut u16, p5: *mut u16,
) {
    core::arch::asm!(
            "st1 {{v0.h}}[0], [{p0}]",
            "st1 {{v0.h}}[1], [{p1}]",
            "st1 {{v0.h}}[2], [{p2}]",
            "st1 {{v0.h}}[3], [{p3}]",
            "st1 {{v0.h}}[4], [{p4}]",
            "st1 {{v0.h}}[5], [{p5}]",
        in("v0") out,
        p0 = in(reg) p0, p1 = in(reg) p1, p2 = in(reg) p2, p3 = in(reg) p3, p4 = in(reg) p4, p5 = in(reg) p5,
        options(nostack, preserves_flags)
    );
}

#[cfg(target_arch = "aarch64")]
#[inline(always)]
unsafe fn bit_select_u16(
    mask: std::arch::aarch64::uint16x8_t,
    a: std::arch::aarch64::uint16x8_t,
    b: std::arch::aarch64::uint16x8_t,
) -> std::arch::aarch64::uint16x8_t {
    let mut d = b;
    core::arch::asm!(
        "bit {d:v}.16b, {a:v}.16b, {m:v}.16b",
        d = inout(vreg) d,
        a = in(vreg) a,
        m = in(vreg) mask,
        options(pure, nomem, nostack, preserves_flags)
    );
    d
}

impl Compact16 {
    pub fn new(bits: u32) -> Self {
        Self::new_sched(bits, &SCHED_LARGE)
    }

    pub fn new_sched(bits: u32, sched: &'static [u8; 16]) -> Self {
        Self::new_sched_min(bits, sched, 8)
    }

    /// Tiny placeholder table for unused small-profile slots.
    pub fn new_sched_min(bits: u32, sched: &'static [u8; 16], min_bits: u32) -> Self {
        let bits = bits.clamp(min_bits, 25);
        let size = 1usize << bits;
        #[cfg(target_os = "linux")]
        let slots = SlotStorage::new_uninit(size);
        #[cfg(target_os = "linux")]
        unsafe {
            crate::hint_huge_pages(slots.ptr as *mut u8, size * 2);
        }
        #[cfg(not(target_os = "linux"))]
        let mut slots: Vec<u16> = Vec::with_capacity(size);
        unsafe {
            #[cfg(target_os = "linux")]
            let ptr = slots.ptr;
            #[cfg(not(target_os = "linux"))]
            let ptr = slots.as_mut_ptr();
            #[cfg(target_arch = "aarch64")]
            {
                use std::arch::aarch64::*;
                let pat = vdupq_n_u16(2048);
                let mut i = 0usize;
                while i + 32 <= size {
                    vst1q_u16(ptr.add(i), pat);
                    vst1q_u16(ptr.add(i + 8), pat);
                    vst1q_u16(ptr.add(i + 16), pat);
                    vst1q_u16(ptr.add(i + 24), pat);
                    i += 32;
                }
                while i + 8 <= size {
                    vst1q_u16(ptr.add(i), pat);
                    i += 8;
                }
                while i < size {
                    *ptr.add(i) = 2048;
                    i += 1;
                }
            }
            #[cfg(not(target_arch = "aarch64"))]
            {
                let mut i = 0usize;
                while i + 4 <= size {
                    let p = ptr.add(i) as *mut u64;
                    *p = 0x0800_0800_0800_0800u64;
                    i += 4;
                }
                while i < size {
                    *ptr.add(i) = 2048;
                    i += 1;
                }
            }
            #[cfg(not(target_os = "linux"))]
            slots.set_len(size);
        }
        Self { slots, mask: size - 1, sched }
    }

    #[inline(always)]
    pub fn mask(&self) -> usize {
        self.mask
    }
    #[inline(always)]
    pub fn slots_ptr(&self) -> *const u16 {
        self.slots.as_ptr()
    }
    #[inline(always)]
    pub fn slots_ptr_mut(&mut self) -> *mut u16 {
        self.slots.as_mut_ptr()
    }

    #[inline(always)]
    pub fn raw_premasked(&self, idx: usize) -> usize {
        (unsafe { *self.slots.get_unchecked(idx) } & 0x0fff) as usize
    }

    #[inline(always)]
    pub fn prefetch_premasked<const SMALL: bool>(&self, idx: usize) {
        debug_assert!(idx < self.slots.len());
        let ptr = unsafe { self.slots.as_ptr().add(idx) as *const u32 };
        if SMALL {
            crate::tables::prefetch_l1_ptr(ptr);
        } else {
            crate::tables::prefetch_l1_ptr_nomem(ptr);
        }
    }

    #[inline(always)]
    pub fn update(&mut self, idx: usize, bit: u32) {
        let s = unsafe { *self.slots.get_unchecked(idx) };
        let p = (s & 0x0fff) as i32;
        let n1 = (s >> 12) as u32 + 1;
        let shift = 32 - n1.leading_zeros();
        let target = (bit as i32) * 4095;
        let round = 1 << (shift - 1);
        let np = (p + ((target - p + round) >> shift)) as u16;
        let nn = if n1 < 15 { n1 as u16 } else { 15 };
        unsafe {
            *self.slots.get_unchecked_mut(idx) = np | (nn << 12);
        }
    }

    /// Mode-7 schedule: slightly slower adaptation at counts 3 and 8.
    #[inline(always)]
    pub fn update_alt(&mut self, idx: usize, bit: u32) {
        const SHIFT_ALT_PACKED: u64 = 0x5444_4443_3333_2221;
        self.update_packed(idx, bit, SHIFT_ALT_PACKED);
    }

    /// Mode-8 schedule: slower initial updates and flat shift-3 adaptation
    /// through count 14, with the final shift-5 step at saturation.
    #[inline(always)]
    pub fn update_alt2(&mut self, idx: usize, bit: u32) {
        let s = unsafe { *self.slots.get_unchecked(idx) };
        unsafe {
            *self.slots.get_unchecked_mut(idx) =
                Self::update_alt2_value_sched(s, bit != 0, self.sched);
        }
    }

    /// Vectorised pair update on two separate compact tables.
    #[inline(always)]
    pub fn update_pair_at(
        a: &mut Self,
        b: &mut Self,
        ia: usize,
        ib: usize,
        bit: bool,
    ) {
        #[cfg(target_arch = "aarch64")]
        unsafe {
            use std::arch::aarch64::*;
            let sched = a.sched;
            let pa = a.slots.as_mut_ptr();
            let pb = b.slots.as_mut_ptr();
            let mut s = vdupq_n_u16(0);
            s = vld1q_lane_u16::<0>(pa.add(ia), s);
            s = vld1q_lane_u16::<1>(pb.add(ib), s);
            let out = Self::update_alt2_vec(s, (bit as u16) * 4095, sched);
            st1_lane_u16!(0, pa.add(ia), out);
            st1_lane_u16!(1, pb.add(ib), out);
        }
        #[cfg(not(target_arch = "aarch64"))]
        {
            a.update_alt2_at(ia, bit);
            b.update_alt2_at(ib, bit);
        }
    }

    /// Update one indexed slot with the mode-8 compact schedule.
    #[inline(always)]
    pub fn update_alt2_at(&mut self, idx: usize, bit: bool) {
        const SHIFT_TBL: [u8; 16] = [2, 2, 2, 2, 2, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 5];
        let s = unsafe { *self.slots.get_unchecked(idx) };
        let p = (s & 0x0fff) as i32;
        let n = (s >> 12) as usize;
        let shift = unsafe { *SHIFT_TBL.get_unchecked(n) } as i32;
        let target = (bit as i32) * 4095;
        let round = 1 << (shift - 1);
        let np = (p + ((target - p + round) >> shift)) as u16;
        let nn = (n + 1).min(15) as u16;
        unsafe {
            *self.slots.get_unchecked_mut(idx) = np | (nn << 12);
        }
    }

    #[inline(always)]
    pub fn update_alt2_value(s: u16, bit: bool) -> u16 {
        Self::update_alt2_value_sched(s, bit, &SCHED_LARGE)
    }

    #[inline(always)]
    pub fn update_alt2_value_sched(s: u16, bit: bool, sched: &[u8; 16]) -> u16 {
        let p = (s & 0x0fff) as i32;
        let n = (s >> 12) as u32;
        let shift = (sched[n as usize] as i8).unsigned_abs() as i32;
        let target = (bit as i32) * 4095;
        let round = 1 << (shift - 1);
        let np = (p + ((target - p + round) >> shift)) as u16;
        let nn = (n + 1).min(15) as u16;
        np | (nn << 12)
    }

    #[inline(always)]
    fn update_packed(&mut self, idx: usize, bit: u32, packed: u64) {
        let s = unsafe { *self.slots.get_unchecked(idx) };
        let p = (s & 0x0fff) as i32;
        let n = (s >> 12) as u32;
        let shift = ((packed >> (n * 4)) & 0x0f) as u32;
        let target = (bit as i32) * 4095;
        let round = 1 << (shift - 1);
        let np = (p + ((target - p + round) >> shift)) as u16;
        let nn = (n + 1).min(15) as u16;
        unsafe {
            *self.slots.get_unchecked_mut(idx) = np | (nn << 12);
        }
    }

    /// Shared NEON arithmetic for the mode-8/9/10 compact schedule.
    #[cfg(target_arch = "aarch64")]
    #[inline(always)]
    unsafe fn update_alt2_vec(
        s: std::arch::aarch64::uint16x8_t,
        target: u16,
        sched: &[u8; 16],
    ) -> std::arch::aarch64::uint16x8_t {
        use std::arch::aarch64::*;
        let one = vdupq_n_u16(1);
        let p = vandq_u16(s, vdupq_n_u16(0x0fff));
        let n = vshrq_n_u16::<12>(s);
        let tbl = vld1q_u8(sched.as_ptr());
        let idx = vreinterpretq_u8_u16(n);
        let sh8 = vqtbl1q_u8(tbl, idx);
        let shift_i = vreinterpretq_s16_u8(sh8);
        let ti = vreinterpretq_s16_u16(vdupq_n_u16(target));
        let pi = vreinterpretq_s16_u16(p);
        let diff = vsubq_s16(ti, pi);
        let delta = vrshlq_s16(diff, shift_i);
        let np = vreinterpretq_u16_s16(vaddq_s16(pi, delta));
        // Saturating +0x1000 advances the 4-bit count without touching p;
        // masking to 0xf000 recovers min(n + 1, 15) << 12 exactly.
        let hi = vandq_u16(
            vqaddq_u16(s, vdupq_n_u16(0x1000)),
            vdupq_n_u16(0xf000),
        );
        vorrq_u16(np, hi)
    }

    /// Decode-side compact update using a single in-place BIT select for the
    /// saturated count nibble.
    #[cfg(target_arch = "aarch64")]
    #[inline(always)]
    unsafe fn update_alt2_vec_dec(
        s: std::arch::aarch64::uint16x8_t,
        target: u16,
        sched: &[u8; 16],
    ) -> std::arch::aarch64::uint16x8_t {
        use std::arch::aarch64::*;
        let p = vandq_u16(s, vdupq_n_u16(0x0fff));
        let n = vshrq_n_u16::<12>(s);
        let tbl = vld1q_u8(sched.as_ptr());
        let idx = vreinterpretq_u8_u16(n);
        let sh8 = vqtbl1q_u8(tbl, idx);
        let shift_i = vreinterpretq_s16_u8(sh8);
        let ti = vreinterpretq_s16_u16(vdupq_n_u16(target));
        let pi = vreinterpretq_s16_u16(p);
        let diff = vsubq_s16(ti, pi);
        let delta = vrshlq_s16(diff, shift_i);
        let np = vreinterpretq_u16_s16(vaddq_s16(pi, delta));
        // Saturating +0x1000 advances the 4-bit count without touching p;
        // masking to 0xf000 recovers min(n + 1, 15) << 12 exactly.
        let hi = vqaddq_u16(s, vdupq_n_u16(0x1000));
        bit_select_u16(vdupq_n_u16(0xf000), hi, np)
    }

    /// Vectorised update of five compact contexts.
    #[inline(always)]
    pub unsafe fn update_alt2_five(ct: &mut [Compact16], idx: *const usize, target: u16) {
        #[cfg(target_arch = "aarch64")]
        {
            use std::arch::aarch64::*;
            debug_assert!(ct.len() >= 5);
            let base = ct.as_mut_ptr();
            let sched = (*base).sched;
            let p0 = (*base).slots.as_mut_ptr();
            let p1 = (*base.add(1)).slots.as_mut_ptr();
            let p2 = (*base.add(2)).slots.as_mut_ptr();
            let p3 = (*base.add(3)).slots.as_mut_ptr();
            let p4 = (*base.add(4)).slots.as_mut_ptr();
            let i0 = *idx.add(0);
            let i1 = *idx.add(1);
            let i2 = *idx.add(2);
            let i3 = *idx.add(3);
            let i4 = *idx.add(4);
            let mut s = vdupq_n_u16(0);
            s = vld1q_lane_u16::<0>(p0.add(i0), s);
            s = vld1q_lane_u16::<1>(p1.add(i1), s);
            s = vld1q_lane_u16::<2>(p2.add(i2), s);
            s = vld1q_lane_u16::<3>(p3.add(i3), s);
            s = vld1q_lane_u16::<4>(p4.add(i4), s);
            let out = Self::update_alt2_vec(s, target, sched);
            st1_lane_u16!(0, p0.add(i0), out);
            st1_lane_u16!(1, p1.add(i1), out);
            st1_lane_u16!(2, p2.add(i2), out);
            st1_lane_u16!(3, p3.add(i3), out);
            st1_lane_u16!(4, p4.add(i4), out);
        }
        #[cfg(not(target_arch = "aarch64"))]
        {
            for a in 0..5 {
                let i = *idx.add(a);
                let s = *ct[a].slots.get_unchecked(i);
                *ct[a].slots.get_unchecked_mut(i) =
                    Compact16::update_alt2_value(s, target == 4095);
            }
        }
    }

    #[inline(always)]
    pub unsafe fn update_alt2_five_ptrs(
        ptrs: *const *mut u16,
        idx: *const u32,
        target: u16,
        sched: &[u8; 16],
    ) {
        #[cfg(target_arch = "aarch64")]
        {
            use std::arch::aarch64::*;
            let p0 = *ptrs.add(0);
            let p1 = *ptrs.add(1);
            let p2 = *ptrs.add(2);
            let p3 = *ptrs.add(3);
            let p4 = *ptrs.add(4);
            let i0 = *idx.add(0) as usize;
            let i1 = *idx.add(1) as usize;
            let i2 = *idx.add(2) as usize;
            let i3 = *idx.add(3) as usize;
            let i4 = *idx.add(4) as usize;
            let mut s = vdupq_n_u16(0);
            s = vld1q_lane_u16::<0>(p0.add(i0), s);
            s = vld1q_lane_u16::<1>(p1.add(i1), s);
            s = vld1q_lane_u16::<2>(p2.add(i2), s);
            s = vld1q_lane_u16::<3>(p3.add(i3), s);
            s = vld1q_lane_u16::<4>(p4.add(i4), s);
            let out = Self::update_alt2_vec(s, target, sched);
            st1_lane_u16!(0, p0.add(i0), out);
            st1_lane_u16!(1, p1.add(i1), out);
            st1_lane_u16!(2, p2.add(i2), out);
            st1_lane_u16!(3, p3.add(i3), out);
            st1_lane_u16!(4, p4.add(i4), out);
        }
        #[cfg(not(target_arch = "aarch64"))]
        {
            for k in 0..5usize {
                let p = *ptrs.add(k);
                let i = *idx.add(k) as usize;
                let s = *p.add(i);
                *p.add(i) = Self::update_alt2_value_sched(s, target == 4095, sched);
            }
        }
    }

    #[inline(always)]
    pub unsafe fn update_alt2_five_one_ptrs(
        ptrs: *const *mut u16,
        extra: *mut u16,
        idx: *const u32,
        ie: usize,
        target: u16,
        sched: &[u8; 16],
    ) {
        #[cfg(target_arch = "aarch64")]
        {
            use std::arch::aarch64::*;
            let p0 = *ptrs.add(0);
            let p1 = *ptrs.add(1);
            let p2 = *ptrs.add(2);
            let p3 = *ptrs.add(3);
            let p4 = *ptrs.add(4);
            let i0 = *idx.add(0) as usize;
            let i1 = *idx.add(1) as usize;
            let i2 = *idx.add(2) as usize;
            let i3 = *idx.add(3) as usize;
            let i4 = *idx.add(4) as usize;
            let mut s = vdupq_n_u16(0);
            s = vld1q_lane_u16::<0>(p0.add(i0), s);
            s = vld1q_lane_u16::<1>(p1.add(i1), s);
            s = vld1q_lane_u16::<2>(p2.add(i2), s);
            s = vld1q_lane_u16::<3>(p3.add(i3), s);
            s = vld1q_lane_u16::<4>(p4.add(i4), s);
            s = vld1q_lane_u16::<5>(extra.add(ie), s);
            let out = Self::update_alt2_vec(s, target, sched);
            st1_lane_u16!(0, p0.add(i0), out);
            st1_lane_u16!(1, p1.add(i1), out);
            st1_lane_u16!(2, p2.add(i2), out);
            st1_lane_u16!(3, p3.add(i3), out);
            st1_lane_u16!(4, p4.add(i4), out);
            st1_lane_u16!(5, extra.add(ie), out);
        }
        #[cfg(not(target_arch = "aarch64"))]
        {
            for k in 0..5usize {
                let p = *ptrs.add(k);
                let i = *idx.add(k) as usize;
                let s = *p.add(i);
                *p.add(i) = Self::update_alt2_value_sched(s, target == 4095, sched);
            }
            let s = *extra.add(ie);
            *extra.add(ie) = Self::update_alt2_value_sched(s, target == 4095, sched);
        }
    }

    #[inline(always)]
    pub unsafe fn update_alt2_five_three_ptrs(
        ct: *const *mut u16,
        ext: *const *mut u16,
        idx: *const u32,
        ie: *const u32,
        target: u16,
        sched: &[u8; 16],
    ) {
        #[cfg(target_arch = "aarch64")]
        {
            use std::arch::aarch64::*;
            let p0 = *ct.add(0);
            let p1 = *ct.add(1);
            let p2 = *ct.add(2);
            let p3 = *ct.add(3);
            let p4 = *ct.add(4);
            let p5 = *ext.add(0);
            let p6 = *ext.add(1);
            let p7 = *ext.add(2);
            let i0 = *idx.add(0) as usize;
            let i1 = *idx.add(1) as usize;
            let i2 = *idx.add(2) as usize;
            let i3 = *idx.add(3) as usize;
            let i4 = *idx.add(4) as usize;
            let i5 = *ie.add(0) as usize;
            let i6 = *ie.add(1) as usize;
            let i7 = *ie.add(2) as usize;
            let mut s = vdupq_n_u16(0);
            s = vld1q_lane_u16::<0>(p0.add(i0), s);
            s = vld1q_lane_u16::<1>(p1.add(i1), s);
            s = vld1q_lane_u16::<2>(p2.add(i2), s);
            s = vld1q_lane_u16::<3>(p3.add(i3), s);
            s = vld1q_lane_u16::<4>(p4.add(i4), s);
            s = vld1q_lane_u16::<5>(p5.add(i5), s);
            s = vld1q_lane_u16::<6>(p6.add(i6), s);
            s = vld1q_lane_u16::<7>(p7.add(i7), s);
            let out = Self::update_alt2_vec(s, target, sched);
            st1_lane_u16!(0, p0.add(i0), out);
            st1_lane_u16!(1, p1.add(i1), out);
            st1_lane_u16!(2, p2.add(i2), out);
            st1_lane_u16!(3, p3.add(i3), out);
            st1_lane_u16!(4, p4.add(i4), out);
            st1_lane_u16!(5, p5.add(i5), out);
            st1_lane_u16!(6, p6.add(i6), out);
            st1_lane_u16!(7, p7.add(i7), out);
        }
        #[cfg(not(target_arch = "aarch64"))]
        {
            for k in 0..5usize {
                let p = *ct.add(k);
                let i = *idx.add(k) as usize;
                let s = *p.add(i);
                *p.add(i) = Self::update_alt2_value_sched(s, target == 4095, sched);
            }
            for k in 0..3usize {
                let p = *ext.add(k);
                let i = *ie.add(k) as usize;
                let s = *p.add(i);
                *p.add(i) = Self::update_alt2_value_sched(s, target == 4095, sched);
            }
        }
    }

    #[inline(always)]
    pub unsafe fn update_alt2_three_one_ptrs(
        ext: *const *mut u16,
        extra: *mut u16,
        ie: *const u32,
        ix: usize,
        target: u16,
        sched: &[u8; 16],
    ) {
        #[cfg(target_arch = "aarch64")]
        {
            use std::arch::aarch64::*;
            let p0 = *ext.add(0);
            let p1 = *ext.add(1);
            let p2 = *ext.add(2);
            let i0 = *ie.add(0) as usize;
            let i1 = *ie.add(1) as usize;
            let i2 = *ie.add(2) as usize;
            let mut s = vdupq_n_u16(0);
            s = vld1q_lane_u16::<0>(p0.add(i0), s);
            s = vld1q_lane_u16::<1>(p1.add(i1), s);
            s = vld1q_lane_u16::<2>(p2.add(i2), s);
            s = vld1q_lane_u16::<3>(extra.add(ix), s);
            let out = Self::update_alt2_vec(s, target, sched);
            st1_lane_u16!(0, p0.add(i0), out);
            st1_lane_u16!(1, p1.add(i1), out);
            st1_lane_u16!(2, p2.add(i2), out);
            st1_lane_u16!(3, extra.add(ix), out);
        }
        #[cfg(not(target_arch = "aarch64"))]
        {
            for k in 0..3usize {
                let p = *ext.add(k);
                let i = *ie.add(k) as usize;
                let s = *p.add(i);
                *p.add(i) = Self::update_alt2_value_sched(s, target == 4095, sched);
            }
            let s = *extra.add(ix);
            *extra.add(ix) = Self::update_alt2_value_sched(s, target == 4095, sched);
        }
    }

    /// Vectorised update of five compact contexts plus one extra context.
    #[inline(always)]
    pub unsafe fn update_alt2_five_one(
        ct: &mut [Compact16],
        extra: &mut [Compact16],
        idx: *const usize,
        ix: *const usize,
        target: u16,
    ) {
        #[cfg(target_arch = "aarch64")]
        {
            use std::arch::aarch64::*;
            debug_assert!(ct.len() >= 5 && extra.len() >= 1);
            let base = ct.as_mut_ptr();
            let xp = extra.as_mut_ptr();
            let sched = (*base).sched;
            let p0 = (*base).slots.as_mut_ptr();
            let p1 = (*base.add(1)).slots.as_mut_ptr();
            let p2 = (*base.add(2)).slots.as_mut_ptr();
            let p3 = (*base.add(3)).slots.as_mut_ptr();
            let p4 = (*base.add(4)).slots.as_mut_ptr();
            let p5 = (*xp).slots.as_mut_ptr();
            let i0 = *idx.add(0);
            let i1 = *idx.add(1);
            let i2 = *idx.add(2);
            let i3 = *idx.add(3);
            let i4 = *idx.add(4);
            let i5 = *ix.add(0);
            let z4 = vdup_n_u16(0);
            let mut lo = vld1_lane_u16::<0>(p0.add(i0), z4);
            lo = vld1_lane_u16::<1>(p1.add(i1), lo);
            lo = vld1_lane_u16::<2>(p2.add(i2), lo);
            let mut hi = vld1_lane_u16::<0>(p3.add(i3), z4);
            hi = vld1_lane_u16::<1>(p4.add(i4), hi);
            hi = vld1_lane_u16::<2>(p5.add(i5), hi);
            let s = vcombine_u16(lo, hi);
            let out = Self::update_alt2_vec(s, target, sched);
            st1_lane_u16!(0, p0.add(i0), out);
            st1_lane_u16!(1, p1.add(i1), out);
            st1_lane_u16!(2, p2.add(i2), out);
            st1_lane_u16!(3, p3.add(i3), out);
            st1_lane_u16!(4, p4.add(i4), out);
            st1_lane_u16!(5, p5.add(i5), out);
        }
        #[cfg(not(target_arch = "aarch64"))]
        {
            for a in 0..5 {
                let i = *idx.add(a);
                let s = *ct[a].slots.get_unchecked(i);
                *ct[a].slots.get_unchecked_mut(i) =
                    Compact16::update_alt2_value(s, target == 4095);
            }
            let i = *ix.add(0);
            let s = *extra[0].slots.get_unchecked(i);
            *extra[0].slots.get_unchecked_mut(i) =
                Compact16::update_alt2_value(s, target == 4095);
        }
    }

    /// Vectorised update of five compact contexts plus three extended contexts.
    #[inline(always)]
    pub unsafe fn update_alt2_five_three(
        ct: &mut [Compact16],
        ext: &mut [Compact16],
        idx: *const usize,
        ie: *const usize,
        target: u16,
    ) {
        #[cfg(target_arch = "aarch64")]
        {
            use std::arch::aarch64::*;
            debug_assert!(ct.len() >= 5 && ext.len() >= 3);
            let base = ct.as_mut_ptr();
            let ep = ext.as_mut_ptr();
            let sched = (*base).sched;
            let p0 = (*base).slots.as_mut_ptr();
            let p1 = (*base.add(1)).slots.as_mut_ptr();
            let p2 = (*base.add(2)).slots.as_mut_ptr();
            let p3 = (*base.add(3)).slots.as_mut_ptr();
            let p4 = (*base.add(4)).slots.as_mut_ptr();
            let p5 = (*ep).slots.as_mut_ptr();
            let p6 = (*ep.add(1)).slots.as_mut_ptr();
            let p7 = (*ep.add(2)).slots.as_mut_ptr();
            let i0 = *idx.add(0);
            let i1 = *idx.add(1);
            let i2 = *idx.add(2);
            let i3 = *idx.add(3);
            let i4 = *idx.add(4);
            let i5 = *ie.add(0);
            let i6 = *ie.add(1);
            let i7 = *ie.add(2);
            let mut s = vdupq_n_u16(0);
            s = vld1q_lane_u16::<0>(p0.add(i0), s);
            s = vld1q_lane_u16::<1>(p1.add(i1), s);
            s = vld1q_lane_u16::<2>(p2.add(i2), s);
            s = vld1q_lane_u16::<3>(p3.add(i3), s);
            s = vld1q_lane_u16::<4>(p4.add(i4), s);
            s = vld1q_lane_u16::<5>(p5.add(i5), s);
            s = vld1q_lane_u16::<6>(p6.add(i6), s);
            s = vld1q_lane_u16::<7>(p7.add(i7), s);
            let out = Self::update_alt2_vec(s, target, sched);
            st1_lane_u16!(0, p0.add(i0), out);
            st1_lane_u16!(1, p1.add(i1), out);
            st1_lane_u16!(2, p2.add(i2), out);
            st1_lane_u16!(3, p3.add(i3), out);
            st1_lane_u16!(4, p4.add(i4), out);
            st1_lane_u16!(5, p5.add(i5), out);
            st1_lane_u16!(6, p6.add(i6), out);
            st1_lane_u16!(7, p7.add(i7), out);
        }
        #[cfg(not(target_arch = "aarch64"))]
        {
            for a in 0..5 {
                let i = *idx.add(a);
                let s = *ct[a].slots.get_unchecked(i);
                *ct[a].slots.get_unchecked_mut(i) =
                    Compact16::update_alt2_value(s, target == 4095);
            }
            for a in 0..3 {
                let i = *ie.add(a);
                let s = *ext[a].slots.get_unchecked(i);
                *ext[a].slots.get_unchecked_mut(i) =
                    Compact16::update_alt2_value(s, target == 4095);
            }
        }
    }

    /// Vectorised mode-8/9/10 update of six first-level compact context tables.
    /// Exact per-lane equivalent of `update_alt2`; target is `bit * 4095`.
    #[inline(always)]
    pub unsafe fn update_alt2_six(ct: &mut [Compact16], idx: *const u32, target: u16) {
        #[cfg(target_arch = "aarch64")]
        {
            use std::arch::aarch64::*;
            debug_assert!(ct.len() >= 6);
            let base = ct.as_mut_ptr();
            let sched = (*base).sched;
            let p0 = (*base).slots.as_mut_ptr();
            let p1 = (*base.add(1)).slots.as_mut_ptr();
            let p2 = (*base.add(2)).slots.as_mut_ptr();
            let p3 = (*base.add(3)).slots.as_mut_ptr();
            let p4 = (*base.add(4)).slots.as_mut_ptr();
            let p5 = (*base.add(5)).slots.as_mut_ptr();
            let i0 = *idx.add(0) as usize;
            let i1 = *idx.add(1) as usize;
            let i2 = *idx.add(2) as usize;
            let i3 = *idx.add(3) as usize;
            let i4 = *idx.add(4) as usize;
            let i5 = *idx.add(5) as usize;
            let mut s = vdupq_n_u16(0);
            s = vld1q_lane_u16::<0>(p0.add(i0), s);
            s = vld1q_lane_u16::<1>(p1.add(i1), s);
            s = vld1q_lane_u16::<2>(p2.add(i2), s);
            s = vld1q_lane_u16::<3>(p3.add(i3), s);
            s = vld1q_lane_u16::<4>(p4.add(i4), s);
            s = vld1q_lane_u16::<5>(p5.add(i5), s);
            let out = Self::update_alt2_vec(s, target, sched);
            st1_lane_u16!(0, p0.add(i0), out);
            st1_lane_u16!(1, p1.add(i1), out);
            st1_lane_u16!(2, p2.add(i2), out);
            st1_lane_u16!(3, p3.add(i3), out);
            st1_lane_u16!(4, p4.add(i4), out);
            st1_lane_u16!(5, p5.add(i5), out);
        }
        #[cfg(not(target_arch = "aarch64"))]
        {
            for a in 0..6 {
                let i = *idx.add(a) as usize;
                let s = *ct[a].slots.get_unchecked(i);
                *ct[a].slots.get_unchecked_mut(i) =
                    Compact16::update_alt2_value(s, target == 4095);
            }
        }
    }

    /// Update one compact context.
    #[inline(always)]
    pub unsafe fn update_alt2_one(a: &mut [Compact16], ia: *const usize, target: u16) {
        #[cfg(target_arch = "aarch64")]
        {
            use std::arch::aarch64::*;
            debug_assert!(a.len() >= 1);
            let ap = a.as_mut_ptr();
            let sched = (*ap).sched;
            let p0 = (*ap).slots.as_mut_ptr();
            let i0 = *ia.add(0);
            let s = vld1q_lane_u16::<0>(p0.add(i0), vdupq_n_u16(0));
            let out = Self::update_alt2_vec(s, target, sched);
            st1_lane_u16!(0, p0.add(i0), out);
        }
        #[cfg(not(target_arch = "aarch64"))]
        {
            let i = *ia.add(0);
            let s = *a[0].slots.get_unchecked(i);
            *a[0].slots.get_unchecked_mut(i) =
                Compact16::update_alt2_value(s, target == 4095);
        }
    }

    /// Vectorised update of three extended contexts plus one extra context.
    #[inline(always)]
    pub unsafe fn update_alt2_three_one(
        ext: &mut [Compact16],
        extra: &mut [Compact16],
        ie: *const usize,
        ix: *const usize,
        target: u16,
    ) {
        #[cfg(target_arch = "aarch64")]
        {
            use std::arch::aarch64::*;
            debug_assert!(ext.len() >= 3 && extra.len() >= 1);
            let ep = ext.as_mut_ptr();
            let xp = extra.as_mut_ptr();
            let sched = (*ep).sched;
            let p0 = (*ep).slots.as_mut_ptr();
            let p1 = (*ep.add(1)).slots.as_mut_ptr();
            let p2 = (*ep.add(2)).slots.as_mut_ptr();
            let p3 = (*xp).slots.as_mut_ptr();
            let i0 = *ie.add(0);
            let i1 = *ie.add(1);
            let i2 = *ie.add(2);
            let i3 = *ix.add(0);
            let mut s = vdupq_n_u16(0);
            s = vld1q_lane_u16::<0>(p0.add(i0), s);
            s = vld1q_lane_u16::<1>(p1.add(i1), s);
            s = vld1q_lane_u16::<2>(p2.add(i2), s);
            s = vld1q_lane_u16::<3>(p3.add(i3), s);
            let out = Self::update_alt2_vec(s, target, sched);
            st1_lane_u16!(0, p0.add(i0), out);
            st1_lane_u16!(1, p1.add(i1), out);
            st1_lane_u16!(2, p2.add(i2), out);
            st1_lane_u16!(3, p3.add(i3), out);
        }
        #[cfg(not(target_arch = "aarch64"))]
        {
            for k in 0..3 {
                let i = *ie.add(k);
                let s = *ext[k].slots.get_unchecked(i);
                *ext[k].slots.get_unchecked_mut(i) =
                    Compact16::update_alt2_value(s, target == 4095);
            }
            let i = *ix.add(0);
            let s = *extra[0].slots.get_unchecked(i);
            *extra[0].slots.get_unchecked_mut(i) =
                Compact16::update_alt2_value(s, target == 4095);
        }
    }

    /// Vectorised update of two compact contexts.
    #[inline(always)]
    pub unsafe fn update_alt2_two(a: &mut [Compact16], ia: *const usize, target: u16) {
        #[cfg(target_arch = "aarch64")]
        {
            use std::arch::aarch64::*;
            debug_assert!(a.len() >= 2);
            let ap = a.as_mut_ptr();
            let sched = (*ap).sched;
            let p0 = (*ap).slots.as_mut_ptr();
            let p1 = (*ap.add(1)).slots.as_mut_ptr();
            let i0 = *ia.add(0);
            let i1 = *ia.add(1);
            let mut s = vdupq_n_u16(0);
            s = vld1q_lane_u16::<0>(p0.add(i0), s);
            s = vld1q_lane_u16::<1>(p1.add(i1), s);
            let out = Self::update_alt2_vec(s, target, sched);
            st1_lane_u16!(0, p0.add(i0), out);
            st1_lane_u16!(1, p1.add(i1), out);
        }
        #[cfg(not(target_arch = "aarch64"))]
        {
            for k in 0..2 {
                let i = *ia.add(k);
                let s = *a[k].slots.get_unchecked(i);
                *a[k].slots.get_unchecked_mut(i) =
                    Compact16::update_alt2_value(s, target == 4095);
            }
        }
    }

    /// Vectorised update of three extended compact contexts plus two extra contexts.
    #[inline(always)]
    pub unsafe fn update_alt2_three_two(
        ext: &mut [Compact16],
        extra: &mut [Compact16],
        ie: *const usize,
        ix: *const usize,
        target: u16,
    ) {
        #[cfg(target_arch = "aarch64")]
        {
            use std::arch::aarch64::*;
            debug_assert!(ext.len() >= 3 && extra.len() >= 2);
            let ep = ext.as_mut_ptr();
            let xp = extra.as_mut_ptr();
            let sched = (*ep).sched;
            let p0 = (*ep).slots.as_mut_ptr();
            let p1 = (*ep.add(1)).slots.as_mut_ptr();
            let p2 = (*ep.add(2)).slots.as_mut_ptr();
            let p3 = (*xp).slots.as_mut_ptr();
            let p4 = (*xp.add(1)).slots.as_mut_ptr();
            let i0 = *ie.add(0);
            let i1 = *ie.add(1);
            let i2 = *ie.add(2);
            let i3 = *ix.add(0);
            let i4 = *ix.add(1);
            let mut s = vdupq_n_u16(0);
            s = vld1q_lane_u16::<0>(p0.add(i0), s);
            s = vld1q_lane_u16::<1>(p1.add(i1), s);
            s = vld1q_lane_u16::<2>(p2.add(i2), s);
            s = vld1q_lane_u16::<3>(p3.add(i3), s);
            s = vld1q_lane_u16::<4>(p4.add(i4), s);
            let out = Self::update_alt2_vec(s, target, sched);
            st1_lane_u16!(0, p0.add(i0), out);
            st1_lane_u16!(1, p1.add(i1), out);
            st1_lane_u16!(2, p2.add(i2), out);
            st1_lane_u16!(3, p3.add(i3), out);
            st1_lane_u16!(4, p4.add(i4), out);
        }
        #[cfg(not(target_arch = "aarch64"))]
        {
            for k in 0..3 {
                let i = *ie.add(k);
                let s = *ext[k].slots.get_unchecked(i);
                *ext[k].slots.get_unchecked_mut(i) =
                    Compact16::update_alt2_value(s, target == 4095);
            }
            for k in 0..2 {
                let i = *ix.add(k);
                let s = *extra[k].slots.get_unchecked(i);
                *extra[k].slots.get_unchecked_mut(i) =
                    Compact16::update_alt2_value(s, target == 4095);
            }
        }
    }

    /// Vectorised mode-8/9/10 update of the three extended compact contexts.
    #[inline(always)]
    pub unsafe fn update_alt2_three(ext: &mut [Compact16], idx: *const u32, target: u16) {
        #[cfg(target_arch = "aarch64")]
        {
            use std::arch::aarch64::*;
            debug_assert!(ext.len() >= 3);
            let base = ext.as_mut_ptr();
            let sched = (*base).sched;
            let p0 = (*base).slots.as_mut_ptr();
            let p1 = (*base.add(1)).slots.as_mut_ptr();
            let p2 = (*base.add(2)).slots.as_mut_ptr();
            let i0 = *idx.add(0) as usize;
            let i1 = *idx.add(1) as usize;
            let i2 = *idx.add(2) as usize;
            let mut s = vdupq_n_u16(0);
            s = vld1q_lane_u16::<0>(p0.add(i0), s);
            s = vld1q_lane_u16::<1>(p1.add(i1), s);
            s = vld1q_lane_u16::<2>(p2.add(i2), s);
            let out = Self::update_alt2_vec(s, target, sched);
            st1_lane_u16!(0, p0.add(i0), out);
            st1_lane_u16!(1, p1.add(i1), out);
            st1_lane_u16!(2, p2.add(i2), out);
        }
        #[cfg(not(target_arch = "aarch64"))]
        {
            for a in 0..3 {
                let i = *idx.add(a) as usize;
                let s = *ext[a].slots.get_unchecked(i);
                *ext[a].slots.get_unchecked_mut(i) =
                    Compact16::update_alt2_value(s, target == 4095);
            }
        }
    }

    /// Vectorised mode-8/9/10 update of two groups of three compact contexts.
    #[inline(always)]
    pub unsafe fn update_alt2_two_threes(
        a: &mut [Compact16],
        b: &mut [Compact16],
        ia: *const u32,
        ib: *const u32,
        target: u16,
    ) {
        #[cfg(target_arch = "aarch64")]
        {
            use std::arch::aarch64::*;
            debug_assert!(a.len() >= 3 && b.len() >= 3);
            let ap = a.as_mut_ptr();
            let bp = b.as_mut_ptr();
            let sched = (*ap).sched;
            let p0 = (*ap).slots.as_mut_ptr();
            let p1 = (*ap.add(1)).slots.as_mut_ptr();
            let p2 = (*ap.add(2)).slots.as_mut_ptr();
            let p3 = (*bp).slots.as_mut_ptr();
            let p4 = (*bp.add(1)).slots.as_mut_ptr();
            let p5 = (*bp.add(2)).slots.as_mut_ptr();
            let i0 = *ia.add(0) as usize;
            let i1 = *ia.add(1) as usize;
            let i2 = *ia.add(2) as usize;
            let i3 = *ib.add(0) as usize;
            let i4 = *ib.add(1) as usize;
            let i5 = *ib.add(2) as usize;
            let mut s = vdupq_n_u16(0);
            s = vld1q_lane_u16::<0>(p0.add(i0), s);
            s = vld1q_lane_u16::<1>(p1.add(i1), s);
            s = vld1q_lane_u16::<2>(p2.add(i2), s);
            s = vld1q_lane_u16::<3>(p3.add(i3), s);
            s = vld1q_lane_u16::<4>(p4.add(i4), s);
            s = vld1q_lane_u16::<5>(p5.add(i5), s);
            let out = Self::update_alt2_vec(s, target, sched);
            st1_lane_u16!(0, p0.add(i0), out);
            st1_lane_u16!(1, p1.add(i1), out);
            st1_lane_u16!(2, p2.add(i2), out);
            st1_lane_u16!(3, p3.add(i3), out);
            st1_lane_u16!(4, p4.add(i4), out);
            st1_lane_u16!(5, p5.add(i5), out);
        }
        #[cfg(not(target_arch = "aarch64"))]
        {
            for k in 0..3 {
                let i = *ia.add(k) as usize;
                let s = *a[k].slots.get_unchecked(i);
                *a[k].slots.get_unchecked_mut(i) =
                    Compact16::update_alt2_value(s, target == 4095);
                let i = *ib.add(k) as usize;
                let s = *b[k].slots.get_unchecked(i);
                *b[k].slots.get_unchecked_mut(i) =
                    Compact16::update_alt2_value(s, target == 4095);
            }
        }
    }

    /// Pointer-based update of six first-level contexts, ctx5, and one extra table.
    #[inline(always)]
    pub unsafe fn update_alt2_eight_ptrs<const DECODE: bool>(
        ct: *const *mut u16,
        c5: *mut u16,
        extra: *mut u16,
        idx: *const u32,
        idx5: usize,
        idxe: usize,
        target: u16,
        sched: &[u8; 16],
    ) {
        #[cfg(target_arch = "aarch64")]
        {
            use std::arch::aarch64::*;
            let p0 = *ct.add(0);
            let p1 = *ct.add(1);
            let p2 = *ct.add(2);
            let p3 = *ct.add(3);
            let p4 = *ct.add(4);
            let p5 = *ct.add(5);
            let i0 = *idx.add(0) as usize;
            let i1 = *idx.add(1) as usize;
            let i2 = *idx.add(2) as usize;
            let i3 = *idx.add(3) as usize;
            let i4 = *idx.add(4) as usize;
            let i5 = *idx.add(5) as usize;
            let z4 = vdup_n_u16(0);
            let mut lo = vld1_lane_u16::<0>(p0.add(i0), z4);
            lo = vld1_lane_u16::<1>(p1.add(i1), lo);
            lo = vld1_lane_u16::<2>(p2.add(i2), lo);
            lo = vld1_lane_u16::<3>(p3.add(i3), lo);
            let mut hi = vld1_lane_u16::<0>(p4.add(i4), z4);
            hi = vld1_lane_u16::<1>(p5.add(i5), hi);
            hi = vld1_lane_u16::<2>(c5.add(idx5), hi);
            hi = vld1_lane_u16::<3>(extra.add(idxe), hi);
            let s = vcombine_u16(lo, hi);
            let _ = DECODE;
            let out = Self::update_alt2_vec_dec(s, target, sched);
            st1_lane_u16!(0, p0.add(i0), out);
            st1_lane_u16!(1, p1.add(i1), out);
            st1_lane_u16!(2, p2.add(i2), out);
            st1_lane_u16!(3, p3.add(i3), out);
            st1_lane_u16!(4, p4.add(i4), out);
            st1_lane_u16!(5, p5.add(i5), out);
            st1_lane_u16!(6, c5.add(idx5), out);
            st1_lane_u16!(7, extra.add(idxe), out);
        }
        #[cfg(not(target_arch = "aarch64"))]
        {
            for k in 0..6usize {
                let p = *ct.add(k);
                let i = *idx.add(k) as usize;
                let s = *p.add(i);
                *p.add(i) = Self::update_alt2_value_sched(s, target == 4095, sched);
            }
            let s = *c5.add(idx5);
            *c5.add(idx5) = Self::update_alt2_value_sched(s, target == 4095, sched);
            let s = *extra.add(idxe);
            *extra.add(idxe) = Self::update_alt2_value_sched(s, target == 4095, sched);
        }
    }

    /// Pointer-based update of six first-level contexts and one extra table.
    #[inline(always)]
    pub unsafe fn update_alt2_seven_ptrs<const DECODE: bool>(
        ct: *const *mut u16,
        extra: *mut u16,
        idx: *const u32,
        idxe: usize,
        target: u16,
        sched: &[u8; 16],
    ) {
        #[cfg(target_arch = "aarch64")]
        {
            use std::arch::aarch64::*;
            let p0 = *ct.add(0);
            let p1 = *ct.add(1);
            let p2 = *ct.add(2);
            let p3 = *ct.add(3);
            let p4 = *ct.add(4);
            let p5 = *ct.add(5);
            let i0 = *idx.add(0) as usize;
            let i1 = *idx.add(1) as usize;
            let i2 = *idx.add(2) as usize;
            let i3 = *idx.add(3) as usize;
            let i4 = *idx.add(4) as usize;
            let i5 = *idx.add(5) as usize;
            let z4 = vdup_n_u16(0);
            let mut lo = vld1_lane_u16::<0>(p0.add(i0), z4);
            lo = vld1_lane_u16::<1>(p1.add(i1), lo);
            lo = vld1_lane_u16::<2>(p2.add(i2), lo);
            lo = vld1_lane_u16::<3>(p3.add(i3), lo);
            let mut hi = vld1_lane_u16::<0>(p4.add(i4), z4);
            hi = vld1_lane_u16::<1>(p5.add(i5), hi);
            hi = vld1_lane_u16::<2>(extra.add(idxe), hi);
            let s = vcombine_u16(lo, hi);
            let _ = DECODE;
            let out = Self::update_alt2_vec_dec(s, target, sched);
            st1_lane_u16!(0, p0.add(i0), out);
            st1_lane_u16!(1, p1.add(i1), out);
            st1_lane_u16!(2, p2.add(i2), out);
            st1_lane_u16!(3, p3.add(i3), out);
            st1_lane_u16!(4, p4.add(i4), out);
            st1_lane_u16!(5, p5.add(i5), out);
            st1_lane_u16!(6, extra.add(idxe), out);
        }
        #[cfg(not(target_arch = "aarch64"))]
        {
            for k in 0..6usize {
                let p = *ct.add(k);
                let i = *idx.add(k) as usize;
                let s = *p.add(i);
                *p.add(i) = Self::update_alt2_value_sched(s, target == 4095, sched);
            }
            let s = *extra.add(idxe);
            *extra.add(idxe) = Self::update_alt2_value_sched(s, target == 4095, sched);
        }
    }

    /// Pointer-based update of two groups of three compact contexts.
    #[inline(always)]
    pub unsafe fn update_alt2_six_ptrs<const DECODE: bool>(
        a: *const *mut u16,
        b: *const *mut u16,
        ia: *const u32,
        ib: *const u32,
        target: u16,
        sched: &[u8; 16],
    ) {
        #[cfg(target_arch = "aarch64")]
        {
            use std::arch::aarch64::*;
            let p0 = *a.add(0);
            let p1 = *a.add(1);
            let p2 = *a.add(2);
            let p3 = *b.add(0);
            let p4 = *b.add(1);
            let p5 = *b.add(2);
            let i0 = *ia.add(0) as usize;
            let i1 = *ia.add(1) as usize;
            let i2 = *ia.add(2) as usize;
            let i3 = *ib.add(0) as usize;
            let i4 = *ib.add(1) as usize;
            let i5 = *ib.add(2) as usize;
            let z4 = vdup_n_u16(0);
            let mut lo = vld1_lane_u16::<0>(p0.add(i0), z4);
            lo = vld1_lane_u16::<1>(p1.add(i1), lo);
            lo = vld1_lane_u16::<2>(p2.add(i2), lo);
            lo = vld1_lane_u16::<3>(p3.add(i3), lo);
            let mut hi = vld1_lane_u16::<0>(p4.add(i4), z4);
            hi = vld1_lane_u16::<1>(p5.add(i5), hi);
            let s = vcombine_u16(lo, hi);
            let _ = DECODE;
            let out = Self::update_alt2_vec_dec(s, target, sched);
            st1_lane_u16!(0, p0.add(i0), out);
            st1_lane_u16!(1, p1.add(i1), out);
            st1_lane_u16!(2, p2.add(i2), out);
            st1_lane_u16!(3, p3.add(i3), out);
            st1_lane_u16!(4, p4.add(i4), out);
            st1_lane_u16!(5, p5.add(i5), out);
        }
        #[cfg(not(target_arch = "aarch64"))]
        {
            for k in 0..3usize {
                let p = *a.add(k);
                let i = *ia.add(k) as usize;
                let s = *p.add(i);
                *p.add(i) = Self::update_alt2_value_sched(s, target == 4095, sched);
                let p = *b.add(k);
                let i = *ib.add(k) as usize;
                let s = *p.add(i);
                *p.add(i) = Self::update_alt2_value_sched(s, target == 4095, sched);
            }
        }
    }

    /// Pointer-based update of one compact context.
    #[inline(always)]
    pub unsafe fn update_alt2_one_ptr(
        ptr: *mut u16,
        idx: usize,
        target: u16,
        sched: &[u8; 16],
    ) {
        #[cfg(target_arch = "aarch64")]
        {
            use std::arch::aarch64::*;
            let s0 = vld1q_lane_u16::<0>(ptr.add(idx), vdupq_n_u16(0));
            let out = Self::update_alt2_vec(s0, target, sched);
            st1_lane_u16!(0, ptr.add(idx), out);
        }
        #[cfg(not(target_arch = "aarch64"))]
        {
            let s = *ptr.add(idx);
            *ptr.add(idx) = Self::update_alt2_value_sched(s, target == 4095, sched);
        }
    }

    /// Small-path split-context updates: ct0, ct4, optional extended contexts,
    /// and the single extra context.
    #[inline(always)]
    pub unsafe fn update_alt2_small_high6<const DECODE: bool>(
        ct0: *mut u16,
        i0: usize,
        ct4: *mut u16,
        i4: usize,
        ext: *const *mut u16,
        ie: *const u32,
        extra: *mut u16,
        ix: usize,
        target: u16,
        sched: &[u8; 16],
    ) {
        #[cfg(target_arch = "aarch64")]
        {
            use std::arch::aarch64::*;
            let p0 = ct0;
            let p1 = ct4;
            let p2 = *ext.add(0);
            let p3 = *ext.add(1);
            let p4 = *ext.add(2);
            let p5 = extra;
            let j0 = i0;
            let j1 = i4;
            let j2 = *ie.add(0) as usize;
            let j3 = *ie.add(1) as usize;
            let j4 = *ie.add(2) as usize;
            let j5 = ix;
            let mut v = vdupq_n_u16(0);
            v = vld1q_lane_u16::<0>(p0.add(j0), v);
            v = vld1q_lane_u16::<1>(p1.add(j1), v);
            v = vld1q_lane_u16::<2>(p2.add(j2), v);
            v = vld1q_lane_u16::<3>(p3.add(j3), v);
            v = vld1q_lane_u16::<4>(p4.add(j4), v);
            v = vld1q_lane_u16::<5>(p5.add(j5), v);
            let out = if DECODE {
                Self::update_alt2_vec_dec(v, target, sched)
            } else {
                Self::update_alt2_vec(v, target, sched)
            };
            if DECODE {
                st1_lanes6(out, p0.add(j0), p1.add(j1), p2.add(j2), p3.add(j3), p4.add(j4), p5.add(j5));
            } else {
                st1_lane_u16!(0, p0.add(j0), out);
                st1_lane_u16!(1, p1.add(j1), out);
                st1_lane_u16!(2, p2.add(j2), out);
                st1_lane_u16!(3, p3.add(j3), out);
                st1_lane_u16!(4, p4.add(j4), out);
                st1_lane_u16!(5, p5.add(j5), out);
            }
        }
        #[cfg(not(target_arch = "aarch64"))]
        {
            let _ = (ct0, ct4, ext, extra);
            for (p, i) in [
                (ct0, i0),
                (ct4, i4),
                (*ext.add(0), *ie.add(0) as usize),
                (*ext.add(1), *ie.add(1) as usize),
                (*ext.add(2), *ie.add(2) as usize),
                (extra, ix),
            ] {
                let st = *p.add(i);
                *p.add(i) = Self::update_alt2_value_sched(st, target == 4095, sched);
            }
        }
    }

    #[inline(always)]
    pub unsafe fn update_alt2_small_high5<const DECODE: bool>(
        ct0: *mut u16,
        i0: usize,
        ct4: *mut u16,
        i4: usize,
        ext: *const *mut u16,
        ie: *const u32,
        target: u16,
        sched: &[u8; 16],
    ) {
        #[cfg(target_arch = "aarch64")]
        {
            use std::arch::aarch64::*;
            let p0 = ct0;
            let p1 = ct4;
            let p2 = *ext.add(0);
            let p3 = *ext.add(1);
            let p4 = *ext.add(2);
            let j0 = i0;
            let j1 = i4;
            let j2 = *ie.add(0) as usize;
            let j3 = *ie.add(1) as usize;
            let j4 = *ie.add(2) as usize;
            let mut v = vdupq_n_u16(0);
            v = vld1q_lane_u16::<0>(p0.add(j0), v);
            v = vld1q_lane_u16::<1>(p1.add(j1), v);
            v = vld1q_lane_u16::<2>(p2.add(j2), v);
            v = vld1q_lane_u16::<3>(p3.add(j3), v);
            v = vld1q_lane_u16::<4>(p4.add(j4), v);
            let out = if DECODE {
                Self::update_alt2_vec_dec(v, target, sched)
            } else {
                Self::update_alt2_vec(v, target, sched)
            };
            if DECODE {
                st1_lanes5(out, p0.add(j0), p1.add(j1), p2.add(j2), p3.add(j3), p4.add(j4));
            } else {
                st1_lane_u16!(0, p0.add(j0), out);
                st1_lane_u16!(1, p1.add(j1), out);
                st1_lane_u16!(2, p2.add(j2), out);
                st1_lane_u16!(3, p3.add(j3), out);
                st1_lane_u16!(4, p4.add(j4), out);
            }
        }
        #[cfg(not(target_arch = "aarch64"))]
        {
            let _ = (ct0, ct4, ext);
            for (p, i) in [
                (ct0, i0),
                (ct4, i4),
                (*ext.add(0), *ie.add(0) as usize),
                (*ext.add(1), *ie.add(1) as usize),
                (*ext.add(2), *ie.add(2) as usize),
            ] {
                let st = *p.add(i);
                *p.add(i) = Self::update_alt2_value_sched(st, target == 4095, sched);
            }
        }
    }

    #[inline(always)]
    pub unsafe fn update_alt2_small_low3<const DECODE: bool>(
        ct0: *mut u16,
        i0: usize,
        ct4: *mut u16,
        i4: usize,
        extra: *mut u16,
        ix: usize,
        target: u16,
        sched: &[u8; 16],
    ) {
        #[cfg(target_arch = "aarch64")]
        {
            use std::arch::aarch64::*;
            let p0 = ct0;
            let p1 = ct4;
            let p2 = extra;
            let j0 = i0;
            let j1 = i4;
            let j2 = ix;
            let mut v = vdupq_n_u16(0);
            v = vld1q_lane_u16::<0>(p0.add(j0), v);
            v = vld1q_lane_u16::<1>(p1.add(j1), v);
            v = vld1q_lane_u16::<2>(p2.add(j2), v);
            let out = if DECODE {
                Self::update_alt2_vec_dec(v, target, sched)
            } else {
                Self::update_alt2_vec(v, target, sched)
            };
            if DECODE {
                st1_lanes3(out, p0.add(j0), p1.add(j1), p2.add(j2));
            } else {
                st1_lane_u16!(0, p0.add(j0), out);
                st1_lane_u16!(1, p1.add(j1), out);
                st1_lane_u16!(2, p2.add(j2), out);
            }
        }
        #[cfg(not(target_arch = "aarch64"))]
        {
            let _ = (ct0, ct4, extra);
            for (p, i) in [(ct0, i0), (ct4, i4), (extra, ix)] {
                let st = *p.add(i);
                *p.add(i) = Self::update_alt2_value_sched(st, target == 4095, sched);
            }
        }
    }

    #[inline(always)]
    pub unsafe fn update_alt2_small_low2<const DECODE: bool>(
        ct0: *mut u16,
        i0: usize,
        ct4: *mut u16,
        i4: usize,
        target: u16,
        sched: &[u8; 16],
    ) {
        #[cfg(target_arch = "aarch64")]
        {
            use std::arch::aarch64::*;
            let p0 = ct0;
            let p1 = ct4;
            let j0 = i0;
            let j1 = i4;
            let mut v = vdupq_n_u16(0);
            v = vld1q_lane_u16::<0>(p0.add(j0), v);
            v = vld1q_lane_u16::<1>(p1.add(j1), v);
            let out = if DECODE {
                Self::update_alt2_vec_dec(v, target, sched)
            } else {
                Self::update_alt2_vec(v, target, sched)
            };
            if DECODE {
                st1_lanes2(out, p0.add(j0), p1.add(j1));
            } else {
                st1_lane_u16!(0, p0.add(j0), out);
                st1_lane_u16!(1, p1.add(j1), out);
            }
        }
        #[cfg(not(target_arch = "aarch64"))]
        {
            let _ = (ct0, ct4);
            for (p, i) in [(ct0, i0), (ct4, i4)] {
                let st = *p.add(i);
                *p.add(i) = Self::update_alt2_value_sched(st, target == 4095, sched);
            }
        }
    }

    /// Pointer-based update of three compact contexts.
    #[inline(always)]
    pub unsafe fn update_alt2_three_ptrs(
        ptrs: *const *mut u16,
        idx: *const u32,
        target: u16,
        sched: &[u8; 16],
    ) {
        #[cfg(target_arch = "aarch64")]
        {
            use std::arch::aarch64::*;
            let p0 = *ptrs.add(0);
            let p1 = *ptrs.add(1);
            let p2 = *ptrs.add(2);
            let i0 = *idx.add(0) as usize;
            let i1 = *idx.add(1) as usize;
            let i2 = *idx.add(2) as usize;
            let mut s = vdupq_n_u16(0);
            s = vld1q_lane_u16::<0>(p0.add(i0), s);
            s = vld1q_lane_u16::<1>(p1.add(i1), s);
            s = vld1q_lane_u16::<2>(p2.add(i2), s);
            let out = Self::update_alt2_vec(s, target, sched);
            st1_lane_u16!(0, p0.add(i0), out);
            st1_lane_u16!(1, p1.add(i1), out);
            st1_lane_u16!(2, p2.add(i2), out);
        }
        #[cfg(not(target_arch = "aarch64"))]
        {
            for k in 0..3usize {
                let p = *ptrs.add(k);
                let i = *idx.add(k) as usize;
                let s = *p.add(i);
                *p.add(i) = Self::update_alt2_value_sched(s, target == 4095, sched);
            }
        }
    }

    /// Vectorised update of six first-level contexts, ctx5, and one extra table.
    #[inline(always)]
    pub unsafe fn update_alt2_eight(
        ct: &mut [Compact16],
        c5: &mut Compact16,
        extra: &mut Compact16,
        idx: *const u32,
        idx5: usize,
        idxe: usize,
        target: u16,
    ) {
        #[cfg(target_arch = "aarch64")]
        {
            use std::arch::aarch64::*;
            debug_assert!(ct.len() >= 6);
            let base = ct.as_mut_ptr();
            let sched = (*base).sched;
            let p0 = (*base).slots.as_mut_ptr();
            let p1 = (*base.add(1)).slots.as_mut_ptr();
            let p2 = (*base.add(2)).slots.as_mut_ptr();
            let p3 = (*base.add(3)).slots.as_mut_ptr();
            let p4 = (*base.add(4)).slots.as_mut_ptr();
            let p5 = (*base.add(5)).slots.as_mut_ptr();
            let p6 = c5.slots.as_mut_ptr();
            let p7 = extra.slots.as_mut_ptr();
            let i0 = *idx.add(0) as usize;
            let i1 = *idx.add(1) as usize;
            let i2 = *idx.add(2) as usize;
            let i3 = *idx.add(3) as usize;
            let i4 = *idx.add(4) as usize;
            let i5 = *idx.add(5) as usize;
            let mut s = vdupq_n_u16(0);
            s = vld1q_lane_u16::<0>(p0.add(i0), s);
            s = vld1q_lane_u16::<1>(p1.add(i1), s);
            s = vld1q_lane_u16::<2>(p2.add(i2), s);
            s = vld1q_lane_u16::<3>(p3.add(i3), s);
            s = vld1q_lane_u16::<4>(p4.add(i4), s);
            s = vld1q_lane_u16::<5>(p5.add(i5), s);
            s = vld1q_lane_u16::<6>(p6.add(idx5), s);
            s = vld1q_lane_u16::<7>(p7.add(idxe), s);
            let out = Self::update_alt2_vec(s, target, sched);
            st1_lane_u16!(0, p0.add(i0), out);
            st1_lane_u16!(1, p1.add(i1), out);
            st1_lane_u16!(2, p2.add(i2), out);
            st1_lane_u16!(3, p3.add(i3), out);
            st1_lane_u16!(4, p4.add(i4), out);
            st1_lane_u16!(5, p5.add(i5), out);
            st1_lane_u16!(6, p6.add(idx5), out);
            st1_lane_u16!(7, p7.add(idxe), out);
        }
        #[cfg(not(target_arch = "aarch64"))]
        {
            for a in 0..6 {
                let i = *idx.add(a) as usize;
                let s = *ct[a].slots.get_unchecked(i);
                *ct[a].slots.get_unchecked_mut(i) =
                    Compact16::update_alt2_value(s, target == 4095);
            }
            let s = *c5.slots.get_unchecked(idx5);
            *c5.slots.get_unchecked_mut(idx5) = Compact16::update_alt2_value(s, target == 4095);
            let s = *extra.slots.get_unchecked(idxe);
            *extra.slots.get_unchecked_mut(idxe) =
                Compact16::update_alt2_value(s, target == 4095);
        }
    }

/// Vectorised mode-8/9/10 update of the six compact contexts plus ctx5.
    #[inline(always)]
    pub unsafe fn update_alt2_seven(
        ct: &mut [Compact16],
        c5: &mut Compact16,
        idx: *const u32,
        idx5: usize,
        target: u16,
    ) {
        #[cfg(target_arch = "aarch64")]
        {
            use std::arch::aarch64::*;
            debug_assert!(ct.len() >= 6);
            let base = ct.as_mut_ptr();
            let sched = (*base).sched;
            let p0 = (*base).slots.as_mut_ptr();
            let p1 = (*base.add(1)).slots.as_mut_ptr();
            let p2 = (*base.add(2)).slots.as_mut_ptr();
            let p3 = (*base.add(3)).slots.as_mut_ptr();
            let p4 = (*base.add(4)).slots.as_mut_ptr();
            let p5 = (*base.add(5)).slots.as_mut_ptr();
            let p6 = c5.slots.as_mut_ptr();
            let i0 = *idx.add(0) as usize;
            let i1 = *idx.add(1) as usize;
            let i2 = *idx.add(2) as usize;
            let i3 = *idx.add(3) as usize;
            let i4 = *idx.add(4) as usize;
            let i5 = *idx.add(5) as usize;
            let mut s = vdupq_n_u16(0);
            s = vld1q_lane_u16::<0>(p0.add(i0), s);
            s = vld1q_lane_u16::<1>(p1.add(i1), s);
            s = vld1q_lane_u16::<2>(p2.add(i2), s);
            s = vld1q_lane_u16::<3>(p3.add(i3), s);
            s = vld1q_lane_u16::<4>(p4.add(i4), s);
            s = vld1q_lane_u16::<5>(p5.add(i5), s);
            s = vld1q_lane_u16::<6>(p6.add(idx5), s);
            let out = Self::update_alt2_vec(s, target, sched);
            st1_lane_u16!(0, p0.add(i0), out);
            st1_lane_u16!(1, p1.add(i1), out);
            st1_lane_u16!(2, p2.add(i2), out);
            st1_lane_u16!(3, p3.add(i3), out);
            st1_lane_u16!(4, p4.add(i4), out);
            st1_lane_u16!(5, p5.add(i5), out);
            st1_lane_u16!(6, p6.add(idx5), out);
        }
        #[cfg(not(target_arch = "aarch64"))]
        {
            for a in 0..6 {
                let i = *idx.add(a) as usize;
                let s = *ct[a].slots.get_unchecked(i);
                *ct[a].slots.get_unchecked_mut(i) =
                    Compact16::update_alt2_value(s, target == 4095);
            }
            let s = *c5.slots.get_unchecked(idx5);
            *c5.slots.get_unchecked_mut(idx5) =
                Compact16::update_alt2_value(s, target == 4095);
        }
    }
}


#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn compact_update_matches_shift_table_reference() {
        const REF_SHIFT: [u32; 16] = [
            1, 2, 2, 3, 3, 3, 3, 4, 4, 4, 4, 4, 4, 4, 4, 5,
        ];
        const REF_SHIFT_ALT: [u32; 16] = [
            1, 2, 2, 2, 3, 3, 3, 3, 3, 4, 4, 4, 4, 4, 4, 5,
        ];
        const REF_SHIFT_ALT2: [u32; 16] = [
            2, 2, 2, 2, 2, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 5,
        ];
        let mut t = Compact16::new(8);
        for n in 0..16u32 {
            for p in 0..4096u32 {
                for bit in 0..=1u32 {
                    let s = ((n as u16) << 12) | p as u16;
                    for (alt, table) in [
                        (0u8, &REF_SHIFT),
                        (1u8, &REF_SHIFT_ALT),
                        (2u8, &REF_SHIFT_ALT2),
                    ] {
                        t.slots[0] = s;
                        match alt {
                            1 => t.update_alt(0, bit),
                            2 => t.update_alt2(0, bit),
                            _ => t.update(0, bit),
                        }
                        let shift = table[n as usize];
                        let round = 1 << (shift - 1);
                        let target = (bit as i32) * 4095;
                        let np =
                            (p as i32 + ((target - p as i32 + round) >> shift)) as u16;
                        let nn = (n as u16 + 1).min(15);
                        assert_eq!(
                            t.slots[0],
                            (np & 0x0fff) | (nn << 12),
                            "alt={alt} n={n} p={p} bit={bit}"
                        );
                    }
                }
            }
        }
    }

    #[test]
    fn update_alt2_six_matches_scalar() {
        let mut tables = [
            Compact16::new(8),
            Compact16::new(8),
            Compact16::new(8),
            Compact16::new(8),
            Compact16::new(8),
            Compact16::new(8),
        ];
        let mut extra = Compact16::new(8);
        let idx = [0u32; 6];
        for n in 0..16u32 {
            for p in 0..4096u32 {
                for target in [0u16, 4095] {
                    let s = ((n as u16) << 12) | p as u16;
                    for a in 0..6 {
                        tables[a].slots[0] = s;
                    }
                    unsafe {
                        Compact16::update_alt2_six(&mut tables, idx.as_ptr(), target);
                    }
                    let expected = Compact16::update_alt2_value(s, target == 4095);
                    for a in 0..6 {
                        assert_eq!(
                            tables[a].slots[0], expected,
                            "six n={n} p={p} target={target} lane={a}"
                        );
                    }
                    for a in 0..6 {
                        tables[a].slots[0] = s;
                    }
                    extra.slots[0] = s;
                    unsafe {
                        Compact16::update_alt2_seven(
                            &mut tables,
                            &mut extra,
                            idx.as_ptr(),
                            0,
                            target,
                        );
                    }
                    for a in 0..6 {
                        assert_eq!(
                            tables[a].slots[0], expected,
                            "seven n={n} p={p} target={target} lane={a}"
                        );
                    }
                    assert_eq!(
                        extra.slots[0], expected,
                        "seven n={n} p={p} target={target} ctx5"
                    );
                }
            }
        }
    }

    #[test]
    fn update_alt2_three_matches_scalar() {
        let mut ext = [Compact16::new(8), Compact16::new(8), Compact16::new(8)];
        let idx = [0u32; 3];
        for n in 0..16u32 {
            for p in 0..4096u32 {
                for target in [0u16, 4095] {
                    let s = ((n as u16) << 12) | p as u16;
                    for a in 0..3 {
                        ext[a].slots[0] = s;
                    }
                    unsafe {
                        Compact16::update_alt2_three(&mut ext, idx.as_ptr(), target);
                    }
                    let expected = Compact16::update_alt2_value(s, target == 4095);
                    for a in 0..3 {
                        assert_eq!(
                            ext[a].slots[0], expected,
                            "three n={n} p={p} target={target} lane={a}"
                        );
                    }
                }
            }
        }
    }
}
