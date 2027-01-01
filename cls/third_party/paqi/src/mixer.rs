//! Logistic mixing.

/// A gated linear mixer in the logistic domain.
///
/// Several weight sets ("gates") are kept; the caller selects the one best
/// matching the local context. Weights are 16.16 fixed point.
#[repr(align(16))]
#[derive(Clone, Copy)]
struct Align16([i32; 4]);

/// 16-byte aligned mixer weight storage so paired 128-bit loads/stores on
/// AArch64 row starts stay naturally aligned for every row width that uses
/// them.
#[cfg(target_os = "linux")]
struct WeightStorage {
    ptr: *mut Align16,
    alloc_bytes: usize,
}

#[cfg(target_os = "linux")]
impl WeightStorage {
    fn filled(nblocks: usize, val: i32) -> Self {
        const ALIGN: usize = 2 * 1024 * 1024;
        let bytes = nblocks * core::mem::size_of::<Align16>();
        let alloc_bytes = (bytes + ALIGN - 1) & !(ALIGN - 1);
        let layout = std::alloc::Layout::from_size_align(alloc_bytes, ALIGN).unwrap();
        let ptr = unsafe { std::alloc::alloc(layout) } as *mut Align16;
        if ptr.is_null() {
            std::alloc::handle_alloc_error(layout);
        }
        unsafe {
            crate::hint_huge_pages(ptr as *mut u8, alloc_bytes);
            for i in 0..nblocks {
                ptr.add(i).write(Align16([val; 4]));
            }
        }
        Self { ptr, alloc_bytes }
    }
}

#[cfg(target_os = "linux")]
impl Drop for WeightStorage {
    fn drop(&mut self) {
        const ALIGN: usize = 2 * 1024 * 1024;
        let layout =
            std::alloc::Layout::from_size_align(self.alloc_bytes, ALIGN).unwrap();
        unsafe { std::alloc::dealloc(self.ptr as *mut u8, layout) };
    }
}

struct AlignedWeights {
    #[cfg(target_os = "linux")]
    blocks: WeightStorage,
    #[cfg(not(target_os = "linux"))]
    blocks: Vec<Align16>,
    len: usize,
}

impl AlignedWeights {
    #[inline]
    fn filled(len: usize, val: i32) -> Self {
        let nblocks = (len + 3) / 4;
        #[cfg(target_os = "linux")]
        let blocks = WeightStorage::filled(nblocks, val);
        #[cfg(not(target_os = "linux"))]
        let blocks = vec![Align16([val; 4]); nblocks];
        Self { blocks, len }
    }

    #[inline(always)]
    fn as_ptr(&self) -> *const i32 {
        #[cfg(target_os = "linux")]
        {
            self.blocks.ptr as *const i32
        }
        #[cfg(not(target_os = "linux"))]
        {
            self.blocks.as_ptr() as *const i32
        }
    }

    #[inline(always)]
    fn as_mut_ptr(&mut self) -> *mut i32 {
        #[cfg(target_os = "linux")]
        {
            self.blocks.ptr as *mut i32
        }
        #[cfg(not(target_os = "linux"))]
        {
            self.blocks.as_mut_ptr() as *mut i32
        }
    }
}

impl std::ops::Deref for AlignedWeights {
    type Target = [i32];
    #[inline(always)]
    fn deref(&self) -> &[i32] {
        unsafe { std::slice::from_raw_parts(self.as_ptr(), self.len) }
    }
}

impl std::ops::DerefMut for AlignedWeights {
    #[inline(always)]
    fn deref_mut(&mut self) -> &mut [i32] {
        unsafe { std::slice::from_raw_parts_mut(self.as_mut_ptr(), self.len) }
    }
}

impl PartialEq for AlignedWeights {
    fn eq(&self, other: &Self) -> bool {
        **self == **other
    }
}

impl std::fmt::Debug for AlignedWeights {
    fn fmt(&self, f: &mut std::fmt::Formatter<'_>) -> std::fmt::Result {
        std::fmt::Debug::fmt(&**self, f)
    }
}

pub struct Mixer {
    pub n: usize,
    pub n_sets: usize,
    w: AlignedWeights,
    use_count: Vec<u16>,
    uses: Vec<u16>,
    inputs: Vec<i32>,
    squash_tbl: &'static [i16; 4096],
    pub sel: usize,
    pub pr: i32,
    lr_shift: u32,
}

#[inline(always)]
fn squash_at(tbl: &'static [i16; 4096], x: i32) -> i32 {
    let idx = (x.clamp(-2047, 2047) + 2048) as usize;
    // SAFETY: the clamp keeps `idx` in 0..4096.
    unsafe { *tbl.get_unchecked(idx) as i32 }
}

#[cfg(target_arch = "aarch64")]
#[inline(always)]
unsafe fn sat12(x: i32) -> i32 {
    let mut y = x;
    core::arch::asm!(
        "cmp {y:w}, #2047",
        "csel {y:w}, {y:w}, {hi:w}, lt",
        "cmn {y:w}, #2048",
        "csel {y:w}, {y:w}, {lo:w}, gt",
        y = inout(reg) y,
        lo = in(reg) -2048i32,
        hi = in(reg) 2047i32,
        options(pure, nomem, nostack)
    );
    y
}

#[cfg(target_arch = "aarch64")]
#[inline(always)]
unsafe fn squash_centered(tbl: *const i16, x: i32) -> i32 {
    *tbl.offset(sat12(x) as isize) as i32
}

#[inline(always)]
fn dot_i64(ws: &[i32], xs: &[i32]) -> i64 {
    let n = ws.len().min(xs.len());
    #[cfg(target_arch = "aarch64")]
    unsafe {
        use std::arch::aarch64::*;
        let mut acc0 = vdupq_n_s64(0);
        let mut acc1 = vdupq_n_s64(0);
        let mut acc2 = vdupq_n_s64(0);
        let mut acc3 = vdupq_n_s64(0);
        let mut i = 0usize;
        let wp = ws.as_ptr();
        let xp = xs.as_ptr();
        while i + 8 <= n {
            let w0 = vld1q_s32(wp.add(i));
            let x0 = vld1q_s32(xp.add(i));
            let w1 = vld1q_s32(wp.add(i + 4));
            let x1 = vld1q_s32(xp.add(i + 4));
            acc0 = vmlal_s32(acc0, vget_low_s32(w0), vget_low_s32(x0));
            acc1 = vmlal_high_s32(acc1, w0, x0);
            acc2 = vmlal_s32(acc2, vget_low_s32(w1), vget_low_s32(x1));
            acc3 = vmlal_high_s32(acc3, w1, x1);
            i += 8;
        }
        while i + 4 <= n {
            let w = vld1q_s32(wp.add(i));
            let x = vld1q_s32(xp.add(i));
            acc0 = vmlal_s32(acc0, vget_low_s32(w), vget_low_s32(x));
            acc1 = vmlal_high_s32(acc1, w, x);
            i += 4;
        }
        let acc01 = vaddq_s64(acc0, acc1);
        let acc23 = vaddq_s64(acc2, acc3);
        let acc = vaddq_s64(acc01, acc23);
        let mut sum =
            vgetq_lane_s64::<0>(acc) + vgetq_lane_s64::<1>(acc);
        while i < n {
            sum += (*wp.add(i) as i64) * (*xp.add(i) as i64);
            i += 1;
        }
        return sum;
    }
    #[cfg(not(target_arch = "aarch64"))]
    {
        let mut sum = 0i64;
        for i in 0..n {
            sum += (ws[i] as i64) * (xs[i] as i64);
        }
        sum
    }
}

#[inline(always)]
unsafe fn dot_n12(ws: *const i32, xs: *const i32) -> i64 {
    #[cfg(target_arch = "aarch64")]
    {
        use std::arch::aarch64::*;
        let w0 = vld1q_s32(ws);
        let x0 = vld1q_s32(xs);
        let w1 = vld1q_s32(ws.add(4));
        let x1 = vld1q_s32(xs.add(4));
        let w2 = vld1q_s32(ws.add(8));
        let x2 = vld1q_s32(xs.add(8));
        let mut c = vmull_s32(vget_low_s32(w0), vget_low_s32(x0));
        c = vmlal_high_s32(c, w0, x0);
        c = vmlal_s32(c, vget_low_s32(w1), vget_low_s32(x1));
        c = vmlal_high_s32(c, w1, x1);
        c = vmlal_s32(c, vget_low_s32(w2), vget_low_s32(x2));
        c = vmlal_high_s32(c, w2, x2);
        vaddvq_s64(c)
    }
    #[cfg(not(target_arch = "aarch64"))]
    {
        let mut sum = 0i64;
        for i in 0..12 {
            sum += (*ws.add(i) as i64) * (*xs.add(i) as i64);
        }
        sum
    }
}

#[inline(always)]
unsafe fn dot_n4(ws: *const i32, xs: *const i32) -> i64 {
    #[cfg(target_arch = "aarch64")]
    {
        use std::arch::aarch64::*;
        let w = vld1q_s32(ws);
        let x = vld1q_s32(xs);
        let mut a = vmull_s32(vget_low_s32(w), vget_low_s32(x));
        a = vmlal_high_s32(a, w, x);
        vaddvq_s64(a)
    }
    #[cfg(not(target_arch = "aarch64"))]
    {
        let mut sum = 0i64;
        for i in 0..4 {
            sum += (*ws.add(i) as i64) * (*xs.add(i) as i64);
        }
        sum
    }
}

#[inline(always)]
unsafe fn dot_n8(ws: *const i32, xs: *const i32) -> i64 {
    #[cfg(target_arch = "aarch64")]
    {
        use std::arch::aarch64::*;
        let w0 = vld1q_s32(ws);
        let x0 = vld1q_s32(xs);
        let w1 = vld1q_s32(ws.add(4));
        let x1 = vld1q_s32(xs.add(4));
        let mut a = vmull_s32(vget_low_s32(w0), vget_low_s32(x0));
        a = vmlal_high_s32(a, w0, x0);
        a = vmlal_s32(a, vget_low_s32(w1), vget_low_s32(x1));
        a = vmlal_high_s32(a, w1, x1);
        vaddvq_s64(a)
    }
    #[cfg(not(target_arch = "aarch64"))]
    {
        let mut sum = 0i64;
        for i in 0..8 {
            sum += (*ws.add(i) as i64) * (*xs.add(i) as i64);
        }
        sum
    }
}

#[inline(always)]
fn update_weights_n8(ws: &mut [i32], xs: &[i32], err: i32, lr_shift: u32) {
    debug_assert!(ws.len() >= 8 && xs.len() >= 8);
    #[cfg(target_arch = "aarch64")]
    unsafe {
        use std::arch::aarch64::*;
        macro_rules! upd8 {
            ($sh:expr) => {{
                let verr = vdupq_n_s32(err);
                let wp = ws.as_mut_ptr();
                let xp = xs.as_ptr();
                let w0 = vld1q_s32(wp);
                let x0 = vld1q_s32(xp);
                let w1 = vld1q_s32(wp.add(4));
                let x1 = vld1q_s32(xp.add(4));
                let d0 = vshrq_n_s32::<$sh>(vmulq_s32(verr, x0));
                let d1 = vshrq_n_s32::<$sh>(vmulq_s32(verr, x1));
                let n0 = vaddq_s32(w0, d0);
                let n1 = vaddq_s32(w1, d1);
                vst1q_s32(wp, n0);
                vst1q_s32(wp.add(4), n1);
            }};
        }
        match lr_shift {
            12 => {
                upd8!(12);
                return;
            }
            13 => {
                upd8!(13);
                return;
            }
            _ => {}
        }
    }
    update_weights(&mut ws[..8], &xs[..8], err, lr_shift);
}

#[inline(always)]
unsafe fn update_weights_n8_ptr(wp: *mut i32, xs: &[i32], err: i32, lr_shift: u32) {
    #[cfg(target_arch = "aarch64")]
    {
        use std::arch::aarch64::*;
        macro_rules! upd8 {
            ($sh:expr) => {{
                let verr = vdupq_n_s32(err);
                let xp = xs.as_ptr();
                let w0 = vld1q_s32(wp);
                let x0 = vld1q_s32(xp);
                let w1 = vld1q_s32(wp.add(4));
                let x1 = vld1q_s32(xp.add(4));
                let d0 = vshrq_n_s32::<$sh>(vmulq_s32(verr, x0));
                let d1 = vshrq_n_s32::<$sh>(vmulq_s32(verr, x1));
                vst1q_s32(wp, vaddq_s32(w0, d0));
                vst1q_s32(wp.add(4), vaddq_s32(w1, d1));
            }};
        }
        match lr_shift {
            12 => { upd8!(12); return; }
            13 => { upd8!(13); return; }
            _ => {}
        }
        let verr = vdupq_n_s32(err);
        let vsh = vdupq_n_s32(-(lr_shift as i32));
        let xp = xs.as_ptr();
        let w0 = vld1q_s32(wp);
        let x0 = vld1q_s32(xp);
        let w1 = vld1q_s32(wp.add(4));
        let x1 = vld1q_s32(xp.add(4));
        let d0 = vshlq_s32(vmulq_s32(verr, x0), vsh);
        let d1 = vshlq_s32(vmulq_s32(verr, x1), vsh);
        vst1q_s32(wp, vaddq_s32(w0, d0));
        vst1q_s32(wp.add(4), vaddq_s32(w1, d1));
    }
    #[cfg(not(target_arch = "aarch64"))]
    {
        for i in 0..8usize {
            *wp.add(i) += (err * xs[i]) >> lr_shift;
        }
    }
}

#[inline(always)]
unsafe fn update_weights_n4_prefix_ptr(wp: *mut i32, xs: &[i32], err: i32, lr_shift: u32) {
    #[cfg(target_arch = "aarch64")]
    {
        use std::arch::aarch64::*;
        let verr = vdupq_n_s32(err);
        let xp = xs.as_ptr();
        let w = vld1q_s32(wp);
        let x = vld1q_s32(xp);
        let d = match lr_shift {
            12 => vshrq_n_s32::<12>(vmulq_s32(verr, x)),
            13 => vshrq_n_s32::<13>(vmulq_s32(verr, x)),
            sh => vshlq_s32(vmulq_s32(verr, x), vdupq_n_s32(-(sh as i32))),
        };
        vst1q_s32(wp, vaddq_s32(w, d));
    }
    #[cfg(not(target_arch = "aarch64"))]
    {
        for i in 0..4usize {
            *wp.add(i) += (err * xs[i]) >> lr_shift;
        }
    }
}

#[inline(always)]
fn update_weights_n4_prefix(ws: &mut [i32], xs: &[i32], err: i32, lr_shift: u32) {
    debug_assert!(ws.len() >= 4 && xs.len() >= 4);
    #[cfg(target_arch = "aarch64")]
    unsafe {
        use std::arch::aarch64::*;
        macro_rules! upd4 {
            ($sh:expr) => {{
                let verr = vdupq_n_s32(err);
                let wp = ws.as_mut_ptr();
                let xp = xs.as_ptr();
                let w = vld1q_s32(wp);
                let x = vld1q_s32(xp);
                let d = vshrq_n_s32::<$sh>(vmulq_s32(verr, x));
                let n = vaddq_s32(w, d);
                vst1q_s32(wp, n);
            }};
        }
        match lr_shift {
            12 => {
                upd4!(12);
                return;
            }
            13 => {
                upd4!(13);
                return;
            }
            _ => {}
        }
    }
    update_weights(&mut ws[..4], &xs[..4], err, lr_shift);
}

#[inline(always)]
fn update_weights(ws: &mut [i32], xs: &[i32], err: i32, lr_shift: u32) {
    let n = ws.len().min(xs.len());
    #[cfg(target_arch = "aarch64")]
    {
        macro_rules! simd_upd {
            ($sh:expr) => {
                unsafe {
                    use std::arch::aarch64::*;
                    let mut i = 0usize;
                    let verr = vdupq_n_s32(err);
                    let vlo = vdupq_n_s32(-(1 << 22));
                    let vhi = vdupq_n_s32(1 << 22);
                    let wp = ws.as_mut_ptr();
                    let xp = xs.as_ptr();
                    while i + 8 <= n {
                        let w0 = vld1q_s32(wp.add(i));
                        let x0 = vld1q_s32(xp.add(i));
                        let w1 = vld1q_s32(wp.add(i + 4));
                        let x1 = vld1q_s32(xp.add(i + 4));
                        let d0 = vshrq_n_s32::<$sh>(vmulq_s32(verr, x0));
                        let d1 = vshrq_n_s32::<$sh>(vmulq_s32(verr, x1));
                        let n0 = vminq_s32(vmaxq_s32(vaddq_s32(w0, d0), vlo), vhi);
                        let n1 = vminq_s32(vmaxq_s32(vaddq_s32(w1, d1), vlo), vhi);
                        vst1q_s32(wp.add(i), n0);
                        vst1q_s32(wp.add(i + 4), n1);
                        i += 8;
                    }
                    while i + 4 <= n {
                        let w = vld1q_s32(wp.add(i));
                        let x = vld1q_s32(xp.add(i));
                        let d = vshrq_n_s32::<$sh>(vmulq_s32(verr, x));
                        let nw = vminq_s32(vmaxq_s32(vaddq_s32(w, d), vlo), vhi);
                        vst1q_s32(wp.add(i), nw);
                        i += 4;
                    }
                    while i < n {
                        let d = (err * *xp.add(i)) >> $sh;
                        *wp.add(i) = (*wp.add(i) + d).clamp(-(1 << 22), 1 << 22);
                        i += 1;
                    }
                }
            };
        }
        match lr_shift {
            10 => {
                simd_upd!(10);
                return;
            }
            11 => {
                simd_upd!(11);
                return;
            }
            12 => {
                simd_upd!(12);
                return;
            }
            13 => {
                simd_upd!(13);
                return;
            }
            _ => {}
        }
        if (8..=24).contains(&lr_shift) {
            // Adaptive/general learning-rate shifts: NEON has a single
            // variable arithmetic-shift instruction (negative count = right
            // shift), so arbitrary shifts stay vectorised and match the
            // scalar `(err * x) >> lr_shift` result bit for bit.
            unsafe {
                use std::arch::aarch64::*;
                let verr = vdupq_n_s32(err);
                let vsh = vdupq_n_s32(-(lr_shift as i32));
                let vlo = vdupq_n_s32(-(1 << 22));
                let vhi = vdupq_n_s32(1 << 22);
                let wp = ws.as_mut_ptr();
                let xp = xs.as_ptr();
                let mut i = 0usize;
                while i + 8 <= n {
                    let w0 = vld1q_s32(wp.add(i));
                    let x0 = vld1q_s32(xp.add(i));
                    let w1 = vld1q_s32(wp.add(i + 4));
                    let x1 = vld1q_s32(xp.add(i + 4));
                    let d0 = vshlq_s32(vmulq_s32(verr, x0), vsh);
                    let d1 = vshlq_s32(vmulq_s32(verr, x1), vsh);
                    let n0 = vminq_s32(vmaxq_s32(vaddq_s32(w0, d0), vlo), vhi);
                    let n1 = vminq_s32(vmaxq_s32(vaddq_s32(w1, d1), vlo), vhi);
                    vst1q_s32(wp.add(i), n0);
                    vst1q_s32(wp.add(i + 4), n1);
                    i += 8;
                }
                while i + 4 <= n {
                    let w = vld1q_s32(wp.add(i));
                    let x = vld1q_s32(xp.add(i));
                    let d = vshlq_s32(vmulq_s32(verr, x), vsh);
                    let nw = vminq_s32(vmaxq_s32(vaddq_s32(w, d), vlo), vhi);
                    vst1q_s32(wp.add(i), nw);
                    i += 4;
                }
                while i < n {
                    let d = (err * *xp.add(i)) >> lr_shift;
                    *wp.add(i) = (*wp.add(i) + d).clamp(-(1 << 22), 1 << 22);
                    i += 1;
                }
                return;
            }
        }
    }
    for i in 0..n {
        let d = (err * xs[i]) >> lr_shift;
        ws[i] = (ws[i] + d).clamp(-(1 << 22), 1 << 22);
    }
}

#[cfg(target_arch = "aarch64")]
#[inline(never)]
unsafe fn update_three_n24_large_const<const SB: i32>(
    pa: *mut i32,
    pb: *mut i32,
    pc: *mut i32,
    xp: *const i32,
    ea: i32,
    eb: i32,
    ec: i32,
) {
    use std::arch::aarch64::*;
    let va = vdupq_n_s32(ea);
    let vb = vdupq_n_s32(eb);
    let vc = vdupq_n_s32(ec);
    macro_rules! upd_step {
        ($i:expr) => {{
            let x = vld1q_s32(xp.add($i));
            let wa = vld1q_s32(pa.add($i));
            let wb = vld1q_s32(pb.add($i));
            let wc = vld1q_s32(pc.add($i));
            let na = vsraq_n_s32::<11>(wa, vmulq_s32(va, x));
            let nb = vsraq_n_s32::<SB>(wb, vmulq_s32(vb, x));
            let nc = vsraq_n_s32::<12>(wc, vmulq_s32(vc, x));
            vst1q_s32(pa.add($i), na);
            vst1q_s32(pb.add($i), nb);
            vst1q_s32(pc.add($i), nc);
        }};
    }
    upd_step!(0);
    upd_step!(4);
    upd_step!(8);
    upd_step!(12);
    upd_step!(16);
}

#[cfg(target_arch = "aarch64")]
type Row24Cache = [std::arch::aarch64::int32x4_t; 5];
#[cfg(not(target_arch = "aarch64"))]
type Row24Cache = [i32; 1];

/// Load two adjacent 4-lane i32 input vectors with one AArch64 LDP.
#[cfg(target_arch = "aarch64")]
#[inline(always)]
unsafe fn load_pair_s32(
    p: *const i32,
) -> (std::arch::aarch64::int32x4_t, std::arch::aarch64::int32x4_t) {
    use std::arch::aarch64::*;
    let a: int32x4_t;
    let b: int32x4_t;
    core::arch::asm!(
        "ldp {a:q}, {b:q}, [{p}]",
        a = out(vreg) a,
        b = out(vreg) b,
        p = in(reg) p,
        options(nostack, preserves_flags, readonly)
    );
    (a, b)
}

/// Load four consecutive int32x4 input vectors with one LD1 structure load.
#[cfg(target_arch = "aarch64")]
#[inline(always)]
unsafe fn load_quad_s32(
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
        "ld1 {{v0.4s, v1.4s, v2.4s, v3.4s}}, [{p}]",
        out("v0") a,
        out("v1") b,
        out("v2") c,
        out("v3") d,
        p = in(reg) p,
        options(nostack, preserves_flags, readonly)
    );
    (a, b, c, d)
}

/// Load inputs starting at lane 8 (32-byte displacement) with one LDP.
#[cfg(target_arch = "aarch64")]
#[inline(always)]
unsafe fn load_pair_s32_32(
    p: *const i32,
) -> (std::arch::aarch64::int32x4_t, std::arch::aarch64::int32x4_t) {
    use std::arch::aarch64::*;
    let a: int32x4_t;
    let b: int32x4_t;
    core::arch::asm!(
        "ldp {a:q}, {b:q}, [{p}, #32]",
        a = out(vreg) a,
        b = out(vreg) b,
        p = in(reg) p,
        options(nostack, preserves_flags, readonly)
    );
    (a, b)
}

/// Store two adjacent 4-lane i32 vectors with one AArch64 STP.
#[cfg(target_arch = "aarch64")]
#[inline(always)]
unsafe fn store_pair_s32(
    p: *mut i32,
    a: std::arch::aarch64::int32x4_t,
    b: std::arch::aarch64::int32x4_t,
) {
    core::arch::asm!(
        "stp {a:q}, {b:q}, [{p}]",
        a = in(vreg) a,
        b = in(vreg) b,
        p = in(reg) p,
        options(nostack, preserves_flags)
    );
}

/// Store two adjacent 4-lane i32 vectors at displacement 32 with one STP.
#[cfg(target_arch = "aarch64")]
#[inline(always)]
unsafe fn store_pair_s32_32(
    p: *mut i32,
    a: std::arch::aarch64::int32x4_t,
    b: std::arch::aarch64::int32x4_t,
) {
    core::arch::asm!(
        "stp {a:q}, {b:q}, [{p}, #32]",
        a = in(vreg) a,
        b = in(vreg) b,
        p = in(reg) p,
        options(nostack, preserves_flags)
    );
}

/// Five-chunk width-20 gate dot product with independent low/high 64-bit
/// accumulators. The asm block prevents LLVM from collapsing the two halves
/// into a single serial multiply-accumulate chain on the decode critical path.
#[cfg(target_arch = "aarch64")]
#[inline(always)]
unsafe fn gate_dot5(
    x0: std::arch::aarch64::int32x4_t,
    x1: std::arch::aarch64::int32x4_t,
    x2: std::arch::aarch64::int32x4_t,
    x3: std::arch::aarch64::int32x4_t,
    x4: std::arch::aarch64::int32x4_t,
    w0: std::arch::aarch64::int32x4_t,
    w1: std::arch::aarch64::int32x4_t,
    w2: std::arch::aarch64::int32x4_t,
    w3: std::arch::aarch64::int32x4_t,
    w4: std::arch::aarch64::int32x4_t,
) -> std::arch::aarch64::int64x2_t {
    let lo: std::arch::aarch64::int64x2_t;
    let hi: std::arch::aarch64::int64x2_t;
    core::arch::asm!(
        "smull {lo:v}.2d, {w0:v}.2s, {x0:v}.2s",
        "smull2 {hi:v}.2d, {w0:v}.4s, {x0:v}.4s",
        "smlal {lo:v}.2d, {w1:v}.2s, {x1:v}.2s",
        "smlal2 {hi:v}.2d, {w1:v}.4s, {x1:v}.4s",
        "smlal {lo:v}.2d, {w2:v}.2s, {x2:v}.2s",
        "smlal2 {hi:v}.2d, {w2:v}.4s, {x2:v}.4s",
        "smlal {lo:v}.2d, {w3:v}.2s, {x3:v}.2s",
        "smlal2 {hi:v}.2d, {w3:v}.4s, {x3:v}.4s",
        "smlal {lo:v}.2d, {w4:v}.2s, {x4:v}.2s",
        "smlal2 {hi:v}.2d, {w4:v}.4s, {x4:v}.4s",
        "add {lo:v}.2d, {lo:v}.2d, {hi:v}.2d",
        lo = out(vreg) lo,
        hi = out(vreg) hi,
        w0 = in(vreg) w0,
        w1 = in(vreg) w1,
        w2 = in(vreg) w2,
        w3 = in(vreg) w3,
        w4 = in(vreg) w4,
        x0 = in(vreg) x0,
        x1 = in(vreg) x1,
        x2 = in(vreg) x2,
        x3 = in(vreg) x3,
        x4 = in(vreg) x4,
        options(pure, nomem, nostack, preserves_flags)
    );
    lo
}

/// Duplicate the horizontal pairwise sum of a two-lane i64 vector back into
/// both lanes with one ADDP.
#[cfg(target_arch = "aarch64")]
#[inline(always)]
unsafe fn pair_sum_dup_s64(v: std::arch::aarch64::int64x2_t) -> std::arch::aarch64::int64x2_t {
    let out: std::arch::aarch64::int64x2_t;
    core::arch::asm!(
        "addp {out:v}.2d, {v:v}.2d, {v:v}.2d",
        out = out(vreg) out,
        v = in(vreg) v,
        options(pure, nomem, nostack, preserves_flags)
    );
    out
}

/// Four-lane i32 dot product widened to two i64 lanes. Keeps the input
/// vector intact so the same vector can be reused for the output weight
/// update without rebuilding its 64-bit halves.
#[cfg(target_arch = "aarch64")]
#[inline(always)]
unsafe fn dot4_n32_wide(
    w: std::arch::aarch64::int32x4_t,
    x: std::arch::aarch64::int32x4_t,
) -> std::arch::aarch64::int64x2_t {
    let mut acc: std::arch::aarch64::int64x2_t;
    core::arch::asm!(
        "smull {acc:v}.2d, {w:v}.2s, {x:v}.2s",
        acc = out(vreg) acc,
        w = in(vreg) w,
        x = in(vreg) x,
        options(pure, nomem, nostack, preserves_flags)
    );
    core::arch::asm!(
        "smlal2 {acc:v}.2d, {w:v}.4s, {x:v}.4s",
        acc = inout(vreg) acc,
        w = in(vreg) w,
        x = in(vreg) x,
        options(pure, nomem, nostack, preserves_flags)
    );
    acc
}

impl Mixer {
    #[inline(always)]
    pub fn uses_raw_ptr(&self) -> *mut u16 {
        self.uses.as_ptr() as *mut u16
    }

    #[inline(always)]
    pub fn bump_use_count_lr_large_ptr(uses: *mut u16, sel: usize) -> u32 {
        unsafe {
            let p = uses.add(sel);
            let old = *p as u32;
            let c = if old > 12288 { old } else { old + 1 };
            *p = c as u16;
            if c <= 1280 { 10 } else if c <= 12288 { 12 } else { 13 }
        }
    }

    /// Decode-fused small mixer chain: two width-16 gates and the width-5
    /// output gate. The bit is decoded after the output probability and all
    /// weight rows are updated in place without reloading them.
    #[inline(always)]
    #[cfg(feature = "decoder")]
    pub fn decode_update_two_n16_n5<const BP: usize>(
        pa: *mut i32,
        pb: *mut i32,
        pout: *mut i32,
        pout_pred: *mut i32,
        inputs: &[i32],
        ext_logits: &[i32; 3],
        stretch: &'static [i16; 4097],
        squash: &'static [i16; 4096],
        squash_ctr: *const i16,
        gate_ctr: *const i16,
        dec: &mut crate::arith::Decoder<'_>,
        rm_cache: &mut crate::model::FlatRmCache,
        rm_rows: *const usize,
    ) -> u32 {
        debug_assert!(inputs.len() >= 8);
        #[cfg(target_arch = "aarch64")]
        unsafe {
            use std::arch::aarch64::*;
            let _ = (stretch, squash);
            let xp = inputs.as_ptr();
            let x01 = load_pair_s32(xp);
            let x0 = x01.0;
            let x1 = x01.1;
            let wa0 = vld1q_s32(pa);
            let wb0 = vld1q_s32(pb);
            let wa1 = vld1q_s32(pa.add(4));
            let wb1 = vld1q_s32(pb.add(4));
            let x0lo = vget_low_s32(x0);
            let x1lo = vget_low_s32(x1);
            let mut va0 = vmull_s32(vget_low_s32(wa0), x0lo);
            let mut va1 = vmull_high_s32(wa0, x0);
            let mut vb0 = vmull_s32(vget_low_s32(wb0), x0lo);
            let mut vb1 = vmull_high_s32(wb0, x0);
            va0 = vmlal_s32(va0, vget_low_s32(wa1), x1lo);
            va1 = vmlal_high_s32(va1, wa1, x1);
            vb0 = vmlal_s32(vb0, vget_low_s32(wb1), x1lo);
            vb1 = vmlal_high_s32(vb1, wb1, x1);
            // Pair both 64-bit gate dots, narrow both lanes, and clamp each
            // index to signed 12 bits before the centered table loads.
            // Saturating shifts avoid loading vector min/max constants.
            let sums = vpaddq_s64(vaddq_s64(va0, va1), vaddq_s64(vb0, vb1));
            let shifted = vshrn_n_s64::<16>(sums);
            let clamped = vshr_n_s32::<20>(vqshl_n_s32::<20>(shifted));
            let xa = vget_lane_s32::<0>(clamped);
            let xb = vget_lane_s32::<1>(clamped);
            let pra = *squash_ctr.offset(xa as isize) as i32;
            let l0 = *gate_ctr.offset(xa as isize) as i32;
            let prb = *squash_ctr.offset(xb as isize) as i32;
            let l1 = *gate_ctr.offset(xb as isize) as i32;
            let (p, bit, err) = if BP >= 4 {
                let mut xout = vdupq_n_s32(0);
                xout = vsetq_lane_s32::<0>(l0, xout);
                xout = vsetq_lane_s32::<1>(l1, xout);
                xout = vsetq_lane_s32::<2>(ext_logits[0], xout);
                xout = vsetq_lane_s32::<3>(ext_logits[1], xout);
                let wout = vld1q_s32(pout);
                let qout = vld1q_s32(pout_pred);
                let wsum = vaddq_s32(wout, qout);
                let w4v = *pout.add(4);
                let q4v = *pout_pred.add(4);
                let acc = dot4_n32_wide(wsum, xout);
                let dot = vaddvq_s64(acc)
                    + ((w4v + q4v) as i64) * (ext_logits[2] as i64);
                let p = squash_centered(squash_ctr, (dot >> 16) as i32);
                let bit = dec.decode_raw(p as u32);
                #[cfg(target_arch = "aarch64")]
                if BP < 7 {
                    crate::model::flat_rm_small_update(
                        rm_cache, rm_rows, bit, 64u16 >> BP,
                    );
                }
                let err = bit as i32 * 4096 - p;
                let verr = vdupq_n_s32(err);
                let d = vmulq_s32(verr, xout);
                vst1q_s32(pout, vsraq_n_s32::<13>(wout, d));
                vst1q_s32(pout_pred, vrsraq_n_s32::<14>(qout, d));
                let p4 = err * ext_logits[2];
                *pout.add(4) = w4v + (p4 >> 13);
                *pout_pred.add(4) = q4v + ((p4 + (1 << 13)) >> 14);
                (p, bit, err)
            } else {
                let dot = (*pout as i64) * (l0 as i64)
                    + (*pout.add(1) as i64) * (l1 as i64);
                let p = squash_centered(squash_ctr, (dot >> 16) as i32);
                let bit = dec.decode_raw(p as u32);
                #[cfg(target_arch = "aarch64")]
                if BP < 7 {
                    crate::model::flat_rm_small_update(
                        rm_cache, rm_rows, bit, 64u16 >> BP,
                    );
                }
                let err = bit as i32 * 4096 - p;
                *pout += (err * l0) >> 13;
                *pout.add(1) += (err * l1) >> 13;
                (p, bit, err)
            };
            let _ = (p, err);
            let target = bit as i32 * 4096;
            let ea = target - pra;
            let eb = target - prb;
            let va = vdupq_n_s32(ea);
            let vb = vdupq_n_s32(eb);
            let nwa0 = vsraq_n_s32::<11>(wa0, vmulq_s32(va, x0));
            let nwa1 = vsraq_n_s32::<11>(wa1, vmulq_s32(va, x1));
            let nwb0 = vsraq_n_s32::<11>(wb0, vmulq_s32(vb, x0));
            let nwb1 = vsraq_n_s32::<11>(wb1, vmulq_s32(vb, x1));
            std::ptr::write(pa as *mut [int32x4_t; 2], [nwa0, nwa1]);
            std::ptr::write(pb as *mut [int32x4_t; 2], [nwb0, nwb1]);
            dec.renorm();
            bit
        }
        #[cfg(not(target_arch = "aarch64"))]
        unsafe {
            let _ = (squash_ctr, gate_ctr);
            dec.renorm();
            let mut dota = 0i64;
            let mut dotb = 0i64;
            for i in 0..8usize {
                let x = inputs[i] as i64;
                dota += (*pa.add(i) as i64) * x;
                dotb += (*pb.add(i) as i64) * x;
            }
            let pra = squash_at(squash, (dota >> 16) as i32);
            let prb = squash_at(squash, (dotb >> 16) as i32);
            let l0 = *stretch.get_unchecked(pra as usize) as i32;
            let l1 = *stretch.get_unchecked(prb as usize) as i32;
            let (p, bit) = if BP >= 4 {
                let logits = [l0, l1, ext_logits[0], ext_logits[1], ext_logits[2]];
                let mut dot = 0i64;
                for i in 0..5usize {
                    dot += ((*pout.add(i) + *pout_pred.add(i)) as i64)
                        * (logits[i] as i64);
                }
                let p = squash_at(squash, (dot >> 16) as i32);
                let bit = dec.decode_raw(p as u32);
                #[cfg(target_arch = "aarch64")]
                if BP < 7 {
                    crate::model::flat_rm_small_update(
                        rm_cache, rm_rows, bit, 64u16 >> BP,
                    );
                }
                let err = bit as i32 * 4096 - p;
                for i in 0..5usize {
                    let x = logits[i];
                    *pout.add(i) += (err * x) >> 13;
                    *pout_pred.add(i) += (err * x + (1 << 13)) >> 14;
                }
                (p, bit)
            } else {
                let dot = (*pout as i64) * (l0 as i64)
                    + (*pout.add(1) as i64) * (l1 as i64);
                let p = squash_at(squash, (dot >> 16) as i32);
                let bit = dec.decode_raw(p as u32);
                #[cfg(target_arch = "aarch64")]
                if BP < 7 {
                    crate::model::flat_rm_small_update(
                        rm_cache, rm_rows, bit, 64u16 >> BP,
                    );
                }
                let err = bit as i32 * 4096 - p;
                *pout += (err * l0) >> 13;
                *pout.add(1) += (err * l1) >> 13;
                (p, bit)
            };
            let _ = p;
            let target = bit as i32 * 4096;
            let ea = target - pra;
            let eb = target - prb;
            for i in 0..8usize {
                let x = inputs[i];
                *pa.add(i) += (ea * x) >> 11;
                *pb.add(i) += (eb * x) >> 11;
            }
            bit
        }
    }

    /// Decode-fused large mixer chain: three width-24 gates and the width-8
    /// output gate.
    #[inline(always)]
    #[cfg(feature = "decoder")]
    pub fn decode_update_three_n24_n8<const BP: usize, const EXT: bool>(
        pa: *mut i32,
        pb: *mut i32,
        pc: *mut i32,
        pout: *mut i32,
        inputs: &[i32],
        stretch: &'static [i16; 4097],
        squash: &'static [i16; 4096],
        squash_ctr: *const i16,
        gate_ctr: *const i16,
        l3_clamp: *const i16,
        s2: u32,
        pa_cache: &mut Row24Cache,
        dec: &mut crate::arith::Decoder<'_>,
        rm_cache: &mut crate::model::FlatRmCache,
        rm_rows: *const usize,
    ) -> u32 {
        debug_assert!(inputs.len() >= 20);
        #[cfg(target_arch = "aarch64")]
        unsafe {
            use std::arch::aarch64::*;
            let _ = (pa, stretch, squash);
            let xp = inputs.as_ptr();
            let (x0, x1, x2, x3) = load_quad_s32(xp);
            let x4 = vld1q_s32(xp.add(16));
            let wa0 = pa_cache[0];
            let wb0 = vld1q_s32(pb);
            let wc0 = vld1q_s32(pc);
            let wa1 = pa_cache[1];
            let wb1 = vld1q_s32(pb.add(4));
            let wc1 = vld1q_s32(pc.add(4));
            let wa2 = pa_cache[2];
            let wb2 = vld1q_s32(pb.add(8));
            let wc2 = vld1q_s32(pc.add(8));
            let wa3 = pa_cache[3];
            let wb3 = vld1q_s32(pb.add(12));
            let wc3 = vld1q_s32(pc.add(12));
            let wa4 = pa_cache[4];
            let wb4 = vld1q_s32(pb.add(16));
            let wc4 = vld1q_s32(pc.add(16));
            let da = gate_dot5(x0, x1, x2, x3, x4, wa0, wa1, wa2, wa3, wa4);
            let db = gate_dot5(x0, x1, x2, x3, x4, wb0, wb1, wb2, wb3, wb4);
            let dc = gate_dot5(x0, x1, x2, x3, x4, wc0, wc1, wc2, wc3, wc4);
            // Pack all three 64-bit gate dots, narrow them together, and
            // clamp every index to signed 12 bits with one saturating shift
            // pair instead of loading vector min/max constants.
            let sums_ab = vpaddq_s64(da, db);
            let sums_cc = pair_sum_dup_s64(dc);
            let shifted = vcombine_s32(
                vshrn_n_s64::<16>(sums_ab),
                vshrn_n_s64::<16>(sums_cc),
            );
            let clamped = vshrq_n_s32::<20>(vqshlq_n_s32::<20>(shifted));
            let xa = vgetq_lane_s32::<0>(clamped);
            let xb = vgetq_lane_s32::<1>(clamped);
            let xc = vgetq_lane_s32::<2>(clamped);
            let pra = *squash_ctr.offset(xa as isize) as i32;
            let l0 = *gate_ctr.offset(xa as isize) as i32;
            let prb = *squash_ctr.offset(xb as isize) as i32;
            let l1 = *gate_ctr.offset(xb as isize) as i32;
            let prc = *squash_ctr.offset(xc as isize) as i32;
            let l2 = *gate_ctr.offset(xc as isize) as i32;
            let bit = if BP >= 4 {
                let mut xout0 = vdupq_n_s32(0);
                xout0 = vsetq_lane_s32::<0>(l0, xout0);
                xout0 = vsetq_lane_s32::<1>(l1, xout0);
                xout0 = vsetq_lane_s32::<2>(l2, xout0);
                let l3 = *l3_clamp.offset((3 * l0 + l1 - l2) as isize) as i32;
                xout0 = vsetq_lane_s32::<3>(l3, xout0);
                let wout0 = vld1q_s32(pout);
                let acc = dot4_n32_wide(wout0, xout0);
                let sums = pair_sum_dup_s64(acc);
                let narrowed = vshrn_n_s64::<16>(sums);
                let idxv = vshr_n_s32::<20>(vqshl_n_s32::<20>(narrowed));
                let p = *squash_ctr.offset(vget_lane_s32::<0>(idxv) as isize) as i32;
                let bit = dec.decode_raw(p as u32);
                #[cfg(target_arch = "aarch64")]
                if BP < 7 {
                    crate::model::flat_rm_large_update::<EXT>(
                        rm_cache, rm_rows, bit, 64u16 >> BP,
                    );
                }
                let err = bit as i32 * 4096 - p;
                let verr = vdupq_n_s32(err);
                vst1q_s32(pout, vrsraq_n_s32::<14>(wout0, vmulq_s32(verr, xout0)));
                bit
            } else {
                let mut xout0 = vdupq_n_s32(0);
                xout0 = vsetq_lane_s32::<0>(l0, xout0);
                xout0 = vsetq_lane_s32::<1>(l1, xout0);
                xout0 = vsetq_lane_s32::<2>(l2, xout0);
                let l3 = *l3_clamp.offset((3 * l0 + l1 - l2) as isize) as i32;
                xout0 = vsetq_lane_s32::<3>(l3, xout0);
                let wout0 = vld1q_s32(pout);
                let acc = dot4_n32_wide(wout0, xout0);
                let sums = pair_sum_dup_s64(acc);
                let narrowed = vshrn_n_s64::<16>(sums);
                let idxv = vshr_n_s32::<20>(vqshl_n_s32::<20>(narrowed));
                let p = *squash_ctr.offset(vget_lane_s32::<0>(idxv) as isize) as i32;
                let bit = dec.decode_raw(p as u32);
                #[cfg(target_arch = "aarch64")]
                if BP < 7 {
                    crate::model::flat_rm_large_update::<EXT>(
                        rm_cache, rm_rows, bit, 64u16 >> BP,
                    );
                }
                let err = bit as i32 * 4096 - p;
                let verr = vdupq_n_s32(err);
                vst1q_s32(pout, vrsraq_n_s32::<14>(wout0, vmulq_s32(verr, xout0)));
                bit
            };
            let target = bit as i32 * 4096;
            let ea = target - pra;
            let eb = target - prb;
            let ec = target - prc;
            let va = vdupq_n_s32(ea);
            // Scaling eb by 2^(13-s2) turns the variable rounding shift into a
            // fixed 13-bit rounding shift-add. The product is bounded by
            // 4095 * 8 * 2047 ~ 67M, so no 32-bit overflow or precision is lost.
            let eb_scaled = eb.wrapping_shl(13 - s2);
            let vb = vdupq_n_s32(eb_scaled);
            let vc = vdupq_n_s32(ec);
            macro_rules! upd_pair {
                ($i0:expr, $j0:expr, $wa0:expr, $wb0:expr, $i1:expr, $j1:expr, $wa1:expr, $wb1:expr, $off:expr) => {{
                    let xs = if $i0 == 0 {
                        load_pair_s32(xp)
                    } else {
                        load_pair_s32_32(xp)
                    };
                    let x0 = xs.0;
                    let x1 = xs.1;
                    pa_cache[$j0] = vsraq_n_s32::<11>($wa0, vmulq_s32(va, x0));
                    let pb0 = vrsraq_n_s32::<13>($wb0, vmulq_s32(vb, x0));
                    let wc0 = vld1q_s32(pc.add($i0));
                    let new0 = vrsraq_n_s32::<12>(wc0, vmulq_s32(vc, x0));
                    pa_cache[$j1] = vsraq_n_s32::<11>($wa1, vmulq_s32(va, x1));
                    let pb1 = vrsraq_n_s32::<13>($wb1, vmulq_s32(vb, x1));
                    let wc1 = vld1q_s32(pc.add($i1));
                    let new1 = vrsraq_n_s32::<12>(wc1, vmulq_s32(vc, x1));
                    std::ptr::write(pb.add($off) as *mut [int32x4_t; 2], [pb0, pb1]);
                    std::ptr::write(pc.add($off) as *mut [int32x4_t; 2], [new0, new1]);
                }};
            }
            upd_pair!(0, 0, wa0, wb0, 4, 1, wa1, wb1, 0);
            upd_pair!(8, 2, wa2, wb2, 12, 3, wa3, wb3, 8);
            {
                let x = vld1q_s32(xp.add(16));
                pa_cache[4] = vsraq_n_s32::<11>(wa4, vmulq_s32(va, x));
                vst1q_s32(pb.add(16), vrsraq_n_s32::<13>(wb4, vmulq_s32(vb, x)));
                let wc = vld1q_s32(pc.add(16));
                vst1q_s32(pc.add(16), vrsraq_n_s32::<12>(wc, vmulq_s32(vc, x)));
            }
            dec.renorm();
            bit
        }
        #[cfg(not(target_arch = "aarch64"))]
        unsafe {
            let _ = (pa_cache, squash_ctr, gate_ctr, l3_clamp);
            let mut dota = 0i64;
            let mut dotb = 0i64;
            let mut dotc = 0i64;
            for i in 0..20usize {
                let x = inputs[i] as i64;
                dota += (*pa.add(i) as i64) * x;
                dotb += (*pb.add(i) as i64) * x;
                dotc += (*pc.add(i) as i64) * x;
            }
            let pra = squash_at(squash, (dota >> 16) as i32);
            let prb = squash_at(squash, (dotb >> 16) as i32);
            let prc = squash_at(squash, (dotc >> 16) as i32);
            let l0 = *stretch.get_unchecked(pra as usize) as i32;
            let l1 = *stretch.get_unchecked(prb as usize) as i32;
            let l2 = *stretch.get_unchecked(prc as usize) as i32;
            let bit = if BP >= 4 {
                let logits = [l0, l1, l2, ((3 * l0 + l1 - l2) / 2).clamp(-448, 448)];
                let mut dot = 0i64;
                for i in 0..4usize {
                    dot += (*pout.add(i) as i64) * (logits[i] as i64);
                }
                let p = squash_at(squash, (dot >> 16) as i32);
                let bit = dec.decode(p as u32);
                let err = bit as i32 * 4096 - p;
                for i in 0..4usize {
                    *pout.add(i) += ((err * logits[i]) + (1 << 13)) >> 14;
                }
                bit
            } else {
                let logits = [l0, l1, l2, ((3 * l0 + l1 - l2) / 2).clamp(-640, 640)];
                let mut dot = 0i64;
                for i in 0..4usize {
                    dot += (*pout.add(i) as i64) * (logits[i] as i64);
                }
                let p = squash_at(squash, (dot >> 16) as i32);
                let bit = dec.decode(p as u32);
                let err = bit as i32 * 4096 - p;
                for i in 0..4usize {
                    *pout.add(i) += ((err * logits[i]) + (1 << 13)) >> 14;
                }
                bit
            };
            let target = bit as i32 * 4096;
            let ea = target - pra;
            let eb = target - prb;
            let ec = target - prc;
            for i in 0..20usize {
                let x = inputs[i];
                *pa.add(i) += (ea * x) >> 11;
                *pb.add(i) += ((eb * x) + (1 << (s2 - 1))) >> s2;
                *pc.add(i) += ((ec * x) + (1 << 11)) >> 12;
            }
            bit
        }
    }

}


#[inline(always)]
unsafe fn store_u16_block8(ptr: *mut u16, v: u16) {
    #[cfg(target_arch = "aarch64")]
    {
        use std::arch::aarch64::*;
        vst1q_u16(ptr, vdupq_n_u16(v));
    }
    #[cfg(not(target_arch = "aarch64"))]
    {
        let mut i = 0usize;
        while i < 8 {
            *ptr.add(i) = v;
            i += 1;
        }
    }
}

impl Mixer {
    pub fn new(n: usize, n_sets: usize) -> Self {
        Self::with_lr(n, n_sets, 14)
    }

    pub fn with_lr(n: usize, n_sets: usize, lr_shift: u32) -> Self {
        Self::with_lr_scaled(n, n, n_sets, lr_shift)
    }

    /// Mixer with `n` stored inputs whose initial weight uses denominator
    /// `init_div`. This allows structurally zero inputs to be omitted without
    /// changing the weights of the remaining inputs.
    pub fn with_lr_scaled(n: usize, init_div: usize, n_sets: usize, lr_shift: u32) -> Self {
        Self {
            n,
            n_sets,
            w: AlignedWeights::filled(
                n * n_sets,
                (65536 / init_div.max(1) as i32).max(1),
            ),
            use_count: vec![0; n_sets],
            uses: vec![0; n_sets],
            inputs: vec![0; n],
            squash_tbl: std::sync::LazyLock::force(&crate::tables::SQUASH),
            sel: 0,
            pr: 2048,
            lr_shift: lr_shift.clamp(8, 24),
        }
    }

    /// Zero-initialised mixer used as an accumulation table.
    pub fn zeroed(n: usize, n_sets: usize) -> Self {
        Self {
            n,
            n_sets,
            w: AlignedWeights::filled(n * n_sets, 0),
            use_count: vec![0; n_sets],
            uses: vec![0; n_sets],
            inputs: vec![0; n],
            squash_tbl: std::sync::LazyLock::force(&crate::tables::SQUASH),
            sel: 0,
            pr: 2048,
            lr_shift: 12,
        }
    }

    #[inline(always)]
    pub fn squash_table(&self) -> &'static [i16; 4096] {
        self.squash_tbl
    }

    #[inline(always)]
    pub fn set_squash_table(&mut self, tbl: &'static [i16; 4096]) {
        self.squash_tbl = tbl;
    }

    #[inline(always)]
    pub fn row_ptr(&self, sel: usize, width: usize) -> *const i32 {
        unsafe { self.w.as_ptr().add(sel * width) }
    }

    #[inline(always)]
    pub fn row_ptr_mut(&mut self, sel: usize, width: usize) -> *mut i32 {
        unsafe { self.w.as_mut_ptr().add(sel * width) }
    }

    #[inline(always)]
    pub fn row_base_ptr(&self) -> *mut i32 {
        self.w.as_ptr() as *mut i32
    }

    /// Prefetch a gate row's usage counters.
    #[inline(always)]
    pub fn prefetch_uses(&self, sel: usize) {
        debug_assert!(sel < self.uses.len());
        let p = unsafe { self.uses.as_ptr().add(sel) } as *const u32;
        crate::tables::prefetch_l1_ptr(p);
    }

    /// Prefetch a gate row's warmup counter.
    #[inline(always)]
    pub fn prefetch_use_count(&self, sel: usize) {
        debug_assert!(sel < self.use_count.len());
        let p = unsafe { self.use_count.as_ptr().add(sel) } as *const u32;
        crate::tables::prefetch_l1_ptr(p);
    }

    /// Prefetch a gate row's weights ahead of the next prediction/update.
    #[inline(always)]
    pub fn prefetch_row(&self, sel: usize) {
        debug_assert!(sel < self.n_sets);
        let base = sel * self.n;
        // SAFETY: sel is a valid row index.
        let p = unsafe { self.w.as_ptr().add(base) } as *const u32;
        crate::tables::prefetch_l1_ptr(p);
        if self.n >= 8 {
            let last = unsafe { self.w.as_ptr().add(base + self.n - 1) } as *const u32;
            crate::tables::prefetch_l1_ptr(last);
        }
    }

    /// Prefetch a width-24 gate row without runtime width checks.
    #[inline(always)]
    pub fn prefetch_row_24(&self, sel: usize) {
        debug_assert!(sel < self.n_sets && self.n == 24);
        let base = sel * 24;
        unsafe {
            let p = self.w.as_ptr().add(base);
            crate::tables::prefetch_l1_ptr(p as *const u32);
            crate::tables::prefetch_l1_ptr(p.add(23) as *const u32);
        }
    }

    /// Prefetch a width-8 gate row without runtime width checks.
    #[inline(always)]
    pub fn prefetch_row_8(&self, sel: usize) {
        debug_assert!(sel < self.n_sets && self.n == 8);
        let base = sel * 8;
        unsafe {
            let p = self.w.as_ptr().add(base);
            crate::tables::prefetch_l1_ptr(p as *const u32);
            crate::tables::prefetch_l1_ptr(p.add(7) as *const u32);
        }
    }

    /// Prefetch a width-5 gate row without runtime width checks.
    #[inline(always)]
    pub fn prefetch_row_5(&self, sel: usize) {
        debug_assert!(sel < self.n_sets && self.n == 5);
        let base = sel * 5;
        unsafe {
            crate::tables::prefetch_l1_ptr(self.w.as_ptr().add(base) as *const u32);
        }
    }

    /// Prefetch a width-16 gate row without the runtime width checks.
    #[inline(always)]
    pub fn prefetch_row_16(&self, sel: usize) {
        debug_assert!(sel < self.n_sets && self.n == 16);
        let base = sel * 16;
        unsafe {
            crate::tables::prefetch_l1_ptr(self.w.as_ptr().add(base) as *const u32);
            crate::tables::prefetch_l1_ptr(self.w.as_ptr().add(base + 15) as *const u32);
        }
    }

    /// Small-profile coarse-to-fine gate warmup with fixed threshold and width.
    #[inline(always)]
    pub fn backoff_sel_small(&mut self, fine: usize, coarse: usize) -> usize {
        if fine == coarse {
            return fine;
        }
        let c = unsafe { *self.use_count.get_unchecked(fine) };
        if c < 1024 {
            let nc = c + 1;
            unsafe {
                *self.use_count.get_unchecked_mut(fine) = nc;
            }
            if nc == 1024 {
                let fb = fine * 5;
                let cb = coarse * 5;
                unsafe {
                    let p = self.w.as_mut_ptr();
                    let v0 = *p.add(cb);
                    let v1 = *p.add(cb + 1);
                    let v2 = *p.add(cb + 2);
                    let v3 = *p.add(cb + 3);
                    let v4 = *p.add(cb + 4);
                    *p.add(fb) = v0;
                    *p.add(fb + 1) = v1;
                    *p.add(fb + 2) = v2;
                    *p.add(fb + 3) = v3;
                    *p.add(fb + 4) = v4;
                }
            }
            coarse
        } else {
            fine
        }
    }

    /// Eight-row block version of `backoff_sel_small`: rows in a block share
    /// identical counters because every fused byte touches all eight lanes.
    #[inline(always)]
    pub fn backoff_sel_small_block(&mut self, fine: usize, coarse: usize) -> usize {
        if fine == coarse {
            return fine;
        }
        debug_assert!(fine + 8 <= self.use_count.len());
        let c = unsafe { *self.use_count.get_unchecked(fine) };
        if c < 1024 {
            let nc = c + 1;
            unsafe {
                store_u16_block8(self.use_count.as_mut_ptr().add(fine), nc);
                if nc == 1024 {
                    let p = self.w.as_mut_ptr();
                    let mut b = 0usize;
                    while b < 8 {
                        let fb = (fine + b) * 5;
                        let cb = (coarse + b) * 5;
                        std::ptr::copy_nonoverlapping(p.add(cb), p.add(fb), 5);
                        b += 1;
                    }
                }
            }
            coarse
        } else {
            fine
        }
    }

    /// Eight-row block version of `bump_use_count_lr_exp_small_at`.
    #[inline(always)]
    pub fn bump_use_count_lr_exp_small_block(&mut self, base: usize) -> u32 {
        debug_assert!(base + 8 <= self.uses.len());
        let c = unsafe { *self.uses.get_unchecked(base) };
        let nc = if c < 8193 { c + 1 } else { c };
        let e = if nc <= 2048 {
            3
        } else if nc <= 8192 {
            2
        } else {
            1
        };
        unsafe { store_u16_block8(self.uses.as_mut_ptr().add(base), nc) };
        e
    }

    /// Eight-row block version of `bump_use_count_lr_out_small_at`.
    #[inline(always)]
    pub fn bump_use_count_lr_out_small_block(&mut self, base: usize) -> u32 {
        debug_assert!(base + 8 <= self.uses.len());
        let c = unsafe { *self.uses.get_unchecked(base) };
        let nc = if c < 8193 { c + 1 } else { c };
        let s = if nc <= 2048 { 12 } else { 13 };
        unsafe { store_u16_block8(self.uses.as_mut_ptr().add(base), nc) };
        s
    }

    /// Eight-row block version of `bump_use_count_lr_large_at`.
    #[inline(always)]
    pub fn bump_use_count_lr_large_block(&mut self, base: usize) -> u32 {
        debug_assert!(base + 8 <= self.uses.len());
        let c = unsafe { *self.uses.get_unchecked(base) };
        let nc = if c < 12289 { c + 1 } else { c };
        let sh = if nc <= 1280 {
            10
        } else if nc <= 12288 {
            12
        } else {
            13
        };
        unsafe { store_u16_block8(self.uses.as_mut_ptr().add(base), nc) };
        sh
    }

    /// Set one input lane's initial weights across every gate row.
    pub fn set_lane_val(&mut self, lane: usize, val: i32) {
        let n = self.n;
        for row in 0..self.n_sets {
            self.w[row * n + lane] = val;
        }
    }

    /// Zero one input lane's weights across every gate row.
    pub fn zero_lane(&mut self, lane: usize) {
        let n = self.n;
        for row in 0..self.n_sets {
            self.w[row * n + lane] = 0;
        }
    }

    #[inline(always)]
    pub fn bump_use(&mut self) {
        debug_assert!(self.sel < self.uses.len());
        // All decision thresholds are <= 8192; saturating here preserves
        // the exact learning-rate schedule while avoiding a write-once-hot
        // cache update for frequently used gates.
        let c = unsafe { self.uses.get_unchecked_mut(self.sel) };
        if *c < 8193 {
            *c += 1;
        }
    }

    /// Small-profile branchless gate count bump returning the direct update shift exponent.
    #[inline(always)]
    pub fn bump_use_count_lr_exp_small(&mut self) -> u32 {
        self.bump_use_count_lr_exp_small_at(self.sel)
    }

    /// Small-profile gate count bump and LR exponent for an explicit gate.
    #[inline(always)]
    pub fn bump_use_count_lr_exp_small_at(&mut self, sel: usize) -> u32 {
        debug_assert!(sel < self.uses.len());
        #[cfg(target_arch = "aarch64")]
        unsafe {
            let c: u32;
            let e: u32;
            core::arch::asm!(
                "ldrh {c:w}, [{p}, {i}, lsl #1]",
                "cmp {c:w}, #8192",
                "csinc {c:w}, {c:w}, {c:w}, hi",
                "strh {c:w}, [{p}, {i}, lsl #1]",
                "mov {e:w}, #1",
                "csinc {e:w}, {e:w}, {e:w}, hs",
                "cmp {c:w}, #2048",
                "csinc {e:w}, {e:w}, {e:w}, hi",
                c = out(reg) c,
                e = out(reg) e,
                p = in(reg) self.uses.as_mut_ptr(),
                i = in(reg) sel,
                options(nostack)
            );
            e
        }
        #[cfg(not(target_arch = "aarch64"))]
        {
            let c = unsafe { self.uses.get_unchecked_mut(sel) };
            if *c < 8193 {
                *c += 1;
            }
            let u = *c as u32;
            if u <= 2048 { 3 } else if u <= 8192 { 2 } else { 1 }
        }
    }

    /// Small-profile branchless output-gate bump returning its update shift (12/13).
    #[inline(always)]
    pub fn bump_use_count_lr_out_small(&mut self) -> u32 {
        self.bump_use_count_lr_out_small_at(self.sel)
    }

    /// Small-profile output-gate bump and shift for an explicit gate.
    #[inline(always)]
    pub fn bump_use_count_lr_out_small_at(&mut self, sel: usize) -> u32 {
        debug_assert!(sel < self.uses.len());
        #[cfg(target_arch = "aarch64")]
        unsafe {
            let c: u32;
            let s: u32;
            core::arch::asm!(
                "ldrh {c:w}, [{p}, {i}, lsl #1]",
                "cmp {c:w}, #8192",
                "csinc {c:w}, {c:w}, {c:w}, hi",
                "strh {c:w}, [{p}, {i}, lsl #1]",
                "mov {s:w}, #12",
                "cmp {c:w}, #2048",
                "csinc {s:w}, {s:w}, {s:w}, ls",
                c = out(reg) c,
                s = out(reg) s,
                p = in(reg) self.uses.as_mut_ptr(),
                i = in(reg) sel,
                options(nostack)
            );
            s
        }
        #[cfg(not(target_arch = "aarch64"))]
        {
            let c = unsafe { self.uses.get_unchecked_mut(sel) };
            if *c < 8193 {
                *c += 1;
            }
            let u = *c as u32;
            if u <= 2048 { 12 } else { 13 }
        }
    }

    /// Large-profile branchless gate count bump returning the mixer LR shift.
    #[inline(always)]
    pub fn bump_use_count_lr_large(&mut self) -> u32 {
        self.bump_use_count_lr_large_at(self.sel)
    }

    /// Large-profile gate count bump and LR shift for an explicit gate.
    #[inline(always)]
    pub fn bump_use_count_lr_large_at(&mut self, sel: usize) -> u32 {
        debug_assert!(sel < self.uses.len());
        unsafe { Self::bump_use_count_lr_large_ptr(self.uses.as_mut_ptr(), sel) }
    }

    #[inline(always)]
    pub fn use_count_sel(&self) -> u16 {
        debug_assert!(self.sel < self.uses.len());
        unsafe { *self.uses.get_unchecked(self.sel) }
    }

    /// Increment the selected gate's use count and return the post-increment
    /// saturated count. Fuses the flat-top5 LR lookup with the usage update.
    #[inline(always)]
    pub fn bump_use_count_sel(&mut self) -> u16 {
        debug_assert!(self.sel < self.uses.len());
        let c = unsafe { self.uses.get_unchecked_mut(self.sel) };
        if *c < 8193 {
            *c += 1;
        }
        *c
    }

    /// Small-profile branchless gate use-count increment.
    #[inline(always)]
    pub fn bump_use_count_sel_small(&mut self) -> u32 {
        debug_assert!(self.sel < self.uses.len());
        #[cfg(target_arch = "aarch64")]
        unsafe {
            let c: u32;
            core::arch::asm!(
                "ldrh {c:w}, [{p}, {i}, lsl #1]",
                "cmp {c:w}, #8192",
                "csinc {c:w}, {c:w}, {c:w}, hi",
                "strh {c:w}, [{p}, {i}, lsl #1]",
                c = out(reg) c,
                p = in(reg) self.uses.as_mut_ptr(),
                i = in(reg) self.sel,
                options(nostack)
            );
            c
        }
        #[cfg(not(target_arch = "aarch64"))]
        unsafe {
            let c = self.uses.get_unchecked_mut(self.sel);
            if *c < 8193 {
                *c += 1;
            }
            *c as u32
        }
    }

    /// Weight update with an explicit per-call learning-rate shift.
    #[inline]
    pub fn update_with_shift(&mut self, bit: u32, inputs: &[i32], lr_shift: u32) {
        let err = (bit as i32) * 4096 - self.pr;
        let base = self.sel * self.n;
        let ws = &mut self.w[base..base + self.n];
        update_weights(ws, inputs, err, lr_shift);
    }

    /// Coarse-to-fine gate warmup: for the first `threshold` uses of `fine`,
    /// keep using `coarse` and mirror the current coarse weights into the fine
    /// row. Afterwards the fine row takes over.
    #[inline(always)]
    pub fn backoff_sel(&mut self, fine: usize, coarse: usize, threshold: u16) -> usize {
        if threshold == 0 || fine == coarse || coarse >= self.n_sets {
            return fine;
        }
        let c = unsafe { *self.use_count.get_unchecked(fine) };
        if c < threshold {
            let nc = c + 1;
            unsafe {
                *self.use_count.get_unchecked_mut(fine) = nc;
            }
            if nc == threshold {
                let n = self.n;
                let fb = fine * n;
                let cb = coarse * n;
                if n == 5 {
                    unsafe {
                        let p = self.w.as_mut_ptr();
                        let v0 = *p.add(cb);
                        let v1 = *p.add(cb + 1);
                        let v2 = *p.add(cb + 2);
                        let v3 = *p.add(cb + 3);
                        let v4 = *p.add(cb + 4);
                        *p.add(fb) = v0;
                        *p.add(fb + 1) = v1;
                        *p.add(fb + 2) = v2;
                        *p.add(fb + 3) = v3;
                        *p.add(fb + 4) = v4;
                    }
                } else {
                    self.w.copy_within(cb..cb + n, fb);
                }
            }
            coarse
        } else {
            fine
        }
    }

    #[inline]
    pub fn set_inputs(&mut self, inputs: &[i32]) {
        self.inputs[..inputs.len()].copy_from_slice(inputs);
    }

    #[inline(always)]
    fn squash_logit(&self, x: i32) -> i32 {
        squash_at(self.squash_tbl, x)
    }

    /// Dot-product prediction using a borrowed input slice without copying it
    /// into the mixer. The caller must keep the slice contents unchanged until
    /// the matching [`Mixer::update_with`] call.
    #[inline]
    pub fn predict_with(&mut self, inputs: &[i32]) -> i32 {
        self.predict_with_logit(inputs, 0)
    }

    #[inline(always)]
    pub fn predict_n12(&mut self, inputs: &[i32]) -> i32 {
        debug_assert!(self.n == 12 && inputs.len() >= 12);
        let ws = unsafe { self.w.as_ptr().add(self.sel * 12) };
        let dot = unsafe { dot_n12(ws, inputs.as_ptr()) };
        self.pr = self.squash_logit((dot >> 16) as i32);
        self.pr
    }

    #[inline(always)]
    pub fn predict_n4(&mut self, inputs: &[i32]) -> i32 {
        debug_assert!(self.n == 4 && inputs.len() >= 4);
        let ws = unsafe { self.w.as_ptr().add(self.sel * 4) };
        let dot = unsafe { dot_n4(ws, inputs.as_ptr()) };
        self.pr = self.squash_logit((dot >> 16) as i32);
        self.pr
    }

    #[inline(always)]
    pub fn predict_n8(&mut self, inputs: &[i32]) -> i32 {
        debug_assert!(self.n == 8 && inputs.len() >= 8);
        let ws = unsafe { self.w.as_ptr().add(self.sel * 8) };
        let dot = unsafe { dot_n8(ws, inputs.as_ptr()) };
        self.pr = self.squash_logit((dot >> 16) as i32);
        self.pr
    }

    #[inline(always)]
    pub fn predict_n8_lo4(&mut self, inputs: &[i32]) -> i32 {
        debug_assert!(self.n == 8 && inputs.len() >= 4);
        let ws = unsafe { self.w.as_ptr().add(self.sel * 8) };
        let dot = unsafe { dot_n4(ws, inputs.as_ptr()) };
        self.pr = self.squash_logit((dot >> 16) as i32);
        self.pr
    }

    #[inline(always)]
    pub fn predict_n8_squash(&mut self, inputs: &[i32], squash: &'static [i16; 4096]) -> i32 {
        debug_assert!(self.n == 8 && inputs.len() >= 8);
        let ws = unsafe { self.w.as_ptr().add(self.sel * 8) };
        let dot = unsafe { dot_n8(ws, inputs.as_ptr()) };
        self.pr = squash_at(squash, (dot >> 16) as i32);
        self.pr
    }

    #[inline(always)]
    pub fn predict_n8_lo4_squash(&mut self, inputs: &[i32], squash: &'static [i16; 4096]) -> i32 {
        debug_assert!(self.n == 8 && inputs.len() >= 4);
        let ws = unsafe { self.w.as_ptr().add(self.sel * 8) };
        let dot = unsafe { dot_n4(ws, inputs.as_ptr()) };
        self.pr = squash_at(squash, (dot >> 16) as i32);
        self.pr
    }

    #[inline(always)]
    pub fn predict_n8_squash_at(
        &mut self,
        ws: *const i32,
        inputs: &[i32],
        squash: &'static [i16; 4096],
    ) -> i32 {
        let dot = unsafe { dot_n8(ws, inputs.as_ptr()) };
        self.pr = squash_at(squash, (dot >> 16) as i32);
        self.pr
    }

    #[inline(always)]
    pub fn predict_n8_lo4_squash_at(
        &mut self,
        ws: *const i32,
        inputs: &[i32],
        squash: &'static [i16; 4096],
    ) -> i32 {
        let dot = unsafe { dot_n4(ws, inputs.as_ptr()) };
        self.pr = squash_at(squash, (dot >> 16) as i32);
        self.pr
    }

    #[inline(always)]
    pub fn predict_n4_squash_at(
        &mut self,
        ws: *const i32,
        inputs: &[i32],
        squash: &'static [i16; 4096],
    ) -> i32 {
        let dot = unsafe { dot_n4(ws, inputs.as_ptr()) };
        self.pr = squash_at(squash, (dot >> 16) as i32);
        self.pr
    }

    #[inline(always)]
    pub fn update_n4_shift_at(
        &mut self,
        wp: *mut i32,
        bit: u32,
        inputs: &[i32],
        lr_shift: u32,
    ) {
        let err = (bit as i32) * 4096 - self.pr;
        unsafe { update_weights_n4_prefix_ptr(wp, inputs, err, lr_shift) };
    }

    #[inline(always)]
    pub fn update_n8_shift_at(
        &mut self,
        wp: *mut i32,
        bit: u32,
        inputs: &[i32],
        lr_shift: u32,
    ) {
        let err = (bit as i32) * 4096 - self.pr;
        unsafe { update_weights_n8_ptr(wp, inputs, err, lr_shift) };
    }

    #[inline(always)]
    pub fn update_n8_lo4_shift_at(
        &mut self,
        wp: *mut i32,
        bit: u32,
        inputs: &[i32],
        lr_shift: u32,
    ) {
        let err = (bit as i32) * 4096 - self.pr;
        unsafe { update_weights_n4_prefix_ptr(wp, inputs, err, lr_shift) };
    }

    #[inline(always)]
    pub fn update_n8_shift(&mut self, bit: u32, inputs: &[i32], lr_shift: u32) {
        debug_assert!(self.n == 8 && inputs.len() >= 8);
        let err = (bit as i32) * 4096 - self.pr;
        let base = self.sel * 8;
        unsafe {
            let wp = self.w.as_mut_ptr().add(base);
            update_weights_n8_ptr(wp, inputs, err, lr_shift);
        }
    }

    #[inline(always)]
    pub fn update_n8_lo4_shift(&mut self, bit: u32, inputs: &[i32], lr_shift: u32) {
        debug_assert!(self.n == 8 && inputs.len() >= 4);
        let err = (bit as i32) * 4096 - self.pr;
        let base = self.sel * 8;
        unsafe {
            let wp = self.w.as_mut_ptr().add(base);
            update_weights_n4_prefix_ptr(wp, inputs, err, lr_shift);
        }
    }

    #[inline(always)]
    pub fn predict_n5(&mut self, inputs: &[i32], squash: &'static [i16; 4096]) -> i32 {
        debug_assert!(self.n == 5 && inputs.len() >= 5);
        let ws = unsafe { self.w.as_ptr().add(self.sel * 5) };
        let dot = unsafe {
            dot_n4(ws, inputs.as_ptr())
                + (*ws.add(4) as i64) * (*inputs.as_ptr().add(4) as i64)
        };
        self.pr = squash_at(squash, (dot >> 16) as i32);
        self.pr
    }

    #[inline(always)]
    pub fn predict_n5_lo2(&mut self, inputs: &[i32], squash: &'static [i16; 4096]) -> i32 {
        debug_assert!(self.n == 5 && inputs.len() >= 2);
        let dot = unsafe {
            let ws = self.w.as_ptr().add(self.sel * 5);
            let xp = inputs.as_ptr();
            (*ws as i64) * (*xp as i64) + (*ws.add(1) as i64) * (*xp.add(1) as i64)
        };
        self.pr = squash_at(squash, (dot >> 16) as i32);
        self.pr
    }

    #[inline(always)]
    pub fn update_n5_shift(&mut self, bit: u32, inputs: &[i32], lr_shift: u32) {
        debug_assert!(self.n == 5 && inputs.len() >= 5);
        let err = (bit as i32) * 4096 - self.pr;
        let base = self.sel * 5;
        unsafe {
            let wp = self.w.as_mut_ptr().add(base);
            let xp = inputs.as_ptr();
            #[cfg(target_arch = "aarch64")]
            {
                use std::arch::aarch64::*;
                let verr = vdupq_n_s32(err);
                let w = vld1q_s32(wp);
                let x = vld1q_s32(xp);
                let n = match lr_shift {
                    12 => vaddq_s32(w, vshrq_n_s32::<12>(vmulq_s32(verr, x))),
                    13 => vaddq_s32(w, vshrq_n_s32::<13>(vmulq_s32(verr, x))),
                    sh => vaddq_s32(
                        w,
                        vshlq_s32(vmulq_s32(verr, x), vdupq_n_s32(-(sh as i32))),
                    ),
                };
                vst1q_s32(wp, n);
            }
            #[cfg(not(target_arch = "aarch64"))]
            for i in 0..4 {
                *wp.add(i) += (err * *xp.add(i)) >> lr_shift;
            }
            *wp.add(4) += (err * *xp.add(4)) >> lr_shift;
        }
    }

    #[inline(always)]
    pub fn update_n5_lo2_shift(&mut self, bit: u32, inputs: &[i32], lr_shift: u32) {
        debug_assert!(self.n == 5 && inputs.len() >= 2);
        let err = (bit as i32) * 4096 - self.pr;
        let base = self.sel * 5;
        unsafe {
            let wp = self.w.as_mut_ptr().add(base);
            let xp = inputs.as_ptr();
            *wp += (err * *xp) >> lr_shift;
            *wp.add(1) += (err * *xp.add(1)) >> lr_shift;
        }
    }

    #[inline(always)]
    pub fn predict_n5_at(
        &mut self,
        ws: *const i32,
        inputs: &[i32],
        squash: &'static [i16; 4096],
    ) -> i32 {
        let dot = unsafe {
            dot_n4(ws, inputs.as_ptr())
                + (*ws.add(4) as i64) * (*inputs.as_ptr().add(4) as i64)
        };
        self.pr = squash_at(squash, (dot >> 16) as i32);
        self.pr
    }

    #[inline(always)]
    pub fn predict_n5_lo2_at(
        &mut self,
        ws: *const i32,
        inputs: &[i32],
        squash: &'static [i16; 4096],
    ) -> i32 {
        let dot = unsafe {
            let xp = inputs.as_ptr();
            (*ws as i64) * (*xp as i64) + (*ws.add(1) as i64) * (*xp.add(1) as i64)
        };
        self.pr = squash_at(squash, (dot >> 16) as i32);
        self.pr
    }

    #[inline(always)]
    pub fn update_n5_shift_at(
        &mut self,
        wp: *mut i32,
        bit: u32,
        inputs: &[i32],
        lr_shift: u32,
    ) {
        let err = (bit as i32) * 4096 - self.pr;
        unsafe {
            let xp = inputs.as_ptr();
            #[cfg(target_arch = "aarch64")]
            {
                use std::arch::aarch64::*;
                let verr = vdupq_n_s32(err);
                let w = vld1q_s32(wp);
                let x = vld1q_s32(xp);
                let n = match lr_shift {
                    12 => vaddq_s32(w, vshrq_n_s32::<12>(vmulq_s32(verr, x))),
                    13 => vaddq_s32(w, vshrq_n_s32::<13>(vmulq_s32(verr, x))),
                    sh => vaddq_s32(
                        w,
                        vshlq_s32(vmulq_s32(verr, x), vdupq_n_s32(-(sh as i32))),
                    ),
                };
                vst1q_s32(wp, n);
            }
            #[cfg(not(target_arch = "aarch64"))]
            for i in 0..4 {
                *wp.add(i) += (err * *xp.add(i)) >> lr_shift;
            }
            *wp.add(4) += (err * *xp.add(4)) >> lr_shift;
        }
    }

    #[inline(always)]
    pub fn update_n5_lo2_shift_at(
        &mut self,
        wp: *mut i32,
        bit: u32,
        inputs: &[i32],
        lr_shift: u32,
    ) {
        let err = (bit as i32) * 4096 - self.pr;
        unsafe {
            let xp = inputs.as_ptr();
            *wp += (err * *xp) >> lr_shift;
            *wp.add(1) += (err * *xp.add(1)) >> lr_shift;
        }
    }

    /// Fused prediction of three 12-input first-level mixers sharing the same
    /// input vector. Loads the input vector once instead of three times.
    #[inline(always)]
    pub fn predict_three_n12(a: &mut Self, b: &mut Self, c: &mut Self, inputs: &[i32]) -> (i32, i32, i32) {
        debug_assert!(a.n == 12 && b.n == 12 && c.n == 12 && inputs.len() >= 12);
        #[cfg(target_arch = "aarch64")]
        unsafe {
            use std::arch::aarch64::*;
            let xp = inputs.as_ptr();
            let pa = a.w.as_ptr().add(a.sel * 12);
            let pb = b.w.as_ptr().add(b.sel * 12);
            let pc = c.w.as_ptr().add(c.sel * 12);
            let mut alo = vdupq_n_s64(0);
            let mut ahi = vdupq_n_s64(0);
            let mut blo = vdupq_n_s64(0);
            let mut bhi = vdupq_n_s64(0);
            let mut clo = vdupq_n_s64(0);
            let mut chi = vdupq_n_s64(0);
            macro_rules! dot_step {
                ($i:expr) => {{
                    let x = vld1q_s32(xp.add($i));
                    let xlo = vget_low_s32(x);
                    let wa = vld1q_s32(pa.add($i));
                    let wb = vld1q_s32(pb.add($i));
                    let wc = vld1q_s32(pc.add($i));
                    alo = vmlal_s32(alo, vget_low_s32(wa), xlo);
                    ahi = vmlal_high_s32(ahi, wa, x);
                    blo = vmlal_s32(blo, vget_low_s32(wb), xlo);
                    bhi = vmlal_high_s32(bhi, wb, x);
                    clo = vmlal_s32(clo, vget_low_s32(wc), xlo);
                    chi = vmlal_high_s32(chi, wc, x);
                }};
            }
            dot_step!(0);
            dot_step!(4);
            dot_step!(8);
            let dota = vaddvq_s64(vaddq_s64(alo, ahi));
            let dotb = vaddvq_s64(vaddq_s64(blo, bhi));
            let dotc = vaddvq_s64(vaddq_s64(clo, chi));
            let pra = a.squash_logit((dota >> 16) as i32);
            let prb = b.squash_logit((dotb >> 16) as i32);
            let prc = c.squash_logit((dotc >> 16) as i32);
            a.pr = pra;
            b.pr = prb;
            c.pr = prc;
            (pra, prb, prc)
        }
        #[cfg(not(target_arch = "aarch64"))]
        {
            (a.predict_n12(inputs), b.predict_n12(inputs), c.predict_n12(inputs))
        }
    }

    /// Unrolled prediction of three width-24 mixers.
    #[inline(always)]
    pub fn predict_three_n24(
        a: &mut Self,
        b: &mut Self,
        c: &mut Self,
        inputs: &[i32],
        squash: &'static [i16; 4096],
    ) -> (i32, i32, i32) {
        debug_assert!(a.n == 20 && b.n == 20 && c.n == 20 && inputs.len() >= 20);
        #[cfg(target_arch = "aarch64")]
        unsafe {
            use std::arch::aarch64::*;
            let xp = inputs.as_ptr();
            let pa = a.w.as_ptr().add(a.sel * 20);
            let pb = b.w.as_ptr().add(b.sel * 20);
            let pc = c.w.as_ptr().add(c.sel * 20);
            let mut alo = vdupq_n_s64(0);
            let mut ahi = vdupq_n_s64(0);
            let mut blo = vdupq_n_s64(0);
            let mut bhi = vdupq_n_s64(0);
            let mut clo = vdupq_n_s64(0);
            let mut chi = vdupq_n_s64(0);
            macro_rules! dot_step {
                ($i:expr) => {{
                    let x = vld1q_s32(xp.add($i));
                    let xlo = vget_low_s32(x);
                    let wa = vld1q_s32(pa.add($i));
                    let wb = vld1q_s32(pb.add($i));
                    let wc = vld1q_s32(pc.add($i));
                    alo = vmlal_s32(alo, vget_low_s32(wa), xlo);
                    ahi = vmlal_high_s32(ahi, wa, x);
                    blo = vmlal_s32(blo, vget_low_s32(wb), xlo);
                    bhi = vmlal_high_s32(bhi, wb, x);
                    clo = vmlal_s32(clo, vget_low_s32(wc), xlo);
                    chi = vmlal_high_s32(chi, wc, x);
                }};
            }
            dot_step!(0);
            dot_step!(4);
            dot_step!(8);
            dot_step!(12);
            dot_step!(16);
                        let da = vaddq_s64(alo, ahi);
            let db = vaddq_s64(blo, bhi);
            let dc = vaddq_s64(clo, chi);
            let dota = vgetq_lane_s64::<0>(da) + vgetq_lane_s64::<1>(da);
            let dotb = vgetq_lane_s64::<0>(db) + vgetq_lane_s64::<1>(db);
            let dotc = vgetq_lane_s64::<0>(dc) + vgetq_lane_s64::<1>(dc);
            let pra = squash_at(squash, (dota >> 16) as i32);
            let prb = squash_at(squash, (dotb >> 16) as i32);
            let prc = squash_at(squash, (dotc >> 16) as i32);
            a.pr = pra;
            b.pr = prb;
            c.pr = prc;
            (pra, prb, prc)
        }
        #[cfg(not(target_arch = "aarch64"))]
        {
            (a.predict_with(inputs), b.predict_with(inputs), c.predict_with(inputs))
        }
    }

/// Fused prediction of three same-width mixers whose shared input width
    /// is a multiple of four (used by the wider V21 flat-top5 mixers).
    #[inline(always)]
    pub fn predict_three_const<const N: usize>(a: &mut Self, b: &mut Self, c: &mut Self, inputs: &[i32]) -> (i32, i32, i32) {
        let n = N;
        debug_assert!(a.n == N && b.n == N && c.n == N && inputs.len() >= N);
        #[cfg(target_arch = "aarch64")]
        unsafe {
            use std::arch::aarch64::*;
            let xp = inputs.as_ptr();
            let pa = a.w.as_ptr().add(a.sel * N);
            let pb = b.w.as_ptr().add(b.sel * N);
            let pc = c.w.as_ptr().add(c.sel * N);
            let mut va = vdupq_n_s64(0);
            let mut vb = vdupq_n_s64(0);
            let mut vc = vdupq_n_s64(0);
            let mut i = 0usize;
            while i + 4 <= N {
                let x = vld1q_s32(xp.add(i));
                let xlo = vget_low_s32(x);
                let wa = vld1q_s32(pa.add(i));
                let wb = vld1q_s32(pb.add(i));
                let wc = vld1q_s32(pc.add(i));
                va = vmlal_s32(va, vget_low_s32(wa), xlo);
                va = vmlal_high_s32(va, wa, x);
                vb = vmlal_s32(vb, vget_low_s32(wb), xlo);
                vb = vmlal_high_s32(vb, wb, x);
                vc = vmlal_s32(vc, vget_low_s32(wc), xlo);
                vc = vmlal_high_s32(vc, wc, x);
                i += 4;
            }
            let mut dota = vgetq_lane_s64::<0>(va) + vgetq_lane_s64::<1>(va);
            let mut dotb = vgetq_lane_s64::<0>(vb) + vgetq_lane_s64::<1>(vb);
            let mut dotc = vgetq_lane_s64::<0>(vc) + vgetq_lane_s64::<1>(vc);
            while i < N {
                let x = *xp.add(i) as i64;
                dota += *pa.add(i) as i64 * x;
                dotb += *pb.add(i) as i64 * x;
                dotc += *pc.add(i) as i64 * x;
                i += 1;
            }
            let pra = a.squash_logit((dota >> 16) as i32);
            let prb = b.squash_logit((dotb >> 16) as i32);
            let prc = c.squash_logit((dotc >> 16) as i32);
            a.pr = pra;
            b.pr = prb;
            c.pr = prc;
            (pra, prb, prc)
        }
        #[cfg(not(target_arch = "aarch64"))]
        {
            (a.predict_with(inputs), b.predict_with(inputs), c.predict_with(inputs))
        }
    }

    /// Unrolled prediction of three width-21 mixers (mode 11).
    #[inline(always)]
    pub fn predict_three_n21(a: &mut Self, b: &mut Self, c: &mut Self, inputs: &[i32]) -> (i32, i32, i32) {
        debug_assert!(a.n == 21 && b.n == 21 && c.n == 21 && inputs.len() >= 21);
        #[cfg(target_arch = "aarch64")]
        unsafe {
            use std::arch::aarch64::*;
            let xp = inputs.as_ptr();
            let pa = a.w.as_ptr().add(a.sel * 21);
            let pb = b.w.as_ptr().add(b.sel * 21);
            let pc = c.w.as_ptr().add(c.sel * 21);
            let mut alo = vdupq_n_s64(0);
            let mut ahi = vdupq_n_s64(0);
            let mut blo = vdupq_n_s64(0);
            let mut bhi = vdupq_n_s64(0);
            let mut clo = vdupq_n_s64(0);
            let mut chi = vdupq_n_s64(0);
            macro_rules! dot_step {
                ($i:expr) => {{
                    let x = vld1q_s32(xp.add($i));
                    let xlo = vget_low_s32(x);
                    let wa = vld1q_s32(pa.add($i));
                    let wb = vld1q_s32(pb.add($i));
                    let wc = vld1q_s32(pc.add($i));
                    alo = vmlal_s32(alo, vget_low_s32(wa), xlo);
                    ahi = vmlal_high_s32(ahi, wa, x);
                    blo = vmlal_s32(blo, vget_low_s32(wb), xlo);
                    bhi = vmlal_high_s32(bhi, wb, x);
                    clo = vmlal_s32(clo, vget_low_s32(wc), xlo);
                    chi = vmlal_high_s32(chi, wc, x);
                }};
            }
            dot_step!(0);
            dot_step!(4);
            dot_step!(8);
            dot_step!(12);
            dot_step!(16);
            let da = vaddq_s64(alo, ahi);
            let db = vaddq_s64(blo, bhi);
            let dc = vaddq_s64(clo, chi);
            let x20 = *xp.add(20) as i64;
            let dota = vgetq_lane_s64::<0>(da) + vgetq_lane_s64::<1>(da)
                + *pa.add(20) as i64 * x20;
            let dotb = vgetq_lane_s64::<0>(db) + vgetq_lane_s64::<1>(db)
                + *pb.add(20) as i64 * x20;
            let dotc = vgetq_lane_s64::<0>(dc) + vgetq_lane_s64::<1>(dc)
                + *pc.add(20) as i64 * x20;
            let pra = a.squash_logit((dota >> 16) as i32);
            let prb = b.squash_logit((dotb >> 16) as i32);
            let prc = c.squash_logit((dotc >> 16) as i32);
            a.pr = pra;
            b.pr = prb;
            c.pr = prc;
            (pra, prb, prc)
        }
        #[cfg(not(target_arch = "aarch64"))]
        {
            (a.predict_with(inputs), b.predict_with(inputs), c.predict_with(inputs))
        }
    }

    #[inline(always)]
    pub fn predict_three_n22(a: &mut Self, b: &mut Self, c: &mut Self, inputs: &[i32]) -> (i32, i32, i32) {
        debug_assert!(a.n == 22 && b.n == 22 && c.n == 22 && inputs.len() >= 22);
        #[cfg(target_arch = "aarch64")]
        unsafe {
            use std::arch::aarch64::*;
            let xp = inputs.as_ptr();
            let pa = a.w.as_ptr().add(a.sel * 22);
            let pb = b.w.as_ptr().add(b.sel * 22);
            let pc = c.w.as_ptr().add(c.sel * 22);
            let mut alo = vdupq_n_s64(0);
            let mut ahi = vdupq_n_s64(0);
            let mut blo = vdupq_n_s64(0);
            let mut bhi = vdupq_n_s64(0);
            let mut clo = vdupq_n_s64(0);
            let mut chi = vdupq_n_s64(0);
            macro_rules! dot_step {
                ($i:expr) => {{
                    let x = vld1q_s32(xp.add($i));
                    let xlo = vget_low_s32(x);
                    let wa = vld1q_s32(pa.add($i));
                    let wb = vld1q_s32(pb.add($i));
                    let wc = vld1q_s32(pc.add($i));
                    alo = vmlal_s32(alo, vget_low_s32(wa), xlo);
                    ahi = vmlal_high_s32(ahi, wa, x);
                    blo = vmlal_s32(blo, vget_low_s32(wb), xlo);
                    bhi = vmlal_high_s32(bhi, wb, x);
                    clo = vmlal_s32(clo, vget_low_s32(wc), xlo);
                    chi = vmlal_high_s32(chi, wc, x);
                }};
            }
            dot_step!(0);
            dot_step!(4);
            dot_step!(8);
            dot_step!(12);
            dot_step!(16);
            let da = vaddq_s64(alo, ahi);
            let db = vaddq_s64(blo, bhi);
            let dc = vaddq_s64(clo, chi);
            let x20 = *xp.add(20) as i64;
            let x21 = *xp.add(21) as i64;
            let dota = vgetq_lane_s64::<0>(da) + vgetq_lane_s64::<1>(da)
                + *pa.add(20) as i64 * x20 + *pa.add(21) as i64 * x21;
            let dotb = vgetq_lane_s64::<0>(db) + vgetq_lane_s64::<1>(db)
                + *pb.add(20) as i64 * x20 + *pb.add(21) as i64 * x21;
            let dotc = vgetq_lane_s64::<0>(dc) + vgetq_lane_s64::<1>(dc)
                + *pc.add(20) as i64 * x20 + *pc.add(21) as i64 * x21;
            let pra = a.squash_logit((dota >> 16) as i32);
            let prb = b.squash_logit((dotb >> 16) as i32);
            let prc = c.squash_logit((dotc >> 16) as i32);
            a.pr = pra;
            b.pr = prb;
            c.pr = prc;
            (pra, prb, prc)
        }
        #[cfg(not(target_arch = "aarch64"))]
        {
            (a.predict_with(inputs), b.predict_with(inputs), c.predict_with(inputs))
        }
    }

    /// Unrolled prediction of three width-20 mixers (mode 10).
    #[inline(always)]
    pub fn predict_three_n20(a: &mut Self, b: &mut Self, c: &mut Self, inputs: &[i32]) -> (i32, i32, i32) {
        debug_assert!(a.n == 20 && b.n == 20 && c.n == 20 && inputs.len() >= 20);
        #[cfg(target_arch = "aarch64")]
        unsafe {
            use std::arch::aarch64::*;
            let xp = inputs.as_ptr();
            let pa = a.w.as_ptr().add(a.sel * 20);
            let pb = b.w.as_ptr().add(b.sel * 20);
            let pc = c.w.as_ptr().add(c.sel * 20);
            let mut alo = vdupq_n_s64(0);
            let mut ahi = vdupq_n_s64(0);
            let mut blo = vdupq_n_s64(0);
            let mut bhi = vdupq_n_s64(0);
            let mut clo = vdupq_n_s64(0);
            let mut chi = vdupq_n_s64(0);
            macro_rules! dot_step {
                ($i:expr) => {{
                    let x = vld1q_s32(xp.add($i));
                    let xlo = vget_low_s32(x);
                    let wa = vld1q_s32(pa.add($i));
                    let wb = vld1q_s32(pb.add($i));
                    let wc = vld1q_s32(pc.add($i));
                    alo = vmlal_s32(alo, vget_low_s32(wa), xlo);
                    ahi = vmlal_high_s32(ahi, wa, x);
                    blo = vmlal_s32(blo, vget_low_s32(wb), xlo);
                    bhi = vmlal_high_s32(bhi, wb, x);
                    clo = vmlal_s32(clo, vget_low_s32(wc), xlo);
                    chi = vmlal_high_s32(chi, wc, x);
                }};
            }
            dot_step!(0);
            dot_step!(4);
            dot_step!(8);
            dot_step!(12);
            dot_step!(16);
            let da = vaddq_s64(alo, ahi);
            let db = vaddq_s64(blo, bhi);
            let dc = vaddq_s64(clo, chi);
            let dota = vgetq_lane_s64::<0>(da) + vgetq_lane_s64::<1>(da);
            let dotb = vgetq_lane_s64::<0>(db) + vgetq_lane_s64::<1>(db);
            let dotc = vgetq_lane_s64::<0>(dc) + vgetq_lane_s64::<1>(dc);
            let pra = a.squash_logit((dota >> 16) as i32);
            let prb = b.squash_logit((dotb >> 16) as i32);
            let prc = c.squash_logit((dotc >> 16) as i32);
            a.pr = pra;
            b.pr = prb;
            c.pr = prc;
            (pra, prb, prc)
        }
        #[cfg(not(target_arch = "aarch64"))]
        {
            (a.predict_with(inputs), b.predict_with(inputs), c.predict_with(inputs))
        }
    }

    /// Unrolled prediction of two width-20 mixers (small-image fast path).
    #[inline(always)]
    pub fn predict_two_n20(a: &mut Self, b: &mut Self, inputs: &[i32]) -> (i32, i32) {
        debug_assert!(a.n == 20 && b.n == 20 && inputs.len() >= 20);
        #[cfg(target_arch = "aarch64")]
        unsafe {
            use std::arch::aarch64::*;
            let xp = inputs.as_ptr();
            let pa = a.w.as_ptr().add(a.sel * 20);
            let pb = b.w.as_ptr().add(b.sel * 20);
            let mut alo = vdupq_n_s64(0);
            let mut ahi = vdupq_n_s64(0);
            let mut blo = vdupq_n_s64(0);
            let mut bhi = vdupq_n_s64(0);
            macro_rules! dot_step {
                ($i:expr) => {{
                    let x = vld1q_s32(xp.add($i));
                    let xlo = vget_low_s32(x);
                    let wa = vld1q_s32(pa.add($i));
                    let wb = vld1q_s32(pb.add($i));
                    alo = vmlal_s32(alo, vget_low_s32(wa), xlo);
                    ahi = vmlal_high_s32(ahi, wa, x);
                    blo = vmlal_s32(blo, vget_low_s32(wb), xlo);
                    bhi = vmlal_high_s32(bhi, wb, x);
                }};
            }
            dot_step!(0);
            dot_step!(4);
            dot_step!(8);
            dot_step!(12);
            dot_step!(16);
            let da = vaddq_s64(alo, ahi);
            let db = vaddq_s64(blo, bhi);
            let dota = vgetq_lane_s64::<0>(da) + vgetq_lane_s64::<1>(da);
            let dotb = vgetq_lane_s64::<0>(db) + vgetq_lane_s64::<1>(db);
            let pra = a.squash_logit((dota >> 16) as i32);
            let prb = b.squash_logit((dotb >> 16) as i32);
            a.pr = pra;
            b.pr = prb;
            (pra, prb)
        }
        #[cfg(not(target_arch = "aarch64"))]
        {
            (a.predict_with(inputs), b.predict_with(inputs))
        }
    }


    /// Width-24 three-mixer prediction using precomputed weight row pointers.
    #[inline(always)]
    pub fn predict_three_n24_raw(
        a: &mut Self,
        b: &mut Self,
        c: &mut Self,
        pa: *const i32,
        pb: *const i32,
        pc: *const i32,
        inputs: &[i32],
        squash: &'static [i16; 4096],
    ) -> (i32, i32, i32) {
        #[cfg(target_arch = "aarch64")]
        unsafe {
            use std::arch::aarch64::*;
            let xp = inputs.as_ptr();
            let mut alo = vdupq_n_s64(0);
            let mut ahi = vdupq_n_s64(0);
            let mut blo = vdupq_n_s64(0);
            let mut bhi = vdupq_n_s64(0);
            let mut clo = vdupq_n_s64(0);
            let mut chi = vdupq_n_s64(0);
            macro_rules! dot_step {
                ($i:expr) => {{
                    let x = vld1q_s32(xp.add($i));
                    let xlo = vget_low_s32(x);
                    let wa = vld1q_s32(pa.add($i));
                    let wb = vld1q_s32(pb.add($i));
                    let wc = vld1q_s32(pc.add($i));
                    alo = vmlal_s32(alo, vget_low_s32(wa), xlo);
                    ahi = vmlal_high_s32(ahi, wa, x);
                    blo = vmlal_s32(blo, vget_low_s32(wb), xlo);
                    bhi = vmlal_high_s32(bhi, wb, x);
                    clo = vmlal_s32(clo, vget_low_s32(wc), xlo);
                    chi = vmlal_high_s32(chi, wc, x);
                }};
            }
            dot_step!(0);
            dot_step!(4);
            dot_step!(8);
            dot_step!(12);
            dot_step!(16);
            let da = vaddq_s64(alo, ahi);
            let db = vaddq_s64(blo, bhi);
            let dc = vaddq_s64(clo, chi);
            let dota = vgetq_lane_s64::<0>(da) + vgetq_lane_s64::<1>(da);
            let dotb = vgetq_lane_s64::<0>(db) + vgetq_lane_s64::<1>(db);
            let dotc = vgetq_lane_s64::<0>(dc) + vgetq_lane_s64::<1>(dc);
            let pra = squash_at(squash, (dota >> 16) as i32);
            let prb = squash_at(squash, (dotb >> 16) as i32);
            let prc = squash_at(squash, (dotc >> 16) as i32);
            a.pr = pra;
            b.pr = prb;
            c.pr = prc;
            (pra, prb, prc)
        }
        #[cfg(not(target_arch = "aarch64"))]
        unsafe {
            // Use the passed row pointers rather than mixer.sel so the
            // non-AArch64 path reads the same rows as the AArch64 path above
            // even when selector fields are not updated by a caller.
            let wa = std::slice::from_raw_parts(pa, 20);
            let wb = std::slice::from_raw_parts(pb, 20);
            let wc = std::slice::from_raw_parts(pc, 20);
            let x = &inputs[..20];
            let dota = dot_i64(wa, x);
            let dotb = dot_i64(wb, x);
            let dotc = dot_i64(wc, x);
            let pra = squash_at(squash, (dota >> 16) as i32);
            let prb = squash_at(squash, (dotb >> 16) as i32);
            let prc = squash_at(squash, (dotc >> 16) as i32);
            a.pr = pra;
            b.pr = prb;
            c.pr = prc;
            (pra, prb, prc)
        }
    }
    /// Fused prediction of three same-width mixers for any runtime width
    /// `n` (including V21 mode-2 widths above 18). Falls back to scalar for
    /// the 0..3 lane tail; exact same integer dot product as `predict_with`.
    #[inline(always)]
    pub fn predict_three_arbitrary(
        a: &mut Self,
        b: &mut Self,
        c: &mut Self,
        inputs: &[i32],
        n: usize,
    ) -> (i32, i32, i32) {
        debug_assert!(
            a.n == n && b.n == n && c.n == n && inputs.len() >= n
        );
        #[cfg(target_arch = "aarch64")]
        unsafe {
            use std::arch::aarch64::*;
            let xp = inputs.as_ptr();
            let pa = a.w.as_ptr().add(a.sel * n);
            let pb = b.w.as_ptr().add(b.sel * n);
            let pc = c.w.as_ptr().add(c.sel * n);
            let mut alo = vdupq_n_s64(0);
            let mut ahi = vdupq_n_s64(0);
            let mut blo = vdupq_n_s64(0);
            let mut bhi = vdupq_n_s64(0);
            let mut clo = vdupq_n_s64(0);
            let mut chi = vdupq_n_s64(0);
            let mut i = 0usize;
            while i + 4 <= n {
                let x = vld1q_s32(xp.add(i));
                let xlo = vget_low_s32(x);
                let wa = vld1q_s32(pa.add(i));
                let wb = vld1q_s32(pb.add(i));
                let wc = vld1q_s32(pc.add(i));
                alo = vmlal_s32(alo, vget_low_s32(wa), xlo);
                ahi = vmlal_high_s32(ahi, wa, x);
                blo = vmlal_s32(blo, vget_low_s32(wb), xlo);
                bhi = vmlal_high_s32(bhi, wb, x);
                clo = vmlal_s32(clo, vget_low_s32(wc), xlo);
                chi = vmlal_high_s32(chi, wc, x);
                i += 4;
            }
            let da = vaddq_s64(alo, ahi);
            let db = vaddq_s64(blo, bhi);
            let dc = vaddq_s64(clo, chi);
            let mut dota = vgetq_lane_s64::<0>(da) + vgetq_lane_s64::<1>(da);
            let mut dotb = vgetq_lane_s64::<0>(db) + vgetq_lane_s64::<1>(db);
            let mut dotc = vgetq_lane_s64::<0>(dc) + vgetq_lane_s64::<1>(dc);
            while i < n {
                let x = *xp.add(i) as i64;
                dota += *pa.add(i) as i64 * x;
                dotb += *pb.add(i) as i64 * x;
                dotc += *pc.add(i) as i64 * x;
                i += 1;
            }
            let pra = a.squash_logit((dota >> 16) as i32);
            let prb = b.squash_logit((dotb >> 16) as i32);
            let prc = c.squash_logit((dotc >> 16) as i32);
            a.pr = pra;
            b.pr = prb;
            c.pr = prc;
            (pra, prb, prc)
        }
        #[cfg(not(target_arch = "aarch64"))]
        {
            let n = n.min(inputs.len()).min(a.n).min(b.n).min(c.n);
            let _ = n;
            (
                a.predict_with(inputs),
                b.predict_with(inputs),
                c.predict_with(inputs),
            )
        }
    }

    /// Like [`Mixer::predict_with`] but adds an external signed logit (in the
    /// same integer units as `dot >> 16`) before the single squash clamp.
    #[inline]
    pub fn predict_with_logit(&mut self, inputs: &[i32], extra: i32) -> i32 {
        let base = self.sel * self.n;
        let ws = &self.w[base..base + self.n];
        let dot = dot_i64(ws, inputs);
        self.pr = self.squash_logit((dot >> 16) as i32 + extra);
        self.pr
    }

    /// R44: bounded dot-product prediction over a truncated live input slice,
    /// with the final bias input handled separately as `tail_x`.
    #[inline(always)]
    pub fn predict_with_logit_bounded(
        &mut self,
        inputs: &[i32],
        extra: i32,
        tail_x: i32,
    ) -> i32 {
        let base = self.sel * self.n;
        let ws = &self.w[base..base + self.n];
        let mut dot = dot_i64(ws, inputs);
        dot += (ws[self.n - 1] as i64) * (tail_x as i64);
        self.pr = self.squash_logit((dot >> 16) as i32 + extra);
        self.pr
    }

    /// Dot-product prediction with an extra logit-domain bias added before
    /// the single squash; the resulting probability is what `update_with`
    /// trains against. A zero bias is bit-identical to `predict_with`.
    #[inline]
    pub fn predict_with_bias(&mut self, inputs: &[i32], bias: i32) -> i32 {
        let base = self.sel * self.n;
        let ws = &self.w[base..base + self.n];
        let dot = dot_i64(ws, inputs);
        self.pr = self.squash_logit((dot >> 16) as i32 + bias);
        self.pr
    }

    /// Weight update using the same borrowed inputs as [`Mixer::predict_with`].
    #[inline]
    pub fn update_with(&mut self, bit: u32, inputs: &[i32]) {
        let err = (bit as i32) * 4096 - self.pr;
        let base = self.sel * self.n;
        let ws = &mut self.w[base..base + self.n];
        update_weights(ws, inputs, err, self.lr_shift);
    }

    /// Specialized fused update for the flat-top5 adaptive range 10..=12,
    /// where the scaled-error form keeps the shift fused into `vsraq`.
    #[inline(always)]
    pub fn update_three_n12_lr(
        a: &mut Self,
        b: &mut Self,
        c: &mut Self,
        bit: u32,
        inputs: &[i32],
        sa: u32,
        sb: u32,
        sc: u32,
    ) {
        let target = bit as i32 * 4096;
        let ea = target - a.pr;
        let eb = target - b.pr;
        let ec = target - c.pr;
        #[cfg(target_arch = "aarch64")]
        unsafe {
            use std::arch::aarch64::*;
            debug_assert!((10..=12).contains(&sa) && (10..=12).contains(&sb) && (10..=12).contains(&sc));
            let vlo = vdupq_n_s32(-(1 << 22));
            let vhi = vdupq_n_s32(1 << 22);
            let xp = inputs.as_ptr();
            let pa = a.w.as_mut_ptr().add(a.sel * 12);
            let pb = b.w.as_mut_ptr().add(b.sel * 12);
            let pc = c.w.as_mut_ptr().add(c.sel * 12);
            let va = vdupq_n_s32(ea << (12 - sa));
            let vb = vdupq_n_s32(eb << (12 - sb));
            let vc = vdupq_n_s32(ec << (12 - sc));
            macro_rules! upd_lr_step {
                ($i:expr) => {{
                    let x = vld1q_s32(xp.add($i));
                    let wa = vld1q_s32(pa.add($i));
                    let wb = vld1q_s32(pb.add($i));
                    let wc = vld1q_s32(pc.add($i));
                    let na = vsraq_n_s32::<12>(wa, vmulq_s32(va, x));
                    let nb = vsraq_n_s32::<12>(wb, vmulq_s32(vb, x));
                    let nc = vsraq_n_s32::<12>(wc, vmulq_s32(vc, x));
                    vst1q_s32(pa.add($i), vminq_s32(vmaxq_s32(na, vlo), vhi));
                    vst1q_s32(pb.add($i), vminq_s32(vmaxq_s32(nb, vlo), vhi));
                    vst1q_s32(pc.add($i), vminq_s32(vmaxq_s32(nc, vlo), vhi));
                }};
            }
            upd_lr_step!(0);
            upd_lr_step!(4);
            upd_lr_step!(8);
        }
        #[cfg(not(target_arch = "aarch64"))]
        {
            let pa = a.sel * 12;
            let pb = b.sel * 12;
            let pc = c.sel * 12;
            for i in 0..12 {
                let x = inputs[i];
                a.w[pa + i] = (a.w[pa + i] + ((ea * x) >> sa)).clamp(-(1 << 22), 1 << 22);
                b.w[pb + i] = (b.w[pb + i] + ((eb * x) >> sb)).clamp(-(1 << 22), 1 << 22);
                c.w[pc + i] = (c.w[pc + i] + ((ec * x) >> sc)).clamp(-(1 << 22), 1 << 22);
            }
        }
    }

    /// Fused update of three 12-input first-level mixers sharing the same
    /// input vector. Keeps the exact per-lane arithmetic of `update_with`.
    #[inline(always)]
    pub fn update_three_n12(
        a: &mut Self,
        b: &mut Self,
        c: &mut Self,
        bit: u32,
        inputs: &[i32],
    ) {
        if a.n != 12
            || b.n != 12
            || c.n != 12
            || a.lr_shift != 12
            || b.lr_shift != 12
            || c.lr_shift != 12
            || inputs.len() < 12
        {
            a.update_with(bit, inputs);
            b.update_with(bit, inputs);
            c.update_with(bit, inputs);
            return;
        }
        let target = bit as i32 * 4096;
        let ea = target - a.pr;
        let eb = target - b.pr;
        let ec = target - c.pr;
        #[cfg(target_arch = "aarch64")]
        unsafe {
            use std::arch::aarch64::*;
            let va = vdupq_n_s32(ea);
            let vb = vdupq_n_s32(eb);
            let vc = vdupq_n_s32(ec);
            let vlo = vdupq_n_s32(-(1 << 22));
            let vhi = vdupq_n_s32(1 << 22);
            let xp = inputs.as_ptr();
            let pa = a.w.as_mut_ptr().add(a.sel * 12);
            let pb = b.w.as_mut_ptr().add(b.sel * 12);
            let pc = c.w.as_mut_ptr().add(c.sel * 12);
            macro_rules! upd_step {
                ($i:expr) => {{
                    let x = vld1q_s32(xp.add($i));
                    let wa = vld1q_s32(pa.add($i));
                    let wb = vld1q_s32(pb.add($i));
                    let wc = vld1q_s32(pc.add($i));
                    let na = vsraq_n_s32::<12>(wa, vmulq_s32(va, x));
                    let nb = vsraq_n_s32::<12>(wb, vmulq_s32(vb, x));
                    let nc = vsraq_n_s32::<12>(wc, vmulq_s32(vc, x));
                    vst1q_s32(pa.add($i), vminq_s32(vmaxq_s32(na, vlo), vhi));
                    vst1q_s32(pb.add($i), vminq_s32(vmaxq_s32(nb, vlo), vhi));
                    vst1q_s32(pc.add($i), vminq_s32(vmaxq_s32(nc, vlo), vhi));
                }};
            }
            upd_step!(0);
            upd_step!(4);
            upd_step!(8);
        }
        #[cfg(not(target_arch = "aarch64"))]
        {
            let pa = a.sel * 12;
            let pb = b.sel * 12;
            let pc = c.sel * 12;
            for i in 0..12 {
                let x = inputs[i];
                let da = (ea * x) >> 12;
                let db = (eb * x) >> 12;
                let dc = (ec * x) >> 12;
                a.w[pa + i] = (a.w[pa + i] + da).clamp(-(1 << 22), 1 << 22);
                b.w[pb + i] = (b.w[pb + i] + db).clamp(-(1 << 22), 1 << 22);
                c.w[pc + i] = (c.w[pc + i] + dc).clamp(-(1 << 22), 1 << 22);
            }
        }
    }

    /// Fused update of three 12-input first-level mixers with independent
    /// per-mixer learning-rate shifts (used by the adaptive revision-6 path).
    #[inline(always)]
    pub fn update_three_n12_shift(
        a: &mut Self,
        b: &mut Self,
        c: &mut Self,
        bit: u32,
        inputs: &[i32],
        sa: u32,
        sb: u32,
        sc: u32,
    ) {
        debug_assert!(a.n == 12 && b.n == 12 && c.n == 12 && inputs.len() >= 12);
        let target = bit as i32 * 4096;
        let ea = target - a.pr;
        let eb = target - b.pr;
        let ec = target - c.pr;
        #[cfg(target_arch = "aarch64")]
        unsafe {
            use std::arch::aarch64::*;
            let vlo = vdupq_n_s32(-(1 << 22));
            let vhi = vdupq_n_s32(1 << 22);
            let xp = inputs.as_ptr();
            let pa = a.w.as_mut_ptr().add(a.sel * 12);
            let pb = b.w.as_mut_ptr().add(b.sel * 12);
            let pc = c.w.as_mut_ptr().add(c.sel * 12);
            if (10..=12).contains(&sa)
                && (10..=12).contains(&sb)
                && (10..=12).contains(&sc)
            {
                let va = vdupq_n_s32(ea << (12 - sa));
                let vb = vdupq_n_s32(eb << (12 - sb));
                let vc = vdupq_n_s32(ec << (12 - sc));
                macro_rules! upd_fast_step {
                    ($i:expr) => {{
                        let x = vld1q_s32(xp.add($i));
                        let wa = vld1q_s32(pa.add($i));
                        let wb = vld1q_s32(pb.add($i));
                        let wc = vld1q_s32(pc.add($i));
                        let na = vsraq_n_s32::<12>(wa, vmulq_s32(va, x));
                        let nb = vsraq_n_s32::<12>(wb, vmulq_s32(vb, x));
                        let nc = vsraq_n_s32::<12>(wc, vmulq_s32(vc, x));
                        vst1q_s32(pa.add($i), vminq_s32(vmaxq_s32(na, vlo), vhi));
                        vst1q_s32(pb.add($i), vminq_s32(vmaxq_s32(nb, vlo), vhi));
                        vst1q_s32(pc.add($i), vminq_s32(vmaxq_s32(nc, vlo), vhi));
                    }};
                }
                upd_fast_step!(0);
                upd_fast_step!(4);
                upd_fast_step!(8);
            } else {
                let va = vdupq_n_s32(ea);
                let vb = vdupq_n_s32(eb);
                let vc = vdupq_n_s32(ec);
                let vsa = vdupq_n_s32(-(sa as i32));
                let vsb = vdupq_n_s32(-(sb as i32));
                let vsc = vdupq_n_s32(-(sc as i32));
                macro_rules! upd_slow_step {
                    ($i:expr) => {{
                        let x = vld1q_s32(xp.add($i));
                        let wa = vld1q_s32(pa.add($i));
                        let wb = vld1q_s32(pb.add($i));
                        let wc = vld1q_s32(pc.add($i));
                        let da = vshlq_s32(vmulq_s32(va, x), vsa);
                        let db = vshlq_s32(vmulq_s32(vb, x), vsb);
                        let dc = vshlq_s32(vmulq_s32(vc, x), vsc);
                        vst1q_s32(pa.add($i), vminq_s32(vmaxq_s32(vaddq_s32(wa, da), vlo), vhi));
                        vst1q_s32(pb.add($i), vminq_s32(vmaxq_s32(vaddq_s32(wb, db), vlo), vhi));
                        vst1q_s32(pc.add($i), vminq_s32(vmaxq_s32(vaddq_s32(wc, dc), vlo), vhi));
                    }};
                }
                upd_slow_step!(0);
                upd_slow_step!(4);
                upd_slow_step!(8);
            }
        }
        #[cfg(not(target_arch = "aarch64"))]
        {
            let pa = a.sel * 12;
            let pb = b.sel * 12;
            let pc = c.sel * 12;
            for i in 0..12 {
                let x = inputs[i];
                let da = (ea * x) >> sa;
                let db = (eb * x) >> sb;
                let dc = (ec * x) >> sc;
                a.w[pa + i] = (a.w[pa + i] + da).clamp(-(1 << 22), 1 << 22);
                b.w[pb + i] = (b.w[pb + i] + db).clamp(-(1 << 22), 1 << 22);
                c.w[pc + i] = (c.w[pc + i] + dc).clamp(-(1 << 22), 1 << 22);
            }
        }
    }

    /// Flat-top5 output-mixer update for the 12/13 adaptive learning-rate
    /// range, using a single variable-shift vector path.
    #[inline(always)]
    pub fn update_n4_lr(&mut self, bit: u32, inputs: &[i32], lr_shift: u32) {
        debug_assert!(self.n == 4 && inputs.len() >= 4 && (lr_shift == 12 || lr_shift == 13));
        let err = bit as i32 * 4096 - self.pr;
        #[cfg(target_arch = "aarch64")]
        unsafe {
            use std::arch::aarch64::*;
            let verr = vdupq_n_s32(err);
            let vlo = vdupq_n_s32(-(1 << 22));
            let vhi = vdupq_n_s32(1 << 22);
            let wp = self.w.as_mut_ptr().add(self.sel * 4);
            let x = vld1q_s32(inputs.as_ptr());
            let w = vld1q_s32(wp);
            let d = vshlq_s32(
                vmulq_s32(verr, x),
                vdupq_n_s32(-(lr_shift as i32)),
            );
            vst1q_s32(wp, vminq_s32(vmaxq_s32(vaddq_s32(w, d), vlo), vhi));
        }
        #[cfg(not(target_arch = "aarch64"))]
        {
            let base = self.sel * 4;
            for i in 0..4 {
                let d = (err * inputs[i]) >> lr_shift;
                self.w[base + i] = (self.w[base + i] + d).clamp(-(1 << 22), 1 << 22);
            }
        }
    }

    /// Unrolled mode-11 update for three width-21 mixers; shifts are 10..=13.
    #[inline(always)]
    pub fn update_three_n21_shift(
        a: &mut Self,
        b: &mut Self,
        c: &mut Self,
        bit: u32,
        inputs: &[i32],
        sa: u32,
        sb: u32,
        sc: u32,
    ) {
        debug_assert!(
            a.n == 21 && b.n == 21 && c.n == 21 && inputs.len() >= 21
                && (10..=13).contains(&sa)
                && (10..=13).contains(&sb)
                && (10..=13).contains(&sc)
        );
        let target = bit as i32 * 4096;
        let ea = target - a.pr;
        let eb = target - b.pr;
        let ec = target - c.pr;
        #[cfg(target_arch = "aarch64")]
        unsafe {
            use std::arch::aarch64::*;
            let vlo = vdupq_n_s32(-(1 << 22));
            let vhi = vdupq_n_s32(1 << 22);
            let xp = inputs.as_ptr();
            let pa = a.w.as_mut_ptr().add(a.sel * 21);
            let pb = b.w.as_mut_ptr().add(b.sel * 21);
            let pc = c.w.as_mut_ptr().add(c.sel * 21);
            let va_s = vdupq_n_s32(ea << (13 - sa));
            let vb_s = vdupq_n_s32(eb << (13 - sb));
            let vc_s = vdupq_n_s32(ec << (13 - sc));
            macro_rules! upd_step {
                ($i:expr) => {{
                    let x = vld1q_s32(xp.add($i));
                    let wa = vld1q_s32(pa.add($i));
                    let wb = vld1q_s32(pb.add($i));
                    let wc = vld1q_s32(pc.add($i));
                    let na = vsraq_n_s32::<13>(wa, vmulq_s32(va_s, x));
                    let nb = vsraq_n_s32::<13>(wb, vmulq_s32(vb_s, x));
                    let nc = vsraq_n_s32::<13>(wc, vmulq_s32(vc_s, x));
                    vst1q_s32(pa.add($i), vminq_s32(vmaxq_s32(na, vlo), vhi));
                    vst1q_s32(pb.add($i), vminq_s32(vmaxq_s32(nb, vlo), vhi));
                    vst1q_s32(pc.add($i), vminq_s32(vmaxq_s32(nc, vlo), vhi));
                }};
            }
            upd_step!(0);
            upd_step!(4);
            upd_step!(8);
            upd_step!(12);
            upd_step!(16);
            let x = *xp.add(20);
            *pa.add(20) = (*pa.add(20) + ((ea * x) >> sa)).clamp(-(1 << 22), 1 << 22);
            *pb.add(20) = (*pb.add(20) + ((eb * x) >> sb)).clamp(-(1 << 22), 1 << 22);
            *pc.add(20) = (*pc.add(20) + ((ec * x) >> sc)).clamp(-(1 << 22), 1 << 22);
        }
        #[cfg(not(target_arch = "aarch64"))]
        {
            let pa = a.sel * 21;
            let pb = b.sel * 21;
            let pc = c.sel * 21;
            for i in 0..21 {
                let x = inputs[i];
                a.w[pa + i] = (a.w[pa + i] + ((ea * x) >> sa)).clamp(-(1 << 22), 1 << 22);
                b.w[pb + i] = (b.w[pb + i] + ((eb * x) >> sb)).clamp(-(1 << 22), 1 << 22);
                c.w[pc + i] = (c.w[pc + i] + ((ec * x) >> sc)).clamp(-(1 << 22), 1 << 22);
            }
        }
    }

    #[inline(always)]
    pub fn update_three_n22_shift(
        a: &mut Self,
        b: &mut Self,
        c: &mut Self,
        bit: u32,
        inputs: &[i32],
        sa: u32,
        sb: u32,
        sc: u32,
    ) {
        debug_assert!(
            a.n == 22 && b.n == 22 && c.n == 22 && inputs.len() >= 22
                && (10..=13).contains(&sa)
                && (10..=13).contains(&sb)
                && (10..=13).contains(&sc)
        );
        let target = bit as i32 * 4096;
        let ea = target - a.pr;
        let eb = target - b.pr;
        let ec = target - c.pr;
        #[cfg(target_arch = "aarch64")]
        unsafe {
            use std::arch::aarch64::*;
            let vlo = vdupq_n_s32(-(1 << 22));
            let vhi = vdupq_n_s32(1 << 22);
            let xp = inputs.as_ptr();
            let pa = a.w.as_mut_ptr().add(a.sel * 22);
            let pb = b.w.as_mut_ptr().add(b.sel * 22);
            let pc = c.w.as_mut_ptr().add(c.sel * 22);
            let va = vdupq_n_s32(ea << (13 - sa));
            let vb = vdupq_n_s32(eb << (13 - sb));
            let vc = vdupq_n_s32(ec << (13 - sc));
            macro_rules! upd_step {
                ($i:expr) => {{
                    let x = vld1q_s32(xp.add($i));
                    let wa = vld1q_s32(pa.add($i));
                    let wb = vld1q_s32(pb.add($i));
                    let wc = vld1q_s32(pc.add($i));
                    let na = vsraq_n_s32::<13>(wa, vmulq_s32(va, x));
                    let nb = vsraq_n_s32::<13>(wb, vmulq_s32(vb, x));
                    let nc = vsraq_n_s32::<13>(wc, vmulq_s32(vc, x));
                    vst1q_s32(pa.add($i), na);
                    vst1q_s32(pb.add($i), nb);
                    vst1q_s32(pc.add($i), nc);
                }};
            }
            upd_step!(0);
            upd_step!(4);
            upd_step!(8);
            upd_step!(12);
            upd_step!(16);
            let x20 = *xp.add(20);
            *pa.add(20) = (*pa.add(20) + ((ea * x20) >> sa)).clamp(-(1 << 22), 1 << 22);
            *pb.add(20) = (*pb.add(20) + ((eb * x20) >> sb)).clamp(-(1 << 22), 1 << 22);
            *pc.add(20) = (*pc.add(20) + ((ec * x20) >> sc)).clamp(-(1 << 22), 1 << 22);
            let x21 = *xp.add(21);
            *pa.add(21) = (*pa.add(21) + ((ea * x21) >> sa)).clamp(-(1 << 22), 1 << 22);
            *pb.add(21) = (*pb.add(21) + ((eb * x21) >> sb)).clamp(-(1 << 22), 1 << 22);
            *pc.add(21) = (*pc.add(21) + ((ec * x21) >> sc)).clamp(-(1 << 22), 1 << 22);
        }
        #[cfg(not(target_arch = "aarch64"))]
        {
            let pa = a.sel * 22;
            let pb = b.sel * 22;
            let pc = c.sel * 22;
            for i in 0..22 {
                let x = inputs[i];
                a.w[pa + i] = (a.w[pa + i] + ((ea * x) >> sa)).clamp(-(1 << 22), 1 << 22);
                b.w[pb + i] = (b.w[pb + i] + ((eb * x) >> sb)).clamp(-(1 << 22), 1 << 22);
                c.w[pc + i] = (c.w[pc + i] + ((ec * x) >> sc)).clamp(-(1 << 22), 1 << 22);
            }
        }
    }

/// Unrolled unbounded fused update for the large width-24 path with
    /// fixed shifts 11 and 12 on the outer mixers and an adaptive middle shift.
    #[inline(always)]
    pub fn update_three_n24_large_shift(
        a: &mut Self,
        b: &mut Self,
        c: &mut Self,
        bit: u32,
        inputs: &[i32],
        sb: u32,
    ) {
        debug_assert!(a.n == 20 && b.n == 20 && c.n == 20 && inputs.len() >= 20);
        let target = bit as i32 * 4096;
        let ea = target - a.pr;
        let eb = target - b.pr;
        let ec = target - c.pr;
        #[cfg(target_arch = "aarch64")]
        unsafe {
            use std::arch::aarch64::*;
            let xp = inputs.as_ptr();
            let pa = a.w.as_mut_ptr().add(a.sel * 20);
            let pb = b.w.as_mut_ptr().add(b.sel * 20);
            let pc = c.w.as_mut_ptr().add(c.sel * 20);
            let va = vdupq_n_s32(ea);
            let vb = vdupq_n_s32(eb);
            let vc = vdupq_n_s32(ec);
            let vsb = vdupq_n_s32(-(sb as i32));
            macro_rules! upd_step {
                ($i:expr) => {{
                    let x = vld1q_s32(xp.add($i));
                    let wa = vld1q_s32(pa.add($i));
                    let wb = vld1q_s32(pb.add($i));
                    let wc = vld1q_s32(pc.add($i));
                    let na = vsraq_n_s32::<11>(wa, vmulq_s32(va, x));
                    let nb = vaddq_s32(wb, vshlq_s32(vmulq_s32(vb, x), vsb));
                    let nc = vsraq_n_s32::<12>(wc, vmulq_s32(vc, x));
                    vst1q_s32(pa.add($i), na);
                    vst1q_s32(pb.add($i), nb);
                    vst1q_s32(pc.add($i), nc);
                }};
            }
            upd_step!(0);
            upd_step!(4);
            upd_step!(8);
            upd_step!(12);
            upd_step!(16);
        }
        #[cfg(not(target_arch = "aarch64"))]
        {
            let pa = a.sel * 20;
            let pb = b.sel * 20;
            let pc = c.sel * 20;
            for i in 0..20 {
                let x = inputs[i];
                a.w[pa + i] += (ea * x) >> 11;
                b.w[pb + i] += (eb * x) >> sb;
                c.w[pc + i] += (ec * x) >> 12;
            }
        }
    }

    /// Width-24 large prediction using a cached first weight row.
    #[cfg(target_arch = "aarch64")]
    #[inline(always)]
    pub fn predict_three_n24_cached_a(
        a: &mut Self,
        b: &mut Self,
        c: &mut Self,
        pa: &[std::arch::aarch64::int32x4_t; 5],
        pb: *const i32,
        pc: *const i32,
        inputs: &[i32],
        squash: &'static [i16; 4096],
    ) -> (i32, i32, i32) {
        unsafe {
            use std::arch::aarch64::*;
            let xp = inputs.as_ptr();
            let x0 = vld1q_s32(xp);
            let x1 = vld1q_s32(xp.add(4));
            let x2 = vld1q_s32(xp.add(8));
            let x3 = vld1q_s32(xp.add(12));
            let x4 = vld1q_s32(xp.add(16));
            let b0 = vld1q_s32(pb);
            let b1 = vld1q_s32(pb.add(4));
            let b2 = vld1q_s32(pb.add(8));
            let b3 = vld1q_s32(pb.add(12));
            let b4 = vld1q_s32(pb.add(16));
            let c0 = vld1q_s32(pc);
            let c1 = vld1q_s32(pc.add(4));
            let c2 = vld1q_s32(pc.add(8));
            let c3 = vld1q_s32(pc.add(12));
            let c4 = vld1q_s32(pc.add(16));
            let da = gate_dot5(x0, x1, x2, x3, x4, pa[0], pa[1], pa[2], pa[3], pa[4]);
            let db = gate_dot5(x0, x1, x2, x3, x4, b0, b1, b2, b3, b4);
            let dc = gate_dot5(x0, x1, x2, x3, x4, c0, c1, c2, c3, c4);
            let dota = vgetq_lane_s64::<0>(da) + vgetq_lane_s64::<1>(da);
            let dotb = vgetq_lane_s64::<0>(db) + vgetq_lane_s64::<1>(db);
            let dotc = vgetq_lane_s64::<0>(dc) + vgetq_lane_s64::<1>(dc);
            let pra = squash_at(squash, (dota >> 16) as i32);
            let prb = squash_at(squash, (dotb >> 16) as i32);
            let prc = squash_at(squash, (dotc >> 16) as i32);
            a.pr = pra;
            b.pr = prb;
            c.pr = prc;
            (pra, prb, prc)
        }
    }

    #[cfg(target_arch = "aarch64")]
    #[inline(always)]
    unsafe fn update_three_n24_large_const_cached_a<const SB: i32>(
        pa: &mut [std::arch::aarch64::int32x4_t; 5],
        pb: *mut i32,
        pc: *mut i32,
        xp: *const i32,
        ea: i32,
        eb: i32,
        ec: i32,
    ) {
        use std::arch::aarch64::*;
        let va = vdupq_n_s32(ea);
        let vb = vdupq_n_s32(eb);
        let vc = vdupq_n_s32(ec);
        macro_rules! upd_step {
            ($i:expr, $j:expr) => {{
                let x = vld1q_s32(xp.add($i));
                let wa = pa[$j];
                let wb = vld1q_s32(pb.add($i));
                let wc = vld1q_s32(pc.add($i));
                let na = vsraq_n_s32::<11>(wa, vmulq_s32(va, x));
                let nb = vsraq_n_s32::<SB>(wb, vmulq_s32(vb, x));
                let nc = vsraq_n_s32::<12>(wc, vmulq_s32(vc, x));
                pa[$j] = na;
                vst1q_s32(pb.add($i), nb);
                vst1q_s32(pc.add($i), nc);
            }};
        }
        upd_step!(0, 0);
        upd_step!(4, 1);
        upd_step!(8, 2);
        upd_step!(12, 3);
        upd_step!(16, 4);
    }

    /// Width-24 large update using a cached first weight row.
    #[cfg(target_arch = "aarch64")]
    #[inline(always)]
    pub fn update_three_n24_large_shift_cached_a(
        pa: &mut [std::arch::aarch64::int32x4_t; 5],
        pb: *mut i32,
        pc: *mut i32,
        pr_a: i32,
        pr_b: i32,
        pr_c: i32,
        bit: u32,
        inputs: &[i32],
        sb: u32,
    ) {
        let target = bit as i32 * 4096;
        let ea = target - pr_a;
        let eb = target - pr_b;
        let ec = target - pr_c;
        unsafe {
            use std::arch::aarch64::*;
            let xp = inputs.as_ptr();
            match sb {
                11 => Self::update_three_n24_large_const_cached_a::<11>(pa, pb, pc, xp, ea, eb, ec),
                12 => Self::update_three_n24_large_const_cached_a::<12>(pa, pb, pc, xp, ea, eb, ec),
                13 => Self::update_three_n24_large_const_cached_a::<13>(pa, pb, pc, xp, ea, eb, ec),
                _ => {
                    let va = vdupq_n_s32(ea);
                    let vb = vdupq_n_s32(eb);
                    let vc = vdupq_n_s32(ec);
                    let vsb = vdupq_n_s32(-(sb as i32));
                    macro_rules! upd_step {
                        ($i:expr, $j:expr) => {{
                            let x = vld1q_s32(xp.add($i));
                            let wa = pa[$j];
                            let wb = vld1q_s32(pb.add($i));
                            let wc = vld1q_s32(pc.add($i));
                            let na = vsraq_n_s32::<11>(wa, vmulq_s32(va, x));
                            let nb = vaddq_s32(wb, vshlq_s32(vmulq_s32(vb, x), vsb));
                            let nc = vsraq_n_s32::<12>(wc, vmulq_s32(vc, x));
                            pa[$j] = na;
                            vst1q_s32(pb.add($i), nb);
                            vst1q_s32(pc.add($i), nc);
                        }};
                    }
                    upd_step!(0, 0);
                    upd_step!(4, 1);
                    upd_step!(8, 2);
                    upd_step!(12, 3);
                    upd_step!(16, 4);
                            }
            }
        }
    }

    /// Width-24 large update using precomputed weight row pointers.
    #[inline(always)]
    pub fn update_three_n24_large_shift_raw(
        pa: *mut i32,
        pb: *mut i32,
        pc: *mut i32,
        pr_a: i32,
        pr_b: i32,
        pr_c: i32,
        bit: u32,
        inputs: &[i32],
        sb: u32,
    ) {
        let target = bit as i32 * 4096;
        let ea = target - pr_a;
        let eb = target - pr_b;
        let ec = target - pr_c;
        #[cfg(target_arch = "aarch64")]
        unsafe {
            let xp = inputs.as_ptr();
            match sb {
                11 => update_three_n24_large_const::<11>(pa, pb, pc, xp, ea, eb, ec),
                12 => update_three_n24_large_const::<12>(pa, pb, pc, xp, ea, eb, ec),
                13 => update_three_n24_large_const::<13>(pa, pb, pc, xp, ea, eb, ec),
                _ => {
                    use std::arch::aarch64::*;
                    let va = vdupq_n_s32(ea);
                    let vb = vdupq_n_s32(eb);
                    let vc = vdupq_n_s32(ec);
                    let vsb = vdupq_n_s32(-(sb as i32));
                    macro_rules! upd_step {
                        ($i:expr) => {{
                            let x = vld1q_s32(xp.add($i));
                            let wa = vld1q_s32(pa.add($i));
                            let wb = vld1q_s32(pb.add($i));
                            let wc = vld1q_s32(pc.add($i));
                            let na = vsraq_n_s32::<11>(wa, vmulq_s32(va, x));
                            let nb = vaddq_s32(wb, vshlq_s32(vmulq_s32(vb, x), vsb));
                            let nc = vsraq_n_s32::<12>(wc, vmulq_s32(vc, x));
                            vst1q_s32(pa.add($i), na);
                            vst1q_s32(pb.add($i), nb);
                            vst1q_s32(pc.add($i), nc);
                        }};
                    }
                    upd_step!(0);
                    upd_step!(4);
                    upd_step!(8);
                    upd_step!(12);
                    upd_step!(16);
                }
            }
        }
        #[cfg(not(target_arch = "aarch64"))]
        unsafe {
            for i in 0..20usize {
                let x = inputs[i];
                *pa.add(i) += (ea * x) >> 11;
                *pb.add(i) += (eb * x) >> sb;
                *pc.add(i) += (ec * x) >> 12;
            }
        }
    }


    /// Fused width-16 small-mixer prediction and weight update.
    #[inline(always)]
    pub fn predict_update_two_n16_raw(
        pa: *mut i32,
        pb: *mut i32,
        inputs: &[i32],
        bit: u32,
        squash: &'static [i16; 4096],
    ) -> (i32, i32) {
        #[cfg(target_arch = "aarch64")]
        unsafe {
            use std::arch::aarch64::*;
            let xp = inputs.as_ptr();
            let x0 = vld1q_s32(xp);
            let x0lo = vget_low_s32(x0);
            let x1 = vld1q_s32(xp.add(4));
            let x1lo = vget_low_s32(x1);
            let wa0 = vld1q_s32(pa);
            let wb0 = vld1q_s32(pb);
            let wa1 = vld1q_s32(pa.add(4));
            let wb1 = vld1q_s32(pb.add(4));
            let mut da = vmull_s32(vget_low_s32(wa0), x0lo);
            let mut db = vmull_s32(vget_low_s32(wb0), x0lo);
            da = vmlal_high_s32(da, wa0, x0);
            db = vmlal_high_s32(db, wb0, x0);
            da = vmlal_s32(da, vget_low_s32(wa1), x1lo);
            da = vmlal_high_s32(da, wa1, x1);
            db = vmlal_s32(db, vget_low_s32(wb1), x1lo);
            db = vmlal_high_s32(db, wb1, x1);
            let sums = vpaddq_s64(da, db);
            let shifted = vshrn_n_s64::<16>(sums);
            let clamped = vshr_n_s32::<20>(vqshl_n_s32::<20>(shifted));
            let sp = squash.as_ptr().add(2048);
            let pra = *sp.offset(vget_lane_s32::<0>(clamped) as isize) as i32;
            let prb = *sp.offset(vget_lane_s32::<1>(clamped) as isize) as i32;
            let target = bit as i32 * 4096;
            let ca = vdupq_n_s32(target - pra);
            let cb = vdupq_n_s32(target - prb);
            vst1q_s32(pa, vsraq_n_s32::<11>(wa0, vmulq_s32(ca, x0)));
            vst1q_s32(pb, vsraq_n_s32::<11>(wb0, vmulq_s32(cb, x0)));
            vst1q_s32(pa.add(4), vsraq_n_s32::<11>(wa1, vmulq_s32(ca, x1)));
            vst1q_s32(pb.add(4), vsraq_n_s32::<11>(wb1, vmulq_s32(cb, x1)));
            (pra, prb)
        }
        #[cfg(not(target_arch = "aarch64"))]
        unsafe {
            let mut dota = 0i64;
            let mut dotb = 0i64;
            for i in 0..8usize {
                dota += (*pa.add(i) as i64) * (inputs[i] as i64);
                dotb += (*pb.add(i) as i64) * (inputs[i] as i64);
            }
            let pra = squash_at(squash, (dota >> 16) as i32);
            let prb = squash_at(squash, (dotb >> 16) as i32);
            let target = bit as i32 * 4096;
            let ea = target - pra;
            let eb = target - prb;
            for i in 0..8usize {
                let x = inputs[i];
                *pa.add(i) += (ea * x) >> 11;
                *pb.add(i) += (eb * x) >> 11;
            }
            (pra, prb)
        }
    }

    /// Fused width-8 output-mixer prediction and weight update.
    #[inline(always)]
    pub fn predict_update_n8_raw(
        wp: *mut i32,
        l0: i32,
        l1: i32,
        l2: i32,
        l3_clamp: *const i16,
        bit: u32,
        squash: &'static [i16; 4096],
    ) -> i32 {
        let mut l3 = unsafe { *l3_clamp.offset((3 * l0 + l1 - l2) as isize) as i32 };
        #[cfg(target_arch = "aarch64")]
        unsafe {
            core::arch::asm!("/* {x} */", x = inout(reg) l3, options(nomem, nostack, preserves_flags));
            use std::arch::aarch64::*;
            let w0 = vld1q_s32(wp);
            let mut x0 = vdupq_n_s32(0);
            x0 = vsetq_lane_s32::<0>(l0, x0);
            x0 = vsetq_lane_s32::<1>(l1, x0);
            x0 = vsetq_lane_s32::<2>(l2, x0);
            x0 = vsetq_lane_s32::<3>(l3, x0);
            let a = dot4_n32_wide(w0, x0);
            let narrowed = vshrn_n_s64::<16>(pair_sum_dup_s64(a));
            let clamped = vshr_n_s32::<20>(vqshl_n_s32::<20>(narrowed));
            let sp = squash.as_ptr().add(2048);
            let pr = *sp.offset(vget_lane_s32::<0>(clamped) as isize) as i32;
            let err = bit as i32 * 4096 - pr;
            let verr = vdupq_n_s32(err);
            vst1q_s32(wp, vrsraq_n_s32::<14>(w0, vmulq_s32(verr, x0)));
            pr
        }
        #[cfg(not(target_arch = "aarch64"))]
        unsafe {
            let logits = [l0, l1, l2, ((3 * l0 + l1 - l2) / 2).clamp(-448, 448)];
            let mut dot = 0i64;
            for i in 0..4usize {
                dot += (*wp.add(i) as i64) * (logits[i] as i64);
            }
            let pr = squash_at(squash, (dot >> 16) as i32);
            let err = bit as i32 * 4096 - pr;
            for i in 0..4usize {
                *wp.add(i) += ((err * logits[i]) + (1 << 13)) >> 14;
            }
            pr
        }
    }

    /// Fused low-4-bit width-8 output-mixer prediction and weight update.
    #[inline(always)]
    pub fn predict_update_n8_lo4_raw(
        wp: *mut i32,
        l0: i32,
        l1: i32,
        l2: i32,
        l3_clamp: *const i16,
        bit: u32,
        squash: &'static [i16; 4096],
    ) -> i32 {
        let mut l3 = unsafe { *l3_clamp.offset((3 * l0 + l1 - l2) as isize) as i32 };
        #[cfg(target_arch = "aarch64")]
        unsafe {
            core::arch::asm!("/* {x} */", x = inout(reg) l3, options(nomem, nostack, preserves_flags));
            use std::arch::aarch64::*;
            let w0 = vld1q_s32(wp);
            let mut x0 = vdupq_n_s32(0);
            x0 = vsetq_lane_s32::<0>(l0, x0);
            x0 = vsetq_lane_s32::<1>(l1, x0);
            x0 = vsetq_lane_s32::<2>(l2, x0);
            x0 = vsetq_lane_s32::<3>(l3, x0);
            let a = dot4_n32_wide(w0, x0);
            let narrowed = vshrn_n_s64::<16>(pair_sum_dup_s64(a));
            let clamped = vshr_n_s32::<20>(vqshl_n_s32::<20>(narrowed));
            let sp = squash.as_ptr().add(2048);
            let pr = *sp.offset(vget_lane_s32::<0>(clamped) as isize) as i32;
            let err = bit as i32 * 4096 - pr;
            let verr = vdupq_n_s32(err);
            vst1q_s32(wp, vrsraq_n_s32::<14>(w0, vmulq_s32(verr, x0)));
            pr
        }
        #[cfg(not(target_arch = "aarch64"))]
        unsafe {
            let logits = [l0, l1, l2, ((3 * l0 + l1 - l2) / 2).clamp(-640, 640)];
            let mut dot = 0i64;
            for i in 0..4usize {
                dot += (*wp.add(i) as i64) * (logits[i] as i64);
            }
            let pr = squash_at(squash, (dot >> 16) as i32);
            let err = bit as i32 * 4096 - pr;
            for i in 0..4usize {
                *wp.add(i) += ((err * logits[i]) + (1 << 13)) >> 14;
            }
            pr
        }
    }

    /// Fused width-5 output-mixer prediction and weight update.
    #[inline(always)]
    pub fn predict_update_n5_raw(
        wp: *mut i32,
        l0: i32,
        l1: i32,
        e0: i32,
        e1: i32,
        e2: i32,
        bit: u32,
        squash: &'static [i16; 4096],
    ) -> i32 {
        #[cfg(target_arch = "aarch64")]
        unsafe {
            use std::arch::aarch64::*;
            let w = vld1q_s32(wp);
            let mut x = vdupq_n_s32(0);
            x = vsetq_lane_s32::<0>(l0, x);
            x = vsetq_lane_s32::<1>(l1, x);
            x = vsetq_lane_s32::<2>(e0, x);
            x = vsetq_lane_s32::<3>(e1, x);
            let acc = dot4_n32_wide(w, x);
            let dot = vaddvq_s64(acc) + (*wp.add(4) as i64) * (e2 as i64);
            let pr = squash_centered(squash.as_ptr().add(2048), (dot >> 16) as i32);
            let err = bit as i32 * 4096 - pr;
            let verr = vdupq_n_s32(err);
            vst1q_s32(wp, vsraq_n_s32::<13>(w, vmulq_s32(verr, x)));
            *wp.add(4) += (err * e2) >> 13;
            pr
        }
        #[cfg(not(target_arch = "aarch64"))]
        unsafe {
            let logits = [l0, l1, e0, e1, e2];
            let mut dot = 0i64;
            for i in 0..5usize {
                dot += (*wp.add(i) as i64) * (logits[i] as i64);
            }
            let pr = squash_at(squash, (dot >> 16) as i32);
            let err = bit as i32 * 4096 - pr;
            for i in 0..5usize {
                *wp.add(i) += (err * logits[i]) >> 13;
            }
            pr
        }
    }

    /// Fused width-5 output mixer with a prefix-conditioned companion row
    /// (base row uses floor shift 13, prefix row uses rounded shift 14).
    #[inline(always)]
    pub fn predict_update_n5_dual_raw(
        wp: *mut i32,
        wq: *mut i32,
        l0: i32,
        l1: i32,
        e0: i32,
        e1: i32,
        e2: i32,
        bit: u32,
        squash: &'static [i16; 4096],
    ) -> i32 {
        #[cfg(target_arch = "aarch64")]
        unsafe {
            use std::arch::aarch64::*;
            let w = vld1q_s32(wp);
            let q = vld1q_s32(wq);
            let ws = vaddq_s32(w, q);
            let mut x = vdupq_n_s32(0);
            x = vsetq_lane_s32::<0>(l0, x);
            x = vsetq_lane_s32::<1>(l1, x);
            x = vsetq_lane_s32::<2>(e0, x);
            x = vsetq_lane_s32::<3>(e1, x);
            let w4v = *wp.add(4);
            let q4v = *wq.add(4);
            let acc = dot4_n32_wide(ws, x);
            let dot = vaddvq_s64(acc) + ((w4v + q4v) as i64) * (e2 as i64);
            let pr = squash_centered(squash.as_ptr().add(2048), (dot >> 16) as i32);
            let err = bit as i32 * 4096 - pr;
            let verr = vdupq_n_s32(err);
            let d = vmulq_s32(verr, x);
            vst1q_s32(wp, vsraq_n_s32::<13>(w, d));
            vst1q_s32(wq, vrsraq_n_s32::<14>(q, d));
            let p4 = err * e2;
            *wp.add(4) = w4v + (p4 >> 13);
            *wq.add(4) = q4v + ((p4 + (1 << 13)) >> 14);
            pr
        }
        #[cfg(not(target_arch = "aarch64"))]
        unsafe {
            let logits = [l0, l1, e0, e1, e2];
            let mut dot = 0i64;
            for i in 0..5usize {
                dot += ((*wp.add(i) + *wq.add(i)) as i64) * (logits[i] as i64);
            }
            let pr = squash_at(squash, (dot >> 16) as i32);
            let err = bit as i32 * 4096 - pr;
            for i in 0..5usize {
                *wp.add(i) += (err * logits[i]) >> 13;
                *wq.add(i) += (err * logits[i] + (1 << 13)) >> 14;
            }
            pr
        }
    }

    #[inline(always)]
    pub fn predict_n5_dual_at(
        &mut self,
        wp: *const i32,
        wq: *const i32,
        inputs: &[i32],
        squash: &'static [i16; 4096],
    ) -> i32 {
        let mut dot = 0i64;
        unsafe {
            let xp = inputs.as_ptr();
            for i in 0..5usize {
                dot += ((*wp.add(i) + *wq.add(i)) as i64)
                    * (*xp.add(i) as i64);
            }
        }
        self.pr = squash_at(squash, (dot >> 16) as i32);
        self.pr
    }

    #[inline(always)]
    pub fn update_n5_dual_shift_at(
        &mut self,
        wp: *mut i32,
        wq: *mut i32,
        bit: u32,
        inputs: &[i32],
        lr_shift: u32,
    ) {
        let err = (bit as i32) * 4096 - self.pr;
        unsafe {
            let xp = inputs.as_ptr();
            for i in 0..5usize {
                let x = *xp.add(i);
                *wp.add(i) += (err * x) >> lr_shift;
                *wq.add(i) += (err * x + (1 << 13)) >> 14;
            }
        }
    }

    /// Fused width-5 output-mixer prediction and update for the low-2-bit phase.
    #[inline(always)]
    pub fn predict_update_n5_lo2_raw(
        wp: *mut i32,
        l0: i32,
        l1: i32,
        bit: u32,
        squash: &'static [i16; 4096],
    ) -> i32 {
        unsafe {
            let dot = (*wp as i64) * (l0 as i64) + (*wp.add(1) as i64) * (l1 as i64);
            #[cfg(target_arch = "aarch64")]
            let pr = squash_centered(squash.as_ptr().add(2048), (dot >> 16) as i32);
            #[cfg(not(target_arch = "aarch64"))]
            let pr = squash_at(squash, (dot >> 16) as i32);
            let err = bit as i32 * 4096 - pr;
            *wp += (err * l0) >> 13;
            *wp.add(1) += (err * l1) >> 13;
            pr
        }
    }

    /// Fused width-24 prediction and weight update. Keeps weight rows in
    /// registers so the update does not reload them after the dot product.
    #[inline(always)]
    pub fn predict_update_three_n24_raw(
        pa: *mut i32,
        pb: *mut i32,
        pc: *mut i32,
        inputs: &[i32],
        bit: u32,
        sb: u32,
        squash: &'static [i16; 4096],
    ) -> (i32, i32, i32) {
        #[cfg(target_arch = "aarch64")]
        unsafe {
            use std::arch::aarch64::*;
            let xp = inputs.as_ptr();
            let mut alo = vdupq_n_s64(0);
            let mut ahi = vdupq_n_s64(0);
            let mut blo = vdupq_n_s64(0);
            let mut bhi = vdupq_n_s64(0);
            let mut clo = vdupq_n_s64(0);
            let mut chi = vdupq_n_s64(0);
            let x0 = vld1q_s32(xp.add(0));
            let x0lo = vget_low_s32(x0);
            let wa0 = vld1q_s32(pa.add(0));
            let wb0 = vld1q_s32(pb.add(0));
            let wc0 = vld1q_s32(pc.add(0));
            alo = vmlal_s32(alo, vget_low_s32(wa0), x0lo);
            ahi = vmlal_high_s32(ahi, wa0, x0);
            blo = vmlal_s32(blo, vget_low_s32(wb0), x0lo);
            bhi = vmlal_high_s32(bhi, wb0, x0);
            clo = vmlal_s32(clo, vget_low_s32(wc0), x0lo);
            chi = vmlal_high_s32(chi, wc0, x0);
            let x1 = vld1q_s32(xp.add(4));
            let x1lo = vget_low_s32(x1);
            let wa1 = vld1q_s32(pa.add(4));
            let wb1 = vld1q_s32(pb.add(4));
            let wc1 = vld1q_s32(pc.add(4));
            alo = vmlal_s32(alo, vget_low_s32(wa1), x1lo);
            ahi = vmlal_high_s32(ahi, wa1, x1);
            blo = vmlal_s32(blo, vget_low_s32(wb1), x1lo);
            bhi = vmlal_high_s32(bhi, wb1, x1);
            clo = vmlal_s32(clo, vget_low_s32(wc1), x1lo);
            chi = vmlal_high_s32(chi, wc1, x1);
            let x2 = vld1q_s32(xp.add(8));
            let x2lo = vget_low_s32(x2);
            let wa2 = vld1q_s32(pa.add(8));
            let wb2 = vld1q_s32(pb.add(8));
            let wc2 = vld1q_s32(pc.add(8));
            alo = vmlal_s32(alo, vget_low_s32(wa2), x2lo);
            ahi = vmlal_high_s32(ahi, wa2, x2);
            blo = vmlal_s32(blo, vget_low_s32(wb2), x2lo);
            bhi = vmlal_high_s32(bhi, wb2, x2);
            clo = vmlal_s32(clo, vget_low_s32(wc2), x2lo);
            chi = vmlal_high_s32(chi, wc2, x2);
            let x3 = vld1q_s32(xp.add(12));
            let x3lo = vget_low_s32(x3);
            let wa3 = vld1q_s32(pa.add(12));
            let wb3 = vld1q_s32(pb.add(12));
            let wc3 = vld1q_s32(pc.add(12));
            alo = vmlal_s32(alo, vget_low_s32(wa3), x3lo);
            ahi = vmlal_high_s32(ahi, wa3, x3);
            blo = vmlal_s32(blo, vget_low_s32(wb3), x3lo);
            bhi = vmlal_high_s32(bhi, wb3, x3);
            clo = vmlal_s32(clo, vget_low_s32(wc3), x3lo);
            chi = vmlal_high_s32(chi, wc3, x3);
            let x4 = vld1q_s32(xp.add(16));
            let x4lo = vget_low_s32(x4);
            let wa4 = vld1q_s32(pa.add(16));
            let wb4 = vld1q_s32(pb.add(16));
            let wc4 = vld1q_s32(pc.add(16));
            alo = vmlal_s32(alo, vget_low_s32(wa4), x4lo);
            ahi = vmlal_high_s32(ahi, wa4, x4);
            blo = vmlal_s32(blo, vget_low_s32(wb4), x4lo);
            bhi = vmlal_high_s32(bhi, wb4, x4);
            clo = vmlal_s32(clo, vget_low_s32(wc4), x4lo);
            chi = vmlal_high_s32(chi, wc4, x4);
            let da = vaddq_s64(alo, ahi);
            let db = vaddq_s64(blo, bhi);
            let dc = vaddq_s64(clo, chi);
            let dota = vgetq_lane_s64::<0>(da) + vgetq_lane_s64::<1>(da);
            let dotb = vgetq_lane_s64::<0>(db) + vgetq_lane_s64::<1>(db);
            let dotc = vgetq_lane_s64::<0>(dc) + vgetq_lane_s64::<1>(dc);
            let pra = squash_at(squash, (dota >> 16) as i32);
            let prb = squash_at(squash, (dotb >> 16) as i32);
            let prc = squash_at(squash, (dotc >> 16) as i32);
            let target = bit as i32 * 4096;
            let va = vdupq_n_s32(target - pra);
            let vb = vdupq_n_s32(target - prb);
            let vc = vdupq_n_s32(target - prc);
            let na0 = vsraq_n_s32::<11>(wa0, vmulq_s32(va, x0));
            let na1 = vsraq_n_s32::<11>(wa1, vmulq_s32(va, x1));
            let na2 = vsraq_n_s32::<11>(wa2, vmulq_s32(va, x2));
            let na3 = vsraq_n_s32::<11>(wa3, vmulq_s32(va, x3));
            let na4 = vsraq_n_s32::<11>(wa4, vmulq_s32(va, x4));
            let nc0 = vsraq_n_s32::<12>(wc0, vmulq_s32(vc, x0));
            let nc1 = vsraq_n_s32::<12>(wc1, vmulq_s32(vc, x1));
            let nc2 = vsraq_n_s32::<12>(wc2, vmulq_s32(vc, x2));
            let nc3 = vsraq_n_s32::<12>(wc3, vmulq_s32(vc, x3));
            let nc4 = vsraq_n_s32::<12>(wc4, vmulq_s32(vc, x4));
            vst1q_s32(pa.add(0), na0);
            vst1q_s32(pa.add(4), na1);
            vst1q_s32(pa.add(8), na2);
            vst1q_s32(pa.add(12), na3);
            vst1q_s32(pa.add(16), na4);
            vst1q_s32(pc.add(0), nc0);
            vst1q_s32(pc.add(4), nc1);
            vst1q_s32(pc.add(8), nc2);
            vst1q_s32(pc.add(12), nc3);
            vst1q_s32(pc.add(16), nc4);
            match sb {
                11 => {
                    vst1q_s32(pb.add(0), vsraq_n_s32::<11>(wb0, vmulq_s32(vb, x0)));
                    vst1q_s32(pb.add(4), vsraq_n_s32::<11>(wb1, vmulq_s32(vb, x1)));
                    vst1q_s32(pb.add(8), vsraq_n_s32::<11>(wb2, vmulq_s32(vb, x2)));
                    vst1q_s32(pb.add(12), vsraq_n_s32::<11>(wb3, vmulq_s32(vb, x3)));
                    vst1q_s32(pb.add(16), vsraq_n_s32::<11>(wb4, vmulq_s32(vb, x4)));
                }
                12 => {
                    vst1q_s32(pb.add(0), vsraq_n_s32::<12>(wb0, vmulq_s32(vb, x0)));
                    vst1q_s32(pb.add(4), vsraq_n_s32::<12>(wb1, vmulq_s32(vb, x1)));
                    vst1q_s32(pb.add(8), vsraq_n_s32::<12>(wb2, vmulq_s32(vb, x2)));
                    vst1q_s32(pb.add(12), vsraq_n_s32::<12>(wb3, vmulq_s32(vb, x3)));
                    vst1q_s32(pb.add(16), vsraq_n_s32::<12>(wb4, vmulq_s32(vb, x4)));
                }
                13 => {
                    vst1q_s32(pb.add(0), vsraq_n_s32::<13>(wb0, vmulq_s32(vb, x0)));
                    vst1q_s32(pb.add(4), vsraq_n_s32::<13>(wb1, vmulq_s32(vb, x1)));
                    vst1q_s32(pb.add(8), vsraq_n_s32::<13>(wb2, vmulq_s32(vb, x2)));
                    vst1q_s32(pb.add(12), vsraq_n_s32::<13>(wb3, vmulq_s32(vb, x3)));
                    vst1q_s32(pb.add(16), vsraq_n_s32::<13>(wb4, vmulq_s32(vb, x4)));
                }
                _ => {
                    let vsb = vdupq_n_s32(-(sb as i32));
                    vst1q_s32(pb.add(0), vaddq_s32(wb0, vshlq_s32(vmulq_s32(vb, x0), vsb)));
                    vst1q_s32(pb.add(4), vaddq_s32(wb1, vshlq_s32(vmulq_s32(vb, x1), vsb)));
                    vst1q_s32(pb.add(8), vaddq_s32(wb2, vshlq_s32(vmulq_s32(vb, x2), vsb)));
                    vst1q_s32(pb.add(12), vaddq_s32(wb3, vshlq_s32(vmulq_s32(vb, x3), vsb)));
                    vst1q_s32(pb.add(16), vaddq_s32(wb4, vshlq_s32(vmulq_s32(vb, x4), vsb)));
                }
            }
            (pra, prb, prc)
        }
        #[cfg(not(target_arch = "aarch64"))]
        unsafe {
            let mut dota = 0i64;
            let mut dotb = 0i64;
            let mut dotc = 0i64;
            for i in 0..20usize {
                let x = inputs[i] as i64;
                dota += (*pa.add(i) as i64) * x;
                dotb += (*pb.add(i) as i64) * x;
                dotc += (*pc.add(i) as i64) * x;
            }
            let pra = squash_at(squash, (dota >> 16) as i32);
            let prb = squash_at(squash, (dotb >> 16) as i32);
            let prc = squash_at(squash, (dotc >> 16) as i32);
            let target = bit as i32 * 4096;
            let ea = target - pra;
            let eb = target - prb;
            let ec = target - prc;
            for i in 0..20usize {
                let x = inputs[i];
                *pa.add(i) += (ea * x) >> 11;
                *pb.add(i) += ((eb * x) + (1 << (sb - 1))) >> sb;
                *pc.add(i) += ((ec * x) + (1 << 11)) >> 12;
            }
            (pra, prb, prc)
        }
    }

    /// Fused width-24 prediction and floor-shift update for the generic
    /// AArch64 large path. Loads each active weight row and the shared input
    /// vector once with paired LDP/STP moves, computes the three gate dots,
    /// and applies the exact floor-shift updates used by the split
    /// predict_three_n24_cached_a + update_three_n24_large_shift_cached_a path.
    #[cfg(target_arch = "aarch64")]
    #[inline(always)]
    pub fn predict_update_three_n24_floor_cached_a(
        a: &mut Self,
        b: &mut Self,
        c: &mut Self,
        pa: &mut [std::arch::aarch64::int32x4_t; 5],
        pb: *mut i32,
        pc: *mut i32,
        inputs: &[i32],
        bit: u32,
        sb: u32,
        squash: &'static [i16; 4096],
    ) -> (i32, i32, i32) {
        unsafe {
            use std::arch::aarch64::*;
            let xp = inputs.as_ptr();
            let (x0, x1) = load_pair_s32(xp);
            let (x2, x3) = load_pair_s32_32(xp);
            let x4 = vld1q_s32(xp.add(16));
            let (wb0, wb1) = load_pair_s32(pb);
            let (wb2, wb3) = load_pair_s32_32(pb);
            let wb4 = vld1q_s32(pb.add(16));
            let (wc0, wc1) = load_pair_s32(pc);
            let (wc2, wc3) = load_pair_s32_32(pc);
            let wc4 = vld1q_s32(pc.add(16));
            let wa0 = pa[0];
            let wa1 = pa[1];
            let wa2 = pa[2];
            let wa3 = pa[3];
            let wa4 = pa[4];
            let da = gate_dot5(x0, x1, x2, x3, x4, wa0, wa1, wa2, wa3, wa4);
            let db = gate_dot5(x0, x1, x2, x3, x4, wb0, wb1, wb2, wb3, wb4);
            let dc = gate_dot5(x0, x1, x2, x3, x4, wc0, wc1, wc2, wc3, wc4);
            let dota = vgetq_lane_s64::<0>(da) + vgetq_lane_s64::<1>(da);
            let dotb = vgetq_lane_s64::<0>(db) + vgetq_lane_s64::<1>(db);
            let dotc = vgetq_lane_s64::<0>(dc) + vgetq_lane_s64::<1>(dc);
            let pra = squash_at(squash, (dota >> 16) as i32);
            let prb = squash_at(squash, (dotb >> 16) as i32);
            let prc = squash_at(squash, (dotc >> 16) as i32);
            a.pr = pra;
            b.pr = prb;
            c.pr = prc;
            let target = bit as i32 * 4096;
            let va = vdupq_n_s32(target - pra);
            let vb = vdupq_n_s32(target - prb);
            let vc = vdupq_n_s32(target - prc);
            let na0 = vsraq_n_s32::<11>(wa0, vmulq_s32(va, x0));
            let na1 = vsraq_n_s32::<11>(wa1, vmulq_s32(va, x1));
            let na2 = vsraq_n_s32::<11>(wa2, vmulq_s32(va, x2));
            let na3 = vsraq_n_s32::<11>(wa3, vmulq_s32(va, x3));
            let na4 = vsraq_n_s32::<11>(wa4, vmulq_s32(va, x4));
            let nc0 = vsraq_n_s32::<12>(wc0, vmulq_s32(vc, x0));
            let nc1 = vsraq_n_s32::<12>(wc1, vmulq_s32(vc, x1));
            let nc2 = vsraq_n_s32::<12>(wc2, vmulq_s32(vc, x2));
            let nc3 = vsraq_n_s32::<12>(wc3, vmulq_s32(vc, x3));
            let nc4 = vsraq_n_s32::<12>(wc4, vmulq_s32(vc, x4));
            pa[0] = na0;
            pa[1] = na1;
            pa[2] = na2;
            pa[3] = na3;
            pa[4] = na4;
            store_pair_s32(pc, nc0, nc1);
            store_pair_s32_32(pc, nc2, nc3);
            vst1q_s32(pc.add(16), nc4);
            match sb {
                11 => {
                    let n0 = vsraq_n_s32::<11>(wb0, vmulq_s32(vb, x0));
                    let n1 = vsraq_n_s32::<11>(wb1, vmulq_s32(vb, x1));
                    let n2 = vsraq_n_s32::<11>(wb2, vmulq_s32(vb, x2));
                    let n3 = vsraq_n_s32::<11>(wb3, vmulq_s32(vb, x3));
                    let n4 = vsraq_n_s32::<11>(wb4, vmulq_s32(vb, x4));
                    store_pair_s32(pb, n0, n1);
                    store_pair_s32_32(pb, n2, n3);
                    vst1q_s32(pb.add(16), n4);
                }
                12 => {
                    let n0 = vsraq_n_s32::<12>(wb0, vmulq_s32(vb, x0));
                    let n1 = vsraq_n_s32::<12>(wb1, vmulq_s32(vb, x1));
                    let n2 = vsraq_n_s32::<12>(wb2, vmulq_s32(vb, x2));
                    let n3 = vsraq_n_s32::<12>(wb3, vmulq_s32(vb, x3));
                    let n4 = vsraq_n_s32::<12>(wb4, vmulq_s32(vb, x4));
                    store_pair_s32(pb, n0, n1);
                    store_pair_s32_32(pb, n2, n3);
                    vst1q_s32(pb.add(16), n4);
                }
                13 => {
                    let n0 = vsraq_n_s32::<13>(wb0, vmulq_s32(vb, x0));
                    let n1 = vsraq_n_s32::<13>(wb1, vmulq_s32(vb, x1));
                    let n2 = vsraq_n_s32::<13>(wb2, vmulq_s32(vb, x2));
                    let n3 = vsraq_n_s32::<13>(wb3, vmulq_s32(vb, x3));
                    let n4 = vsraq_n_s32::<13>(wb4, vmulq_s32(vb, x4));
                    store_pair_s32(pb, n0, n1);
                    store_pair_s32_32(pb, n2, n3);
                    vst1q_s32(pb.add(16), n4);
                }
                _ => {
                    let vsb = vdupq_n_s32(-(sb as i32));
                    let n0 = vaddq_s32(wb0, vshlq_s32(vmulq_s32(vb, x0), vsb));
                    let n1 = vaddq_s32(wb1, vshlq_s32(vmulq_s32(vb, x1), vsb));
                    let n2 = vaddq_s32(wb2, vshlq_s32(vmulq_s32(vb, x2), vsb));
                    let n3 = vaddq_s32(wb3, vshlq_s32(vmulq_s32(vb, x3), vsb));
                    let n4 = vaddq_s32(wb4, vshlq_s32(vmulq_s32(vb, x4), vsb));
                    store_pair_s32(pb, n0, n1);
                    store_pair_s32_32(pb, n2, n3);
                    vst1q_s32(pb.add(16), n4);
                }
            }
            (pra, prb, prc)
        }
    }

    /// Fused width-24 prediction/update with the first row cached locally.
    #[cfg(target_arch = "aarch64")]
    #[inline(always)]
    pub fn predict_update_three_n24_cached_a(
        pa: &mut [std::arch::aarch64::int32x4_t; 5],
        pb: *mut i32,
        pc: *mut i32,
        inputs: &[i32],
        bit: u32,
        sb: u32,
        squash: &'static [i16; 4096],
    ) -> (i32, i32, i32) {
        unsafe {
            use std::arch::aarch64::*;
            let xp = inputs.as_ptr();
            let (x0, x1) = load_pair_s32(xp);
            let (x2, x3) = load_pair_s32_32(xp);
            let x4 = vld1q_s32(xp.add(16));
            let (wb0, wb1) = load_pair_s32(pb);
            let (wb2, wb3) = load_pair_s32_32(pb);
            let wb4 = vld1q_s32(pb.add(16));
            let (wc0, wc1) = load_pair_s32(pc);
            let (wc2, wc3) = load_pair_s32_32(pc);
            let wc4 = vld1q_s32(pc.add(16));
            let wa0 = pa[0];
            let wa1 = pa[1];
            let wa2 = pa[2];
            let wa3 = pa[3];
            let wa4 = pa[4];
            let x0lo = vget_low_s32(x0);
            let mut da = vmull_s32(vget_low_s32(wa0), x0lo);
            let mut db = vmull_s32(vget_low_s32(wb0), x0lo);
            let mut dc = vmull_s32(vget_low_s32(wc0), x0lo);
            da = vmlal_high_s32(da, wa0, x0);
            db = vmlal_high_s32(db, wb0, x0);
            dc = vmlal_high_s32(dc, wc0, x0);
            let x1lo = vget_low_s32(x1);
            da = vmlal_s32(da, vget_low_s32(wa1), x1lo);
            da = vmlal_high_s32(da, wa1, x1);
            db = vmlal_s32(db, vget_low_s32(wb1), x1lo);
            db = vmlal_high_s32(db, wb1, x1);
            dc = vmlal_s32(dc, vget_low_s32(wc1), x1lo);
            dc = vmlal_high_s32(dc, wc1, x1);
            let x2lo = vget_low_s32(x2);
            da = vmlal_s32(da, vget_low_s32(wa2), x2lo);
            da = vmlal_high_s32(da, wa2, x2);
            db = vmlal_s32(db, vget_low_s32(wb2), x2lo);
            db = vmlal_high_s32(db, wb2, x2);
            dc = vmlal_s32(dc, vget_low_s32(wc2), x2lo);
            dc = vmlal_high_s32(dc, wc2, x2);
            let x3lo = vget_low_s32(x3);
            da = vmlal_s32(da, vget_low_s32(wa3), x3lo);
            da = vmlal_high_s32(da, wa3, x3);
            db = vmlal_s32(db, vget_low_s32(wb3), x3lo);
            db = vmlal_high_s32(db, wb3, x3);
            dc = vmlal_s32(dc, vget_low_s32(wc3), x3lo);
            dc = vmlal_high_s32(dc, wc3, x3);
            let x4lo = vget_low_s32(x4);
            da = vmlal_s32(da, vget_low_s32(wa4), x4lo);
            da = vmlal_high_s32(da, wa4, x4);
            db = vmlal_s32(db, vget_low_s32(wb4), x4lo);
            db = vmlal_high_s32(db, wb4, x4);
            dc = vmlal_s32(dc, vget_low_s32(wc4), x4lo);
            dc = vmlal_high_s32(dc, wc4, x4);
            let sums_ab = vpaddq_s64(da, db);
            let sums_cc = pair_sum_dup_s64(dc);
            let shifted = vcombine_s32(
                vshrn_n_s64::<16>(sums_ab),
                vshrn_n_s64::<16>(sums_cc),
            );
            let clamped = vshrq_n_s32::<20>(vqshlq_n_s32::<20>(shifted));
            let xa = vgetq_lane_s32::<0>(clamped);
            let xb = vgetq_lane_s32::<1>(clamped);
            let xc = vgetq_lane_s32::<2>(clamped);
            let sp = squash.as_ptr().add(2048);
            let pra = *sp.offset(xa as isize) as i32;
            let prb = *sp.offset(xb as isize) as i32;
            let prc = *sp.offset(xc as isize) as i32;
            let target = bit as i32 * 4096;
            let va = vdupq_n_s32(target - pra);
            let vb = vdupq_n_s32(target - prb);
            let vc = vdupq_n_s32(target - prc);
            let na0 = vsraq_n_s32::<11>(wa0, vmulq_s32(va, x0));
            let na1 = vsraq_n_s32::<11>(wa1, vmulq_s32(va, x1));
            let na2 = vsraq_n_s32::<11>(wa2, vmulq_s32(va, x2));
            let na3 = vsraq_n_s32::<11>(wa3, vmulq_s32(va, x3));
            let na4 = vsraq_n_s32::<11>(wa4, vmulq_s32(va, x4));
            let nc0 = vrsraq_n_s32::<12>(wc0, vmulq_s32(vc, x0));
            let nc1 = vrsraq_n_s32::<12>(wc1, vmulq_s32(vc, x1));
            let nc2 = vrsraq_n_s32::<12>(wc2, vmulq_s32(vc, x2));
            let nc3 = vrsraq_n_s32::<12>(wc3, vmulq_s32(vc, x3));
            let nc4 = vrsraq_n_s32::<12>(wc4, vmulq_s32(vc, x4));
            pa[0] = na0;
            pa[1] = na1;
            pa[2] = na2;
            pa[3] = na3;
            pa[4] = na4;
            store_pair_s32(pc, nc0, nc1);
            store_pair_s32_32(pc, nc2, nc3);
            vst1q_s32(pc.add(16), nc4);
            match sb {
                10 => {
                    let n0 = vrsraq_n_s32::<10>(wb0, vmulq_s32(vb, x0));
                    let n1 = vrsraq_n_s32::<10>(wb1, vmulq_s32(vb, x1));
                    let n2 = vrsraq_n_s32::<10>(wb2, vmulq_s32(vb, x2));
                    let n3 = vrsraq_n_s32::<10>(wb3, vmulq_s32(vb, x3));
                    let n4 = vrsraq_n_s32::<10>(wb4, vmulq_s32(vb, x4));
                    store_pair_s32(pb, n0, n1);
                    store_pair_s32_32(pb, n2, n3);
                    vst1q_s32(pb.add(16), n4);
                }
                11 => {
                    let n0 = vrsraq_n_s32::<11>(wb0, vmulq_s32(vb, x0));
                    let n1 = vrsraq_n_s32::<11>(wb1, vmulq_s32(vb, x1));
                    let n2 = vrsraq_n_s32::<11>(wb2, vmulq_s32(vb, x2));
                    let n3 = vrsraq_n_s32::<11>(wb3, vmulq_s32(vb, x3));
                    let n4 = vrsraq_n_s32::<11>(wb4, vmulq_s32(vb, x4));
                    store_pair_s32(pb, n0, n1);
                    store_pair_s32_32(pb, n2, n3);
                    vst1q_s32(pb.add(16), n4);
                }
                12 => {
                    let n0 = vrsraq_n_s32::<12>(wb0, vmulq_s32(vb, x0));
                    let n1 = vrsraq_n_s32::<12>(wb1, vmulq_s32(vb, x1));
                    let n2 = vrsraq_n_s32::<12>(wb2, vmulq_s32(vb, x2));
                    let n3 = vrsraq_n_s32::<12>(wb3, vmulq_s32(vb, x3));
                    let n4 = vrsraq_n_s32::<12>(wb4, vmulq_s32(vb, x4));
                    store_pair_s32(pb, n0, n1);
                    store_pair_s32_32(pb, n2, n3);
                    vst1q_s32(pb.add(16), n4);
                }
                13 => {
                    let n0 = vrsraq_n_s32::<13>(wb0, vmulq_s32(vb, x0));
                    let n1 = vrsraq_n_s32::<13>(wb1, vmulq_s32(vb, x1));
                    let n2 = vrsraq_n_s32::<13>(wb2, vmulq_s32(vb, x2));
                    let n3 = vrsraq_n_s32::<13>(wb3, vmulq_s32(vb, x3));
                    let n4 = vrsraq_n_s32::<13>(wb4, vmulq_s32(vb, x4));
                    store_pair_s32(pb, n0, n1);
                    store_pair_s32_32(pb, n2, n3);
                    vst1q_s32(pb.add(16), n4);
                }
                _ => {
                    let sh = sb as i32;
                    let round = vdupq_n_s32(1 << (sh - 1));
                    let vsh = vdupq_n_s32(-sh);
                    macro_rules! upd_b {
                        ($w:expr, $x:expr) => {{
                            vaddq_s32($w, vshlq_s32(vaddq_s32(vmulq_s32(vb, $x), round), vsh))
                        }};
                    }
                    let n0 = upd_b!(wb0, x0);
                    let n1 = upd_b!(wb1, x1);
                    let n2 = upd_b!(wb2, x2);
                    let n3 = upd_b!(wb3, x3);
                    let n4 = upd_b!(wb4, x4);
                    store_pair_s32(pb, n0, n1);
                    store_pair_s32_32(pb, n2, n3);
                    vst1q_s32(pb.add(16), n4);
                }
            }
            (pra, prb, prc)
        }
    }

/// Unbounded fused update for three N-wide mixers. Mirrors the
    /// specialized width-20/22 paths without weight clamping.
    #[inline(always)]
    pub fn update_three_const_unbounded_shift<const N: usize>(
        a: &mut Self,
        b: &mut Self,
        c: &mut Self,
        bit: u32,
        inputs: &[i32],
        sa: u32,
        sb: u32,
        sc: u32,
    ) {
        let target = bit as i32 * 4096;
        let ea = target - a.pr;
        let eb = target - b.pr;
        let ec = target - c.pr;
        #[cfg(target_arch = "aarch64")]
        unsafe {
            use std::arch::aarch64::*;
            let xp = inputs.as_ptr();
            let pa = a.w.as_mut_ptr().add(a.sel * N);
            let pb = b.w.as_mut_ptr().add(b.sel * N);
            let pc = c.w.as_mut_ptr().add(c.sel * N);
            let va = vdupq_n_s32(ea << (13 - sa));
            let vb = vdupq_n_s32(eb << (13 - sb));
            let vc = vdupq_n_s32(ec << (13 - sc));
            let mut i = 0usize;
            while i + 4 <= N {
                let x = vld1q_s32(xp.add(i));
                let wa = vld1q_s32(pa.add(i));
                let wb = vld1q_s32(pb.add(i));
                let wc = vld1q_s32(pc.add(i));
                let na = vsraq_n_s32::<13>(wa, vmulq_s32(va, x));
                let nb = vsraq_n_s32::<13>(wb, vmulq_s32(vb, x));
                let nc = vsraq_n_s32::<13>(wc, vmulq_s32(vc, x));
                vst1q_s32(pa.add(i), na);
                vst1q_s32(pb.add(i), nb);
                vst1q_s32(pc.add(i), nc);
                i += 4;
            }
            while i < N {
                let x = *xp.add(i);
                let da = (ea * x) >> sa;
                let db = (eb * x) >> sb;
                let dc = (ec * x) >> sc;
                *pa.add(i) = *pa.add(i) + da;
                *pb.add(i) = *pb.add(i) + db;
                *pc.add(i) = *pc.add(i) + dc;
                i += 1;
            }
        }
        #[cfg(not(target_arch = "aarch64"))]
        {
            let pa = a.sel * N;
            let pb = b.sel * N;
            let pc = c.sel * N;
            for i in 0..N {
                let x = inputs[i];
                a.w[pa + i] += (ea * x) >> sa;
                b.w[pb + i] += (eb * x) >> sb;
                c.w[pc + i] += (ec * x) >> sc;
            }
        }
    }

    /// Unrolled mode-10 update for three width-20 mixers; shifts are 10..=13.
    #[inline(always)]
    pub fn update_three_n20_shift(
        a: &mut Self,
        b: &mut Self,
        c: &mut Self,
        bit: u32,
        inputs: &[i32],
        sa: u32,
        sb: u32,
        sc: u32,
    ) {
        debug_assert!(
            a.n == 20 && b.n == 20 && c.n == 20 && inputs.len() >= 20
                && (10..=13).contains(&sa)
                && (10..=13).contains(&sb)
                && (10..=13).contains(&sc)
        );
        let target = bit as i32 * 4096;
        let ea = target - a.pr;
        let eb = target - b.pr;
        let ec = target - c.pr;
        #[cfg(target_arch = "aarch64")]
        unsafe {
            use std::arch::aarch64::*;
            let vlo = vdupq_n_s32(-(1 << 22));
            let vhi = vdupq_n_s32(1 << 22);
            let xp = inputs.as_ptr();
            let pa = a.w.as_mut_ptr().add(a.sel * 20);
            let pb = b.w.as_mut_ptr().add(b.sel * 20);
            let pc = c.w.as_mut_ptr().add(c.sel * 20);
            let va = vdupq_n_s32(ea << (13 - sa));
            let vb = vdupq_n_s32(eb << (13 - sb));
            let vc = vdupq_n_s32(ec << (13 - sc));
            macro_rules! upd_step {
                ($i:expr) => {{
                    let x = vld1q_s32(xp.add($i));
                    let wa = vld1q_s32(pa.add($i));
                    let wb = vld1q_s32(pb.add($i));
                    let wc = vld1q_s32(pc.add($i));
                    let na = vsraq_n_s32::<13>(wa, vmulq_s32(va, x));
                    let nb = vsraq_n_s32::<13>(wb, vmulq_s32(vb, x));
                    let nc = vsraq_n_s32::<13>(wc, vmulq_s32(vc, x));
                    vst1q_s32(pa.add($i), na);
                    vst1q_s32(pb.add($i), nb);
                    vst1q_s32(pc.add($i), nc);
                }};
            }
            upd_step!(0);
            upd_step!(4);
            upd_step!(8);
            upd_step!(12);
            upd_step!(16);
        }
        #[cfg(not(target_arch = "aarch64"))]
        {
            let pa = a.sel * 20;
            let pb = b.sel * 20;
            let pc = c.sel * 20;
            for i in 0..20 {
                let x = inputs[i];
                a.w[pa + i] = (a.w[pa + i] + ((ea * x) >> sa)).clamp(-(1 << 22), 1 << 22);
                b.w[pb + i] = (b.w[pb + i] + ((eb * x) >> sb)).clamp(-(1 << 22), 1 << 22);
                c.w[pc + i] = (c.w[pc + i] + ((ec * x) >> sc)).clamp(-(1 << 22), 1 << 22);
            }
        }
    }

    #[inline(always)]
    pub fn predict_two_n16_raw(
        a: &mut Self,
        b: &mut Self,
        pa: *const i32,
        pb: *const i32,
        inputs: &[i32],
        squash: &'static [i16; 4096],
    ) -> (i32, i32) {
        #[cfg(target_arch = "aarch64")]
        unsafe {
            use std::arch::aarch64::*;
            let xp = inputs.as_ptr();
            let x0 = vld1q_s32(xp);
            let x0lo = vget_low_s32(x0);
            let wa0 = vld1q_s32(pa);
            let wb0 = vld1q_s32(pb);
            let mut va0 = vmull_s32(vget_low_s32(wa0), x0lo);
            let mut va1 = vmull_high_s32(wa0, x0);
            let mut vb0 = vmull_s32(vget_low_s32(wb0), x0lo);
            let mut vb1 = vmull_high_s32(wb0, x0);
            macro_rules! dot_step {
                ($i:expr) => {{
                    let x = vld1q_s32(xp.add($i));
                    let xlo = vget_low_s32(x);
                    let wa = vld1q_s32(pa.add($i));
                    let wb = vld1q_s32(pb.add($i));
                    va0 = vmlal_s32(va0, vget_low_s32(wa), xlo);
                    va1 = vmlal_high_s32(va1, wa, x);
                    vb0 = vmlal_s32(vb0, vget_low_s32(wb), xlo);
                    vb1 = vmlal_high_s32(vb1, wb, x);
                }};
            }
            dot_step!(4);
            let dota = vaddvq_s64(vaddq_s64(va0, va1));
            let dotb = vaddvq_s64(vaddq_s64(vb0, vb1));
            let pra = squash_at(squash, (dota >> 16) as i32);
            let prb = squash_at(squash, (dotb >> 16) as i32);
            a.pr = pra;
            b.pr = prb;
            (pra, prb)
        }
        #[cfg(not(target_arch = "aarch64"))]
        {
            (a.predict_with(inputs), b.predict_with(inputs))
        }
    }

    #[inline(always)]
    pub fn update_two_n16_shift_raw(
        pa: *mut i32,
        pb: *mut i32,
        pr_a: i32,
        pr_b: i32,
        bit: u32,
        inputs: &[i32],
        sa_exp: u32,
        sb_exp: u32,
    ) {
        let target = bit as i32 * 4096;
        let ea = target - pr_a;
        let eb = target - pr_b;
        #[cfg(target_arch = "aarch64")]
        unsafe {
            use std::arch::aarch64::*;
            let xp = inputs.as_ptr();
            let va = vdupq_n_s32(ea << sa_exp);
            let vb = vdupq_n_s32(eb << sb_exp);
            macro_rules! upd_step {
                ($i:expr) => {{
                    let x = vld1q_s32(xp.add($i));
                    let wa = vld1q_s32(pa.add($i));
                    let wb = vld1q_s32(pb.add($i));
                    let na = vsraq_n_s32::<13>(wa, vmulq_s32(va, x));
                    let nb = vsraq_n_s32::<13>(wb, vmulq_s32(vb, x));
                    vst1q_s32(pa.add($i), na);
                    vst1q_s32(pb.add($i), nb);
                }};
            }
            upd_step!(0);
            upd_step!(4);
        }
        #[cfg(not(target_arch = "aarch64"))]
        unsafe {
            for i in 0..8usize {
                let x = inputs[i];
                *pa.add(i) += (ea * x) >> (13 - sa_exp);
                *pb.add(i) += (eb * x) >> (13 - sb_exp);
            }
        }
    }

    /// Unrolled prediction of two width-16 mixers (small-image fast path).
    #[inline(always)]
    pub fn predict_two_n16(a: &mut Self, b: &mut Self, inputs: &[i32], squash: &'static [i16; 4096]) -> (i32, i32) {
        debug_assert!(a.n == 16 && b.n == 16 && inputs.len() >= 16);
        #[cfg(target_arch = "aarch64")]
        unsafe {
            use std::arch::aarch64::*;
            let xp = inputs.as_ptr();
            let pa = a.w.as_ptr().add(a.sel * 16);
            let pb = b.w.as_ptr().add(b.sel * 16);
            let x0 = vld1q_s32(xp);
            let x0lo = vget_low_s32(x0);
            let wa0 = vld1q_s32(pa);
            let wb0 = vld1q_s32(pb);
            let mut va0 = vmull_s32(vget_low_s32(wa0), x0lo);
            let mut va1 = vmull_high_s32(wa0, x0);
            let mut vb0 = vmull_s32(vget_low_s32(wb0), x0lo);
            let mut vb1 = vmull_high_s32(wb0, x0);
            macro_rules! dot_step {
                ($i:expr) => {{
                    let x = vld1q_s32(xp.add($i));
                    let xlo = vget_low_s32(x);
                    let wa = vld1q_s32(pa.add($i));
                    let wb = vld1q_s32(pb.add($i));
                    va0 = vmlal_s32(va0, vget_low_s32(wa), xlo);
                    va1 = vmlal_high_s32(va1, wa, x);
                    vb0 = vmlal_s32(vb0, vget_low_s32(wb), xlo);
                    vb1 = vmlal_high_s32(vb1, wb, x);
                }};
            }
            dot_step!(4);
            dot_step!(8);
            dot_step!(12);
            let dota = vaddvq_s64(vaddq_s64(va0, va1));
            let dotb = vaddvq_s64(vaddq_s64(vb0, vb1));
            let pra = squash_at(squash, (dota >> 16) as i32);
            let prb = squash_at(squash, (dotb >> 16) as i32);
            a.pr = pra;
            b.pr = prb;
            (pra, prb)
        }
        #[cfg(not(target_arch = "aarch64"))]
        {
            (a.predict_with(inputs), b.predict_with(inputs))
        }
    }

    /// Unrolled update of two width-16 mixers (small-image fast path).
    #[inline(always)]
    pub fn update_two_n16_shift(
        a: &mut Self,
        b: &mut Self,
        bit: u32,
        inputs: &[i32],
        sa: u32,
        sb: u32,
    ) {
        debug_assert!(
            a.n == 16 && b.n == 16 && inputs.len() >= 16
                && (10..=13).contains(&sa)
                && (10..=13).contains(&sb)
        );
        let target = bit as i32 * 4096;
        let ea = target - a.pr;
        let eb = target - b.pr;
        #[cfg(target_arch = "aarch64")]
        unsafe {
            use std::arch::aarch64::*;
            let xp = inputs.as_ptr();
            let pa = a.w.as_mut_ptr().add(a.sel * 16);
            let pb = b.w.as_mut_ptr().add(b.sel * 16);
            let va = vdupq_n_s32(ea << (13 - sa));
            let vb = vdupq_n_s32(eb << (13 - sb));
            macro_rules! upd_step {
                ($i:expr) => {{
                    let x = vld1q_s32(xp.add($i));
                    let wa = vld1q_s32(pa.add($i));
                    let wb = vld1q_s32(pb.add($i));
                    let na = vsraq_n_s32::<13>(wa, vmulq_s32(va, x));
                    let nb = vsraq_n_s32::<13>(wb, vmulq_s32(vb, x));
                    vst1q_s32(pa.add($i), na);
                    vst1q_s32(pb.add($i), nb);
                }};
            }
            upd_step!(0);
            upd_step!(4);
            upd_step!(8);
            upd_step!(12);
        }
        #[cfg(not(target_arch = "aarch64"))]
        {
            let pa = a.sel * 16;
            let pb = b.sel * 16;
            for i in 0..16 {
                let x = inputs[i];
                a.w[pa + i] += (ea * x) >> sa;
                b.w[pb + i] += (eb * x) >> sb;
            }
        }
    }

    /// Unrolled prediction of two width-18 mixers (small-image fast path).
    #[inline(always)]
    pub fn predict_two_n18(a: &mut Self, b: &mut Self, inputs: &[i32]) -> (i32, i32) {
        debug_assert!(a.n == 18 && b.n == 18 && inputs.len() >= 18);
        #[cfg(target_arch = "aarch64")]
        unsafe {
            use std::arch::aarch64::*;
            let xp = inputs.as_ptr();
            let pa = a.w.as_ptr().add(a.sel * 18);
            let pb = b.w.as_ptr().add(b.sel * 18);
            let mut alo = vdupq_n_s64(0);
            let mut ahi = vdupq_n_s64(0);
            let mut blo = vdupq_n_s64(0);
            let mut bhi = vdupq_n_s64(0);
            macro_rules! dot_step {
                ($i:expr) => {{
                    let x = vld1q_s32(xp.add($i));
                    let xlo = vget_low_s32(x);
                    let wa = vld1q_s32(pa.add($i));
                    let wb = vld1q_s32(pb.add($i));
                    alo = vmlal_s32(alo, vget_low_s32(wa), xlo);
                    ahi = vmlal_high_s32(ahi, wa, x);
                    blo = vmlal_s32(blo, vget_low_s32(wb), xlo);
                    bhi = vmlal_high_s32(bhi, wb, x);
                }};
            }
            dot_step!(0);
            dot_step!(4);
            dot_step!(8);
            dot_step!(12);
            let da = vaddq_s64(alo, ahi);
            let db = vaddq_s64(blo, bhi);
            let x16 = *xp.add(16) as i64;
            let x17 = *xp.add(17) as i64;
            let dota = vgetq_lane_s64::<0>(da) + vgetq_lane_s64::<1>(da)
                + *pa.add(16) as i64 * x16 + *pa.add(17) as i64 * x17;
            let dotb = vgetq_lane_s64::<0>(db) + vgetq_lane_s64::<1>(db)
                + *pb.add(16) as i64 * x16 + *pb.add(17) as i64 * x17;
            let pra = a.squash_logit((dota >> 16) as i32);
            let prb = b.squash_logit((dotb >> 16) as i32);
            a.pr = pra;
            b.pr = prb;
            (pra, prb)
        }
        #[cfg(not(target_arch = "aarch64"))]
        {
            (a.predict_with(inputs), b.predict_with(inputs))
        }
    }

    /// Unrolled update of two width-20 mixers (small-image fast path).
    #[inline(always)]
    pub fn update_two_n20_shift(
        a: &mut Self,
        b: &mut Self,
        bit: u32,
        inputs: &[i32],
        sa: u32,
        sb: u32,
    ) {
        debug_assert!(
            a.n == 20 && b.n == 20 && inputs.len() >= 20
                && (10..=13).contains(&sa)
                && (10..=13).contains(&sb)
        );
        let target = bit as i32 * 4096;
        let ea = target - a.pr;
        let eb = target - b.pr;
        #[cfg(target_arch = "aarch64")]
        unsafe {
            use std::arch::aarch64::*;
            let xp = inputs.as_ptr();
            let pa = a.w.as_mut_ptr().add(a.sel * 20);
            let pb = b.w.as_mut_ptr().add(b.sel * 20);
            let va = vdupq_n_s32(ea << (13 - sa));
            let vb = vdupq_n_s32(eb << (13 - sb));
            macro_rules! upd_step {
                ($i:expr) => {{
                    let x = vld1q_s32(xp.add($i));
                    let wa = vld1q_s32(pa.add($i));
                    let wb = vld1q_s32(pb.add($i));
                    let na = vsraq_n_s32::<13>(wa, vmulq_s32(va, x));
                    let nb = vsraq_n_s32::<13>(wb, vmulq_s32(vb, x));
                    vst1q_s32(pa.add($i), na);
                    vst1q_s32(pb.add($i), nb);
                }};
            }
            upd_step!(0);
            upd_step!(4);
            upd_step!(8);
            upd_step!(12);
            upd_step!(16);
        }
        #[cfg(not(target_arch = "aarch64"))]
        {
            let pa = a.sel * 20;
            let pb = b.sel * 20;
            for i in 0..20 {
                let x = inputs[i];
                a.w[pa + i] = (a.w[pa + i] + ((ea * x) >> sa)).clamp(-(1 << 22), 1 << 22);
                b.w[pb + i] = (b.w[pb + i] + ((eb * x) >> sb)).clamp(-(1 << 22), 1 << 22);
            }
        }
    }

    /// Unrolled update of two width-18 mixers (small-image fast path).
    #[inline(always)]
    pub fn update_two_n18_shift(
        a: &mut Self,
        b: &mut Self,
        bit: u32,
        inputs: &[i32],
        sa: u32,
        sb: u32,
    ) {
        debug_assert!(
            a.n == 18 && b.n == 18 && inputs.len() >= 18
                && (10..=13).contains(&sa)
                && (10..=13).contains(&sb)
        );
        let target = bit as i32 * 4096;
        let ea = target - a.pr;
        let eb = target - b.pr;
        #[cfg(target_arch = "aarch64")]
        unsafe {
            use std::arch::aarch64::*;
            let xp = inputs.as_ptr();
            let pa = a.w.as_mut_ptr().add(a.sel * 18);
            let pb = b.w.as_mut_ptr().add(b.sel * 18);
            let va = vdupq_n_s32(ea << (13 - sa));
            let vb = vdupq_n_s32(eb << (13 - sb));
            macro_rules! upd_step {
                ($i:expr) => {{
                    let x = vld1q_s32(xp.add($i));
                    let wa = vld1q_s32(pa.add($i));
                    let wb = vld1q_s32(pb.add($i));
                    let na = vsraq_n_s32::<13>(wa, vmulq_s32(va, x));
                    let nb = vsraq_n_s32::<13>(wb, vmulq_s32(vb, x));
                    vst1q_s32(pa.add($i), na);
                    vst1q_s32(pb.add($i), nb);
                }};
            }
            upd_step!(0);
            upd_step!(4);
            upd_step!(8);
            upd_step!(12);
            let x16 = *xp.add(16);
            let x17 = *xp.add(17);
            *pa.add(16) += (ea * x16) >> sa;
            *pa.add(17) += (ea * x17) >> sa;
            *pb.add(16) += (eb * x16) >> sb;
            *pb.add(17) += (eb * x17) >> sb;
        }
        #[cfg(not(target_arch = "aarch64"))]
        {
            let pa = a.sel * 18;
            let pb = b.sel * 18;
            for i in 0..18 {
                let x = inputs[i];
                a.w[pa + i] = (a.w[pa + i] + ((ea * x) >> sa)).clamp(-(1 << 22), 1 << 22);
                b.w[pb + i] = (b.w[pb + i] + ((eb * x) >> sb)).clamp(-(1 << 22), 1 << 22);
            }
        }
    }

    /// Fused update of three same-width mixers (width multiple of four) with
    /// independent per-mixer learning-rate shifts.
    #[inline(always)]
    pub fn update_three_const_shift<const N: usize>(
        a: &mut Self,
        b: &mut Self,
        c: &mut Self,
        bit: u32,
        inputs: &[i32],
        sa: u32,
        sb: u32,
        sc: u32,
    ) {
        let n = N;
        debug_assert!(a.n == N && b.n == N && c.n == N && inputs.len() >= N);
        let target = bit as i32 * 4096;
        let ea = target - a.pr;
        let eb = target - b.pr;
        let ec = target - c.pr;
        #[cfg(target_arch = "aarch64")]
        unsafe {
            use std::arch::aarch64::*;
            let vlo = vdupq_n_s32(-(1 << 22));
            let vhi = vdupq_n_s32(1 << 22);
            let xp = inputs.as_ptr();
            let pa = a.w.as_mut_ptr().add(a.sel * N);
            let pb = b.w.as_mut_ptr().add(b.sel * N);
            let pc = c.w.as_mut_ptr().add(c.sel * N);
            if (10..=12).contains(&sa)
                && (10..=12).contains(&sb)
                && (10..=12).contains(&sc)
            {
                let va = vdupq_n_s32(ea << (12 - sa));
                let vb = vdupq_n_s32(eb << (12 - sb));
                let vc = vdupq_n_s32(ec << (12 - sc));
                let mut i = 0usize;
                while i + 4 <= N {
                    let x = vld1q_s32(xp.add(i));
                    let wa = vld1q_s32(pa.add(i));
                    let wb = vld1q_s32(pb.add(i));
                    let wc = vld1q_s32(pc.add(i));
                    let na = vsraq_n_s32::<12>(wa, vmulq_s32(va, x));
                    let nb = vsraq_n_s32::<12>(wb, vmulq_s32(vb, x));
                    let nc = vsraq_n_s32::<12>(wc, vmulq_s32(vc, x));
                    vst1q_s32(pa.add(i), vminq_s32(vmaxq_s32(na, vlo), vhi));
                    vst1q_s32(pb.add(i), vminq_s32(vmaxq_s32(nb, vlo), vhi));
                    vst1q_s32(pc.add(i), vminq_s32(vmaxq_s32(nc, vlo), vhi));
                    i += 4;
                }
                while i < N {
                    let x = *xp.add(i);
                    *pa.add(i) = (*pa.add(i) + ((ea * x) >> sa)).clamp(-(1 << 22), 1 << 22);
                    *pb.add(i) = (*pb.add(i) + ((eb * x) >> sb)).clamp(-(1 << 22), 1 << 22);
                    *pc.add(i) = (*pc.add(i) + ((ec * x) >> sc)).clamp(-(1 << 22), 1 << 22);
                    i += 1;
                }
            } else {
                let va = vdupq_n_s32(ea);
                let vb = vdupq_n_s32(eb);
                let vc = vdupq_n_s32(ec);
                let vsa = vdupq_n_s32(-(sa as i32));
                let vsb = vdupq_n_s32(-(sb as i32));
                let vsc = vdupq_n_s32(-(sc as i32));
                let mut i = 0usize;
                while i + 4 <= N {
                    let x = vld1q_s32(xp.add(i));
                    let wa = vld1q_s32(pa.add(i));
                    let wb = vld1q_s32(pb.add(i));
                    let wc = vld1q_s32(pc.add(i));
                    let da = vshlq_s32(vmulq_s32(va, x), vsa);
                    let db = vshlq_s32(vmulq_s32(vb, x), vsb);
                    let dc = vshlq_s32(vmulq_s32(vc, x), vsc);
                    vst1q_s32(pa.add(i), vminq_s32(vmaxq_s32(vaddq_s32(wa, da), vlo), vhi));
                    vst1q_s32(pb.add(i), vminq_s32(vmaxq_s32(vaddq_s32(wb, db), vlo), vhi));
                    vst1q_s32(pc.add(i), vminq_s32(vmaxq_s32(vaddq_s32(wc, dc), vlo), vhi));
                    i += 4;
                }
                while i < N {
                    let x = *xp.add(i);
                    let da = (ea * x) >> sa;
                    let db = (eb * x) >> sb;
                    let dc = (ec * x) >> sc;
                    *pa.add(i) = (*pa.add(i) + da).clamp(-(1 << 22), 1 << 22);
                    *pb.add(i) = (*pb.add(i) + db).clamp(-(1 << 22), 1 << 22);
                    *pc.add(i) = (*pc.add(i) + dc).clamp(-(1 << 22), 1 << 22);
                    i += 1;
                }
            }
        }
        #[cfg(not(target_arch = "aarch64"))]
        {
            let pa = a.sel * n;
            let pb = b.sel * n;
            let pc = c.sel * n;
            for i in 0..n {
                let x = inputs[i];
                let da = (ea * x) >> sa;
                let db = (eb * x) >> sb;
                let dc = (ec * x) >> sc;
                a.w[pa + i] = (a.w[pa + i] + da).clamp(-(1 << 22), 1 << 22);
                b.w[pb + i] = (b.w[pb + i] + db).clamp(-(1 << 22), 1 << 22);
                c.w[pc + i] = (c.w[pc + i] + dc).clamp(-(1 << 22), 1 << 22);
            }
        }
    }

    /// Fused update of three same-width mixers for any runtime width and
    /// independent per-mixer shifts. Exact scalar-equivalent arithmetic.
    #[inline(always)]
    pub fn update_three_arbitrary_shift(
        a: &mut Self,
        b: &mut Self,
        c: &mut Self,
        bit: u32,
        inputs: &[i32],
        sa: u32,
        sb: u32,
        sc: u32,
    ) {
        let n = a.n;
        debug_assert!(b.n == n && c.n == n && inputs.len() >= n && n > 0);
        let target = bit as i32 * 4096;
        let ea = target - a.pr;
        let eb = target - b.pr;
        let ec = target - c.pr;
        #[cfg(target_arch = "aarch64")]
        unsafe {
            use std::arch::aarch64::*;
            let vlo = vdupq_n_s32(-(1 << 22));
            let vhi = vdupq_n_s32(1 << 22);
            let xp = inputs.as_ptr();
            let pa = a.w.as_mut_ptr().add(a.sel * n);
            let pb = b.w.as_mut_ptr().add(b.sel * n);
            let pc = c.w.as_mut_ptr().add(c.sel * n);
            if (10..=12).contains(&sa)
                && (10..=12).contains(&sb)
                && (10..=12).contains(&sc)
            {
                let va = vdupq_n_s32(ea << (12 - sa));
                let vb = vdupq_n_s32(eb << (12 - sb));
                let vc = vdupq_n_s32(ec << (12 - sc));
                let mut i = 0usize;
                while i + 4 <= n {
                    let x = vld1q_s32(xp.add(i));
                    let wa = vld1q_s32(pa.add(i));
                    let wb = vld1q_s32(pb.add(i));
                    let wc = vld1q_s32(pc.add(i));
                    let na = vsraq_n_s32::<12>(wa, vmulq_s32(va, x));
                    let nb = vsraq_n_s32::<12>(wb, vmulq_s32(vb, x));
                    let nc = vsraq_n_s32::<12>(wc, vmulq_s32(vc, x));
                    vst1q_s32(pa.add(i), vminq_s32(vmaxq_s32(na, vlo), vhi));
                    vst1q_s32(pb.add(i), vminq_s32(vmaxq_s32(nb, vlo), vhi));
                    vst1q_s32(pc.add(i), vminq_s32(vmaxq_s32(nc, vlo), vhi));
                    i += 4;
                }
                while i < n {
                    let x = *xp.add(i);
                    *pa.add(i) =
                        (*pa.add(i) + ((ea * x) >> sa)).clamp(-(1 << 22), 1 << 22);
                    *pb.add(i) =
                        (*pb.add(i) + ((eb * x) >> sb)).clamp(-(1 << 22), 1 << 22);
                    *pc.add(i) =
                        (*pc.add(i) + ((ec * x) >> sc)).clamp(-(1 << 22), 1 << 22);
                    i += 1;
                }
            } else {
                let va = vdupq_n_s32(ea);
                let vb = vdupq_n_s32(eb);
                let vc = vdupq_n_s32(ec);
                let vsa = vdupq_n_s32(-(sa as i32));
                let vsb = vdupq_n_s32(-(sb as i32));
                let vsc = vdupq_n_s32(-(sc as i32));
                let mut i = 0usize;
                while i + 4 <= n {
                    let x = vld1q_s32(xp.add(i));
                    let wa = vld1q_s32(pa.add(i));
                    let wb = vld1q_s32(pb.add(i));
                    let wc = vld1q_s32(pc.add(i));
                    let da = vshlq_s32(vmulq_s32(va, x), vsa);
                    let db = vshlq_s32(vmulq_s32(vb, x), vsb);
                    let dc = vshlq_s32(vmulq_s32(vc, x), vsc);
                    vst1q_s32(pa.add(i), vminq_s32(vmaxq_s32(vaddq_s32(wa, da), vlo), vhi));
                    vst1q_s32(pb.add(i), vminq_s32(vmaxq_s32(vaddq_s32(wb, db), vlo), vhi));
                    vst1q_s32(pc.add(i), vminq_s32(vmaxq_s32(vaddq_s32(wc, dc), vlo), vhi));
                    i += 4;
                }
                while i < n {
                    let x = *xp.add(i);
                    let da = (ea * x) >> sa;
                    let db = (eb * x) >> sb;
                    let dc = (ec * x) >> sc;
                    *pa.add(i) = (*pa.add(i) + da).clamp(-(1 << 22), 1 << 22);
                    *pb.add(i) = (*pb.add(i) + db).clamp(-(1 << 22), 1 << 22);
                    *pc.add(i) = (*pc.add(i) + dc).clamp(-(1 << 22), 1 << 22);
                    i += 1;
                }
            }
        }
        #[cfg(not(target_arch = "aarch64"))]
        {
            let pa = a.sel * n;
            let pb = b.sel * n;
            let pc = c.sel * n;
            for i in 0..n {
                let x = inputs[i];
                a.w[pa + i] = (a.w[pa + i] + ((ea * x) >> sa)).clamp(-(1 << 22), 1 << 22);
                b.w[pb + i] = (b.w[pb + i] + ((eb * x) >> sb)).clamp(-(1 << 22), 1 << 22);
                c.w[pc + i] = (c.w[pc + i] + ((ec * x) >> sc)).clamp(-(1 << 22), 1 << 22);
            }
        }
    }

    /// Fused update of three same-width mixers with the mixer's own LR shift.
    #[inline(always)]
    pub fn update_three_arbitrary(
        a: &mut Self,
        b: &mut Self,
        c: &mut Self,
        bit: u32,
        inputs: &[i32],
        n: usize,
    ) {
        debug_assert!(a.n == n && b.n == n && c.n == n && inputs.len() >= n);
        let sa = a.lr_shift;
        let sb = b.lr_shift;
        let sc = c.lr_shift;
        let target = bit as i32 * 4096;
        let ea = target - a.pr;
        let eb = target - b.pr;
        let ec = target - c.pr;
        #[cfg(target_arch = "aarch64")]
        unsafe {
            use std::arch::aarch64::*;
            let vlo = vdupq_n_s32(-(1 << 22));
            let vhi = vdupq_n_s32(1 << 22);
            let xp = inputs.as_ptr();
            let pa = a.w.as_mut_ptr().add(a.sel * n);
            let pb = b.w.as_mut_ptr().add(b.sel * n);
            let pc = c.w.as_mut_ptr().add(c.sel * n);
            let va = vdupq_n_s32(ea);
            let vb = vdupq_n_s32(eb);
            let vc = vdupq_n_s32(ec);
            let vsa = vdupq_n_s32(-(sa as i32));
            let vsb = vdupq_n_s32(-(sb as i32));
            let vsc = vdupq_n_s32(-(sc as i32));
            let mut i = 0usize;
            while i + 4 <= n {
                let x = vld1q_s32(xp.add(i));
                let wa = vld1q_s32(pa.add(i));
                let wb = vld1q_s32(pb.add(i));
                let wc = vld1q_s32(pc.add(i));
                let da = vshlq_s32(vmulq_s32(va, x), vsa);
                let db = vshlq_s32(vmulq_s32(vb, x), vsb);
                let dc = vshlq_s32(vmulq_s32(vc, x), vsc);
                vst1q_s32(pa.add(i), vminq_s32(vmaxq_s32(vaddq_s32(wa, da), vlo), vhi));
                vst1q_s32(pb.add(i), vminq_s32(vmaxq_s32(vaddq_s32(wb, db), vlo), vhi));
                vst1q_s32(pc.add(i), vminq_s32(vmaxq_s32(vaddq_s32(wc, dc), vlo), vhi));
                i += 4;
            }
            while i < n {
                let x = *xp.add(i);
                *pa.add(i) = (*pa.add(i) + ((ea * x) >> sa)).clamp(-(1 << 22), 1 << 22);
                *pb.add(i) = (*pb.add(i) + ((eb * x) >> sb)).clamp(-(1 << 22), 1 << 22);
                *pc.add(i) = (*pc.add(i) + ((ec * x) >> sc)).clamp(-(1 << 22), 1 << 22);
                i += 1;
            }
        }
        #[cfg(not(target_arch = "aarch64"))]
        {
            let pa = a.sel * n;
            let pb = b.sel * n;
            let pc = c.sel * n;
            for i in 0..n {
                let x = inputs[i];
                a.w[pa + i] = (a.w[pa + i] + ((ea * x) >> sa)).clamp(-(1 << 22), 1 << 22);
                b.w[pb + i] = (b.w[pb + i] + ((eb * x) >> sb)).clamp(-(1 << 22), 1 << 22);
                c.w[pc + i] = (c.w[pc + i] + ((ec * x) >> sc)).clamp(-(1 << 22), 1 << 22);
            }
        }
    }

    /// Fast update for the 4-input output mixer with an explicit LR shift.
    #[inline(always)]
    pub fn update_n4_shift(&mut self, bit: u32, inputs: &[i32], lr_shift: u32) {
        debug_assert!(self.n == 4 && inputs.len() >= 4);
        let err = bit as i32 * 4096 - self.pr;
        #[cfg(target_arch = "aarch64")]
        unsafe {
            use std::arch::aarch64::*;
            macro_rules! upd_n4 {
                ($sh:expr) => {{
                    let verr = vdupq_n_s32(err);
                    let vlo = vdupq_n_s32(-(1 << 22));
                    let vhi = vdupq_n_s32(1 << 22);
                    let wp = self.w.as_mut_ptr().add(self.sel * 4);
                    let x = vld1q_s32(inputs.as_ptr());
                    let w = vld1q_s32(wp);
                    let d = vshrq_n_s32::<$sh>(vmulq_s32(verr, x));
                    vst1q_s32(wp, vminq_s32(vmaxq_s32(vaddq_s32(w, d), vlo), vhi));
                }};
            }
            match lr_shift {
                12 => {
                    upd_n4!(12);
                    return;
                }
                13 => {
                    upd_n4!(13);
                    return;
                }
                _ => {}
            }
        }
        let base = self.sel * 4;
        for i in 0..4 {
            let d = (err * inputs[i]) >> lr_shift;
            self.w[base + i] = (self.w[base + i] + d).clamp(-(1 << 22), 1 << 22);
        }
    }

    /// Fast update for the 4-input output mixer (one SIMD vector).
    #[inline(always)]
    pub fn update_n4(&mut self, bit: u32, inputs: &[i32]) {
        if self.n != 4 || self.lr_shift != 12 || inputs.len() < 4 {
            self.update_with(bit, inputs);
            return;
        }
        let err = bit as i32 * 4096 - self.pr;
        #[cfg(target_arch = "aarch64")]
        unsafe {
            use std::arch::aarch64::*;
            let verr = vdupq_n_s32(err);
            let vlo = vdupq_n_s32(-(1 << 22));
            let vhi = vdupq_n_s32(1 << 22);
            let wp = self.w.as_mut_ptr().add(self.sel * 4);
            let x = vld1q_s32(inputs.as_ptr());
            let w = vld1q_s32(wp);
            let d = vshrq_n_s32::<12>(vmulq_s32(verr, x));
            vst1q_s32(wp, vminq_s32(vmaxq_s32(vaddq_s32(w, d), vlo), vhi));
        }
        #[cfg(not(target_arch = "aarch64"))]
        {
            let base = self.sel * 4;
            for i in 0..4 {
                let d = (err * inputs[i]) >> 12;
                self.w[base + i] = (self.w[base + i] + d).clamp(-(1 << 22), 1 << 22);
            }
        }
    }

    /// R44: bounded weight update over a truncated live input slice plus the
    /// separate bias input.
    #[inline(always)]
    pub fn update_with_bounded(&mut self, bit: u32, inputs: &[i32], tail_x: i32) {
        let err = (bit as i32) * 4096 - self.pr;
        let base = self.sel * self.n;
        let lr_shift = self.lr_shift;
        let ws = &mut self.w[base..base + self.n];
        update_weights(ws, inputs, err, lr_shift);
        let d = (err * tail_x) >> lr_shift;
        ws[self.n - 1] = (ws[self.n - 1] + d).clamp(-(1 << 22), 1 << 22);
    }

    #[inline]
    pub fn predict(&mut self) -> i32 {
        let base = self.sel * self.n;
        let ws = &self.w[base..base + self.n];
        let dot = dot_i64(ws, &self.inputs);
        self.pr = self.squash_logit((dot >> 16) as i32);
        self.pr
    }

    #[inline]
    pub fn update(&mut self, bit: u32) {
        let err = (bit as i32) * 4096 - self.pr;
        let base = self.sel * self.n;
        let lr_shift = self.lr_shift;
        let ws = &mut self.w[base..base + self.n];
        update_weights(ws, &self.inputs, err, lr_shift);
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn mixer_learns_direction() {
        let mut m = Mixer::new(2, 1);
        m.set_inputs(&[512, -512]);
        for _ in 0..2000 {
            m.predict();
            m.update(1);
        }
        m.set_inputs(&[512, -512]);
        assert!(m.predict() > 3000);
    }

    #[test]
    fn zero_bias_matches_unbiased_and_bias_shifts_logit() {
        let mut a = Mixer::with_lr(8, 4, 4);
        let mut b = Mixer::with_lr(8, 4, 4);
        let inputs = [0i32, 200, -300, 512, -64, 700, -20, 256];
        for step in 0..32u32 {
            a.sel = step as usize & 3;
            b.sel = a.sel;
            assert_eq!(a.predict_with(&inputs), b.predict_with_bias(&inputs, 0));
        }
        for bias in [512, -512, 1280, -1280] {
            let mut m = Mixer::with_lr(8, 4, 1);
            let p0 = m.predict_with_bias(&inputs, 0);
            let p1 = m.predict_with_bias(&inputs, bias);
            if bias > 0 {
                assert!(p1 > p0, "positive bias {bias}: {p0} -> {p1}");
            } else {
                assert!(p1 < p0, "negative bias {bias}: {p0} -> {p1}");
            }
        }
    }

    #[test]
    fn bump_use_count_sel_matches_legacy_post_increment_saturation() {
        let mut fused = Mixer::with_lr(2, 4, 12);
        let mut legacy = Mixer::with_lr(2, 4, 12);
        for sel in 0..4usize {
            fused.sel = sel;
            legacy.sel = sel;
            for start in [0u16, 1, 1279, 1280, 1281, 2047, 2048, 2049, 4095, 4096, 4097, 8191, 8192, 8193, 12287, 12288, 12289, 65535] {
                fused.uses[sel] = start;
                legacy.uses[sel] = start;
                legacy.bump_use();
                let expect = legacy.use_count_sel();
                assert_eq!(fused.bump_use_count_sel(), expect, "sel={sel} start={start}");
                assert_eq!(fused.uses[sel], legacy.uses[sel]);
                assert_eq!(fused.uses[sel], expect);
                fused.uses[sel] = start;
                legacy.uses[sel] = start;
                legacy.bump_use();
                let expect = legacy.use_count_sel();
                assert_eq!(fused.bump_use_count_sel_small(), expect as u32, "small sel={sel} start={start}");
                assert_eq!(fused.uses[sel], legacy.uses[sel]);
                assert_eq!(fused.uses[sel], expect);
                fused.uses[sel] = start;
                legacy.uses[sel] = start;
                legacy.bump_use();
                let expect = legacy.use_count_sel();
                let expect_exp = if expect <= 2048 { 3 } else if expect <= 8192 { 2 } else { 1 };
                assert_eq!(fused.bump_use_count_lr_exp_small(), expect_exp, "exp sel={sel} start={start}");
                assert_eq!(fused.uses[sel], legacy.uses[sel]);
                assert_eq!(fused.uses[sel], expect);
                fused.uses[sel] = start;
                let expect_large = if start > 12288 { start } else { start + 1 };
                let expect_shift = if expect_large <= 1280 { 10 } else if expect_large <= 12288 { 12 } else { 13 };
                assert_eq!(fused.bump_use_count_lr_large(), expect_shift, "large sel={sel} start={start}");
                assert_eq!(fused.uses[sel], expect_large);
            }
        }
        // Repeated increments stay exact through the saturation ceiling.
        fused.uses.fill(0);
        legacy.uses.fill(0);
        fused.sel = 2;
        legacy.sel = 2;
        for _ in 0..8200 {
            legacy.bump_use();
            let expect = legacy.use_count_sel();
            assert_eq!(fused.bump_use_count_sel(), expect);
        }
        assert_eq!(fused.use_count_sel(), 8193);
        fused.uses.fill(0);
        legacy.uses.fill(0);
        for _ in 0..8200 {
            legacy.bump_use();
            let expect = legacy.use_count_sel();
            assert_eq!(fused.bump_use_count_sel_small(), expect as u32);
        }
        assert_eq!(fused.use_count_sel(), 8193);
    }

    #[test]
    fn borrowed_input_path_matches_copy_path() {
        let mut a = Mixer::with_lr(49, 8, 12);
        let mut b = Mixer::with_lr(49, 8, 12);
        let mut seed = 0x1234_5678u64;
        for step in 0..1000u32 {
            let inputs: Vec<i32> = (0..49)
                .map(|i| {
                    seed = seed.wrapping_mul(6364136223846793005).wrapping_add(1);
                    let v = ((seed >> 33) % 4097) as i32 - 2048;
                    if i == 48 { 256 } else { v }
                })
                .collect();
            let bit = (step * 7 + 3) & 1;
            a.sel = (step as usize * 5) & 7;
            b.sel = a.sel;
            a.set_inputs(&inputs);
            let pa = a.predict();
            let pb = b.predict_with(&inputs);
            assert_eq!(pa, pb, "step {step}");
            a.update(bit);
            b.update_with(bit, &inputs);
            assert_eq!(a.pr, b.pr);
            assert_eq!(a.w, b.w, "weights diverge at step {step}");
        }
    }

    #[test]
    fn fused_arbitrary_three_mixers_match_scalar() {
        let mut seed = 0xC0FF_EE01u64;
        let mut next = |limit: u64| -> u64 {
            seed = seed
                .wrapping_mul(0x5851_F42D_4C95_7F2D)
                .wrapping_add(0x1405_7B7E_F767_814F);
            (seed >> 32) % limit
        };
        for n in [13usize, 16, 18, 20, 24, 31, 32, 48, 64] {
            for &(sa, sb, sc) in &[(12u32, 12, 12), (9, 10, 11), (8, 12, 24), (14, 13, 10)] {
                let mut a = Mixer::with_lr(n, 3, 12);
                let mut b = Mixer::with_lr(n, 3, 12);
                let mut c = Mixer::with_lr(n, 3, 12);
                let mut a2 = Mixer::with_lr(n, 3, 12);
                let mut b2 = Mixer::with_lr(n, 3, 12);
                let mut c2 = Mixer::with_lr(n, 3, 12);
                for m in [&mut a, &mut b, &mut c] {
                    m.sel = (next(3) as usize).min(2);
                    for v in m.w.iter_mut() {
                        *v = (next(60001) as i32) - 30000;
                    }
                }
                a2.w.copy_from_slice(&a.w);
                b2.w.copy_from_slice(&b.w);
                c2.w.copy_from_slice(&c.w);
                a2.sel = a.sel; b2.sel = b.sel; c2.sel = c.sel;
                let inputs: Vec<i32> = (0..n)
                    .map(|_| (next(4097) as i32) - 2048)
                    .collect();
                let (pa, pb, pc) =
                    Mixer::predict_three_arbitrary(&mut a, &mut b, &mut c, &inputs, n);
                assert_eq!(pa, a2.predict_with(&inputs), "n={n}");
                assert_eq!(pb, b2.predict_with(&inputs), "n={n}");
                assert_eq!(pc, c2.predict_with(&inputs), "n={n}");
                let bit = (next(2) as u32) & 1;
                let target = bit as i32 * 4096;
                let (ea, eb, ec) = (target - pa, target - pb, target - pc);
                let expect_a: Vec<i32> = (0..n)
                    .map(|i| {
                        (a2.w[a2.sel * n + i] + ((ea * inputs[i]) >> sa))
                            .clamp(-(1 << 22), 1 << 22)
                    })
                    .collect();
                let expect_b: Vec<i32> = (0..n)
                    .map(|i| {
                        (b2.w[b2.sel * n + i] + ((eb * inputs[i]) >> sb))
                            .clamp(-(1 << 22), 1 << 22)
                    })
                    .collect();
                let expect_c: Vec<i32> = (0..n)
                    .map(|i| {
                        (c2.w[c2.sel * n + i] + ((ec * inputs[i]) >> sc))
                            .clamp(-(1 << 22), 1 << 22)
                    })
                    .collect();
                Mixer::update_three_arbitrary_shift(
                    &mut a, &mut b, &mut c, bit, &inputs, sa, sb, sc,
                );
                for i in 0..n {
                    assert_eq!(a.w[a.sel * n + i], expect_a[i], "n={n} sa={sa} i={i}");
                    assert_eq!(b.w[b.sel * n + i], expect_b[i], "n={n} sb={sb} i={i}");
                    assert_eq!(c.w[c.sel * n + i], expect_c[i], "n={n} sc={sc} i={i}");
                }
            }
        }
    }

    #[test]
    fn generic_simd_dot_and_update_match_scalar_all_n_and_shifts() {
        let mut seed = 0x51A7_3C2Du64;
        let mut next = |limit: u64| -> u64 {
            seed = seed
                .wrapping_mul(0x5851_F42D_4C95_7F2D)
                .wrapping_add(0x1405_7B7E_F767_814F);
            (seed >> 32) % limit
        };
        for n in [
            1usize, 2, 3, 4, 5, 7, 8, 9, 11, 12, 13, 15, 16, 17, 23, 24, 31, 32, 33, 47,
            48, 64, 65,
        ] {
            let mut m = Mixer::with_lr(n, 3, 12);
            m.sel = 2;
            let inputs: Vec<i32> = (0..n)
                .map(|_| (next(4097) as i32) - 2048)
                .collect();
            // Test positions across the full clamp boundary, including
            // values that exercise saturation and negative rounding.
            for lane in 0..n {
                m.w[2 * n + lane] = match lane % 5 {
                    0 => (1 << 22) - (next(3) as i32),
                    1 => -(1 << 22) + (next(3) as i32),
                    2 => 0,
                    _ => (next(4097) as i32) - 2048,
                };
            }
            let extra = (next(4097) as i32) - 2048;
            let dot: i64 = (0..n)
                .map(|i| (m.w[2 * n + i] as i64) * (inputs[i] as i64))
                .sum();
            let want_p = m.squash_logit((dot >> 16) as i32 + extra);
            assert_eq!(m.predict_with_logit(&inputs, extra), want_p, "n={n}");
            assert_eq!(m.pr, want_p);
            for shift in 8..=24u32 {
                let bit = (next(2) as u32) & 1;
                let err = bit as i32 * 4096 - m.pr;
                let mut expect: Vec<i32> = (0..n)
                    .map(|i| {
                        let d = (err * inputs[i]) >> shift;
                        (m.w[2 * n + i] + d).clamp(-(1 << 22), 1 << 22)
                    })
                    .collect();
                m.update_with_shift(bit, &inputs, shift);
                for i in 0..n {
                    assert_eq!(m.w[2 * n + i], expect[i], "n={n} shift={shift} i={i}");
                }
                // Also verify the default-lr_shift update path for shifts in
                // the constructor's allowed range.
                m.lr_shift = shift;
                let err2 = bit as i32 * 4096 - m.pr;
                expect = (0..n)
                    .map(|i| {
                        let d = (err2 * inputs[i]) >> shift;
                        (m.w[2 * n + i] + d).clamp(-(1 << 22), 1 << 22)
                    })
                    .collect();
                m.update_with(bit, &inputs);
                for i in 0..n {
                    assert_eq!(m.w[2 * n + i], expect[i], "default n={n} shift={shift} i={i}");
                }
            }
            // All-zero inputs and extreme scales remain exact.
            let zeros = vec![0i32; n];
            let dot0: i64 = (0..n).map(|i| m.w[2 * n + i] as i64 * zeros[i] as i64).sum();
            assert_eq!(
                m.predict_with_logit(&zeros, -17),
                m.squash_logit((dot0 >> 16) as i32 - 17)
            );
        }
    }

    #[test]
    fn update_three_n12_shift_matches_scalar_for_all_shift_combos() {
        let mut seed = 0x9E37_79B9u64;
        let mut next = || {
            seed = seed.wrapping_mul(6364136223846793005).wrapping_add(1);
            (seed >> 33) as i32
        };
        let mut inputs_pool: Vec<[i32; 12]> = Vec::new();
        // Exact multiples of powers of two and boundaries exercise signed
        // arithmetic shifts and saturation.
        inputs_pool.push([0, 1, -1, 256, -256, 512, -512, 1024, -1024, 2047, -2047, 2048]);
        inputs_pool.push([-2047, 2047, -2048, 2048, 4095, -4095, 4096, -4096, 1, -1, 0, 129]);
        for _ in 0..8 {
            let mut v = [0i32; 12];
            for x in &mut v {
                *x = (next() % 4097) - 2048;
            }
            inputs_pool.push(v);
        }
        let weights_pool = [
            [0i32; 12],
            [1, -1, 1 << 22, -(1 << 22), (1 << 22) - 1, -(1 << 22) - 1,
             65536, -65536, 1 << 20, -(1 << 20), 12345, -54321],
            [(1 << 22) - 3, (1 << 22) - 2, (1 << 22) - 1, -(1 << 22) + 3,
             -(1 << 22) + 2, -(1 << 22) + 1, 1 << 21, -(1 << 21), 7, -7, 3, -3],
        ];
        let prs = [1i32, 2048, 4095, next() % 4096];
        for sa in 10..=12u32 {
            for sb in 10..=12u32 {
                for sc in 10..=12u32 {
                    for (inp, wts, pr) in inputs_pool.iter().enumerate().flat_map(|(ii, inp)| {
                        weights_pool.iter().enumerate().map(move |(wi, wts)| {
                            (inp, *wts, prs[(ii + wi) % prs.len()])
                        })
                    }) {
                        for bit in 0..=1u32 {
                            let mk = |w: &[i32; 12]| {
                                let mut m = Mixer::with_lr(12, 3, 12);
                                m.sel = 1;
                                for i in 0..12 {
                                    m.w[12 + i] = w[i];
                                }
                                m.pr = pr;
                                m
                            };
                            let mut a = mk(&wts);
                            let mut b = mk(&wts);
                            let mut c = mk(&wts);
                            Mixer::update_three_n12_shift(
                                &mut a, &mut b, &mut c, bit, inp, sa, sb, sc,
                            );
                            let target = bit as i32 * 4096;
                            for i in 0..12 {
                                let x = inp[i];
                                let ea = target - pr;
                                let expect_a = (wts[i] + ((ea * x) >> sa)).clamp(-(1 << 22), 1 << 22);
                                let expect_b = (wts[i] + ((ea * x) >> sb)).clamp(-(1 << 22), 1 << 22);
                                let expect_c = (wts[i] + ((ea * x) >> sc)).clamp(-(1 << 22), 1 << 22);
                                assert_eq!(a.w[12 + i], expect_a, "sa={sa} sb={sb} sc={sc} bit={bit} i={i}");
                                assert_eq!(b.w[12 + i], expect_b, "sa={sa} sb={sb} sc={sc} bit={bit} i={i}");
                                assert_eq!(c.w[12 + i], expect_c, "sa={sa} sb={sb} sc={sc} bit={bit} i={i}");
                            }
                        }
                    }
                }
            }
        }
    }

    #[test]
    fn update_three_n12_matches_scalar_for_all_bits_and_bounds() {
        let mut seed = 0x2545_F491u64;
        let mut next = || {
            seed = seed.wrapping_mul(2862933555777941757).wrapping_add(3037000493);
            (seed >> 33) as i32
        };
        let mut inputs = [0i32; 12];
        inputs[0] = -2048;
        inputs[1] = 2048;
        inputs[2] = 2047;
        inputs[3] = -2047;
        for x in inputs.iter_mut().skip(4) {
            *x = (next() % 4097) - 2048;
        }
        for &w0 in &[0i32, (1 << 22) - 5, -(1 << 22) + 5, 65536, -65536] {
            for &pr in &[1i32, 2048, 4095, 777] {
                for bit in 0..=1u32 {
                    let mut w = [0i32; 12];
                    for i in 0..12 {
                        w[i] = if i == 0 { w0 } else { w0.wrapping_add((next() % 2001) - 1000) };
                    }
                    let mut a = Mixer::with_lr(12, 3, 12);
                    let mut b = Mixer::with_lr(12, 3, 12);
                    let mut c = Mixer::with_lr(12, 3, 12);
                    for m in [&mut a, &mut b, &mut c] {
                        m.sel = 2;
                        for i in 0..12 {
                            m.w[24 + i] = w[i];
                        }
                        m.pr = pr;
                    }
                    Mixer::update_three_n12(&mut a, &mut b, &mut c, bit, &inputs);
                    let target = bit as i32 * 4096;
                    let ea = target - pr;
                    for i in 0..12 {
                        let expect = (w[i] + ((ea * inputs[i]) >> 12)).clamp(-(1 << 22), 1 << 22);
                        assert_eq!(a.w[24 + i], expect);
                        assert_eq!(b.w[24 + i], expect);
                        assert_eq!(c.w[24 + i], expect);
                    }
                }
            }
        }
    }
    #[test]
    fn n8_specializations_match_generic_mixer() {
        let mut seed = 0x1234_5678u32;
        let mut next = || {
            seed = seed.wrapping_mul(1664525).wrapping_add(1013904223);
            seed
        };
        for sel in 0..4usize {
            for shift in [12u32, 13] {
                let weights: Vec<i32> = (0..8 * 4)
                    .map(|_| (next() % 60001) as i32 - 30000)
                    .collect();
                let inputs8: Vec<i32> = (0..8)
                    .map(|_| (next() % 4097) as i32 - 2048)
                    .collect();
                let inputs4 = &inputs8[..4];
                let pr = (next() % 4095) as i32 + 1;
                let init = |sel: usize| {
                    let mut m = Mixer::with_lr(8, 4, 12);
                    m.sel = sel;
                    m.w.copy_from_slice(&weights);
                    m.pr = pr;
                    m
                };
                let mut a = init(sel);
                let mut b = init(sel);
                let pa = a.predict_n8(&inputs8);
                let pb = b.predict_with(&inputs8);
                assert_eq!(pa, pb);
                let mut a4 = init(sel);
                let mut b4 = init(sel);
                let pa4 = a4.predict_n8_lo4(inputs4);
                let pb4 = b4.predict_with(inputs4);
                assert_eq!(pa4, pb4);
                let bit = (next() & 1) as u32;
                a.update_n8_shift(bit, &inputs8, shift);
                b.update_with_shift(bit, &inputs8, shift);
                assert_eq!(a.w, b.w, "sel={sel} shift={shift}");
                let mut a4 = init(sel);
                let mut b4 = init(sel);
                let _ = a4.predict_n8_lo4(inputs4);
                let _ = b4.predict_with(inputs4);
                a4.update_n8_lo4_shift(bit, inputs4, shift);
                b4.update_with_shift(bit, inputs4, shift);
                for row in 0..4 {
                    for i in 0..8 {
                        if i < 4 {
                            assert_eq!(a4.w[row * 8 + i], b4.w[row * 8 + i]);
                        } else {
                            assert_eq!(a4.w[row * 8 + i], weights[row * 8 + i]);
                        }
                    }
                }
            }
        }
    }

    #[test]
    fn n20_specializations_match_generic() {
        let mut seed = 0x9E37_79B9u32;
        let mut next = || {
            seed = seed.wrapping_mul(1664525).wrapping_add(1013904223);
            seed
        };
        for &(sa, sb, sc) in &[(10u32, 11u32, 12u32), (12, 13, 10), (13, 13, 13)] {
            let weights: Vec<i32> = (0..20 * 4)
                .map(|_| (next() % 60001) as i32 - 30000)
                .collect();
            let inputs: Vec<i32> = (0..20)
                .map(|_| (next() % 4097) as i32 - 2048)
                .collect();
            let pr = (next() % 4095) as i32 + 1;
            let init = |sel: usize| {
                let mut m = Mixer::with_lr(20, 4, 12);
                m.sel = sel;
                m.w.copy_from_slice(&weights);
                m.pr = pr;
                m
            };
            let (mut a, mut b, mut c) = (init(2), init(2), init(2));
            let (mut ga, mut gb, mut gc) = (init(2), init(2), init(2));
            assert_eq!(
                Mixer::predict_three_n20(&mut a, &mut b, &mut c, &inputs),
                (
                    ga.predict_with(&inputs),
                    gb.predict_with(&inputs),
                    gc.predict_with(&inputs)
                )
            );
            let bit = (next() & 1) as u32;
            Mixer::update_three_n20_shift(&mut a, &mut b, &mut c, bit, &inputs, sa, sb, sc);
            ga.update_with_shift(bit, &inputs, sa);
            gb.update_with_shift(bit, &inputs, sb);
            gc.update_with_shift(bit, &inputs, sc);
            assert_eq!(a.w, ga.w, "a shifts {sa}/{sb}/{sc}");
            assert_eq!(b.w, gb.w, "b shifts {sa}/{sb}/{sc}");
            assert_eq!(c.w, gc.w, "c shifts {sa}/{sb}/{sc}");
        }
    }

    #[test]
    fn n21_specializations_match_generic() {
        let mut seed = 0x51A7_9E37u32;
        let mut next = || {
            seed = seed.wrapping_mul(1664525).wrapping_add(1013904223);
            seed
        };
        for &(sa, sb, sc) in &[(10u32, 11u32, 12u32), (12, 13, 10), (13, 13, 13)] {
            let weights: Vec<i32> = (0..21 * 4)
                .map(|_| (next() % 60001) as i32 - 30000)
                .collect();
            let inputs: Vec<i32> = (0..21)
                .map(|_| (next() % 4097) as i32 - 2048)
                .collect();
            let pr = (next() % 4095) as i32 + 1;
            let init = |sel: usize| {
                let mut m = Mixer::with_lr(21, 4, 12);
                m.sel = sel;
                m.w.copy_from_slice(&weights);
                m.pr = pr;
                m
            };
            let (mut a, mut b, mut c) = (init(2), init(2), init(2));
            let (mut ga, mut gb, mut gc) = (init(2), init(2), init(2));
            assert_eq!(
                Mixer::predict_three_n21(&mut a, &mut b, &mut c, &inputs),
                (
                    ga.predict_with(&inputs),
                    gb.predict_with(&inputs),
                    gc.predict_with(&inputs)
                )
            );
            let bit = (next() & 1) as u32;
            Mixer::update_three_n21_shift(&mut a, &mut b, &mut c, bit, &inputs, sa, sb, sc);
            ga.update_with_shift(bit, &inputs, sa);
            gb.update_with_shift(bit, &inputs, sb);
            gc.update_with_shift(bit, &inputs, sc);
            assert_eq!(a.w, ga.w);
            assert_eq!(b.w, gb.w);
            assert_eq!(c.w, gc.w);
        }
    }

    #[test]
    fn n22_specializations_match_generic() {
        let mut seed = 0x51A7_9E37u32;
        let mut next = || {
            seed = seed.wrapping_mul(1664525).wrapping_add(1013904223);
            seed
        };
        for &(sa, sb, sc) in &[(10u32, 11u32, 12u32), (12, 13, 10), (13, 13, 13)] {
            let weights: Vec<i32> = (0..22 * 4)
                .map(|_| (next() % 60001) as i32 - 30000)
                .collect();
            let inputs: Vec<i32> = (0..22)
                .map(|_| (next() % 4097) as i32 - 2048)
                .collect();
            let pr = (next() % 4095) as i32 + 1;
            let init = |sel: usize| {
                let mut m = Mixer::with_lr(22, 4, 12);
                m.sel = sel;
                m.w.copy_from_slice(&weights);
                m.pr = pr;
                m
            };
            let (mut a, mut b, mut c) = (init(2), init(2), init(2));
            let (mut ga, mut gb, mut gc) = (init(2), init(2), init(2));
            assert_eq!(
                Mixer::predict_three_n22(&mut a, &mut b, &mut c, &inputs),
                (
                    ga.predict_with(&inputs),
                    gb.predict_with(&inputs),
                    gc.predict_with(&inputs)
                )
            );
            let bit = (next() & 1) as u32;
            Mixer::update_three_n22_shift(&mut a, &mut b, &mut c, bit, &inputs, sa, sb, sc);
            ga.update_with_shift(bit, &inputs, sa);
            gb.update_with_shift(bit, &inputs, sb);
            gc.update_with_shift(bit, &inputs, sc);
            assert_eq!(a.w, ga.w);
            assert_eq!(b.w, gb.w);
            assert_eq!(c.w, gc.w);
        }
    }

    #[cfg(target_arch = "aarch64")]
    #[test]
    fn fused_floor_large_mixer_matches_split_path() {
        use std::arch::aarch64::*;
        let squash = std::sync::LazyLock::force(&crate::tables::FLAT_SQUASH);
        let mut seed = 0x9E37_79B9u32;
        let mut next = || {
            seed = seed.wrapping_mul(1664525).wrapping_add(1013904223);
            seed
        };
        for sb in [10u32, 11, 12, 13] {
            for bit in [0u32, 1] {
                let weights: Vec<i32> = (0..20 * 4)
                    .map(|_| (next() % 120001) as i32 - 60000)
                    .collect();
                let inputs: Vec<i32> = (0..20)
                    .map(|_| (next() % 8193) as i32 - 4096)
                    .collect();
                let init = || {
                    let mut m = Mixer::with_lr(20, 4, 12);
                    m.sel = 2;
                    m.w.copy_from_slice(&weights);
                    m
                };
                let (mut a, mut b, mut c) = (init(), init(), init());
                let (mut a2, mut b2, mut c2) = (init(), init(), init());
                let off = 2 * 20;
                unsafe {
                    let mut pa_split = [vdupq_n_s32(0); 5];
                    let mut pa_fused = [vdupq_n_s32(0); 5];
                    for k in 0..5 {
                        let v = vld1q_s32(a.w.as_ptr().add(off + 4 * k));
                        pa_split[k] = v;
                        pa_fused[k] = v;
                    }
                    let pb_ptr = b2.w.as_mut_ptr().add(off);
                    let pc_ptr = c2.w.as_mut_ptr().add(off);
                    let pb_fused = b.w.as_mut_ptr().add(off);
                    let pc_fused = c.w.as_mut_ptr().add(off);
                    let prs = Mixer::predict_three_n24_cached_a(
                        &mut a2,
                        &mut b2,
                        &mut c2,
                        &pa_split,
                        pb_ptr as *const i32,
                        pc_ptr as *const i32,
                        &inputs,
                        squash,
                    );
                    Mixer::update_three_n24_large_shift_cached_a(
                        &mut pa_split,
                        pb_ptr,
                        pc_ptr,
                        prs.0,
                        prs.1,
                        prs.2,
                        bit,
                        &inputs,
                        sb,
                    );
                    let prf = Mixer::predict_update_three_n24_floor_cached_a(
                        &mut a,
                        &mut b,
                        &mut c,
                        &mut pa_fused,
                        pb_fused,
                        pc_fused,
                        &inputs,
                        bit,
                        sb,
                        squash,
                    );
                    assert_eq!(prf, prs, "pr sb={sb} bit={bit}");
                    assert_eq!(a.pr, a2.pr);
                    assert_eq!(b.pr, b2.pr);
                    assert_eq!(c.pr, c2.pr);
                    for k in 0..5 {
                        let s: [i32; 4] = std::mem::transmute(pa_split[k]);
                        let f: [i32; 4] = std::mem::transmute(pa_fused[k]);
                        assert_eq!(f, s, "pa k={k} sb={sb} bit={bit}");
                    }
                    assert_eq!(&b.w[off..off + 20], &b2.w[off..off + 20]);
                    assert_eq!(&c.w[off..off + 20], &c2.w[off..off + 20]);
                }
            }
        }
    }
}
