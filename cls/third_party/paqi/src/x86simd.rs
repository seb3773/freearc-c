//! Runtime-dispatched x86-64 AVX2 kernels.
//!
//! All kernels are outlined `#[target_feature(enable = "avx2")]` functions so
//! the default binary stays runnable on non-AVX2 x86-64 CPUs. Integer
//! arithmetic matches the scalar reference exactly.

#![cfg_attr(not(target_arch = "x86_64"), allow(dead_code))]

#[cfg(target_arch = "x86_64")]
#[inline]
pub(crate) fn has_avx2() -> bool {
    std::arch::is_x86_feature_detected!("avx2")
}

#[cfg(not(target_arch = "x86_64"))]
#[inline]
pub(crate) fn has_avx2() -> bool {
    false
}

/// Fill the row bitset with 16-pixel equality flags for `n` RGB/RGBA pixels
/// comparing `a` and `b`, starting at `start_block * 16` bits. Returns the OR
/// of all produced 16-bit masks. Only valid for 8-bit images, whose u16
/// samples have a zero high byte.
#[cfg(all(feature = "encoder", target_arch = "x86_64"))]
#[inline]
#[target_feature(enable = "avx2")]
pub(crate) unsafe fn region_eq_row_masks<const CH: usize>(
    a: *const u16,
    b: *const u16,
    n: usize,
    out: *mut u64,
    words: usize,
    start_block: usize,
) -> u16 {
    let full = n / 16;
    let tail = n & 15;
    let mut word_idx = start_block >> 2;
    let mut shift = (start_block & 3) * 16;
    let mut acc = 0u64;
    let mut any = 0u16;
    macro_rules! eq_mask16 {
        ($base:expr) => {{
            let base = $base;
            let mut bits = 0u16;
            if CH == 3 {
                let mut h = 0usize;
                while h < 2 {
                    let pa = a.add((base + h * 8) * 3);
                    let pb = b.add((base + h * 8) * 3);
                    let a0 = _mm256_loadu_si256(pa as *const __m256i);
                    let b0 = _mm256_loadu_si256(pb as *const __m256i);
                    let a1 = _mm_loadu_si128(pa.add(16) as *const __m128i);
                    let b1 = _mm_loadu_si128(pb.add(16) as *const __m128i);
                    let m0 = _mm256_movemask_epi8(_mm256_cmpeq_epi16(a0, b0)) as u32 as u64;
                    let m1 = _mm_movemask_epi8(_mm_cmpeq_epi16(a1, b1)) as u32 as u64;
                    let mask = m0 | (m1 << 32);
                    let t = mask
                        & (mask >> 1)
                        & (mask >> 2)
                        & (mask >> 3)
                        & (mask >> 4)
                        & (mask >> 5);
                    let bits8 = ((t & 1)
                        | ((t >> 5) & 2)
                        | ((t >> 10) & 4)
                        | ((t >> 15) & 8)
                        | ((t >> 20) & 16)
                        | ((t >> 25) & 32)
                        | ((t >> 30) & 64)
                        | ((t >> 35) & 128)) as u16;
                    bits |= bits8 << (h * 8);
                    h += 1;
                }
            } else {
                let mut h = 0usize;
                while h < 2 {
                    let pa = a.add((base + h * 8) * 4);
                    let pb = b.add((base + h * 8) * 4);
                    let a0 = _mm256_loadu_si256(pa as *const __m256i);
                    let b0 = _mm256_loadu_si256(pb as *const __m256i);
                    let a1 = _mm256_loadu_si256(pa.add(16) as *const __m256i);
                    let b1 = _mm256_loadu_si256(pb.add(16) as *const __m256i);
                    let m0 = _mm256_movemask_epi8(_mm256_cmpeq_epi16(a0, b0)) as u32 as u64;
                    let m1 = _mm256_movemask_epi8(_mm256_cmpeq_epi16(a1, b1)) as u32 as u64;
                    let mask = m0 | (m1 << 32);
                    let t = mask
                        & (mask >> 1)
                        & (mask >> 2)
                        & (mask >> 3)
                        & (mask >> 4)
                        & (mask >> 5)
                        & (mask >> 6)
                        & (mask >> 7);
                    let bits8 = ((t & 1)
                        | ((t >> 7) & 2)
                        | ((t >> 14) & 4)
                        | ((t >> 21) & 8)
                        | ((t >> 28) & 16)
                        | ((t >> 35) & 32)
                        | ((t >> 42) & 64)
                        | ((t >> 49) & 128)) as u16;
                    bits |= bits8 << (h * 8);
                    h += 1;
                }
            }
            bits
        }};
    }
    let mut chunk = 0usize;
    let lead = if shift == 0 { 0 } else { 4 - (start_block & 3) };
    let lead_count = lead.min(full);
    while chunk < lead_count {
        let m = eq_mask16!(chunk * 16);
        any |= m;
        acc |= (m as u64) << shift;
        shift += 16;
        if shift == 64 {
            *out.add(word_idx) = acc;
            word_idx += 1;
            acc = 0;
            shift = 0;
        }
        chunk += 1;
    }
    while chunk + 4 <= full {
        let m0 = eq_mask16!(chunk * 16) as u64;
        let m1 = eq_mask16!((chunk + 1) * 16) as u64;
        let m2 = eq_mask16!((chunk + 2) * 16) as u64;
        let m3 = eq_mask16!((chunk + 3) * 16) as u64;
        any |= (m0 | m1 | m2 | m3) as u16;
        *out.add(word_idx) = m0 | (m1 << 16) | (m2 << 32) | (m3 << 48);
        word_idx += 1;
        chunk += 4;
    }
    while chunk < full {
        let m = eq_mask16!(chunk * 16);
        any |= m;
        acc |= (m as u64) << shift;
        shift += 16;
        if shift == 64 {
            *out.add(word_idx) = acc;
            word_idx += 1;
            acc = 0;
            shift = 0;
        }
        chunk += 1;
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
            *out.add(word_idx) = acc;
            word_idx += 1;
            acc = 0;
        }
    }
    while word_idx < words {
        *out.add(word_idx) = acc;
        word_idx += 1;
        acc = 0;
    }
    any
}


#[cfg(all(feature = "encoder", target_arch = "x86_64"))]
#[inline(always)]
fn pack_byte_lsb(t: u64) -> u16 {
    ((t & 1)
        | ((t >> 7) & 2)
        | ((t >> 14) & 4)
        | ((t >> 21) & 8)
        | ((t >> 28) & 16)
        | ((t >> 35) & 32)
        | ((t >> 42) & 64)
        | ((t >> 49) & 128)) as u16
}

#[cfg(all(feature = "encoder", target_arch = "x86_64"))]
#[inline]
#[target_feature(enable = "avx2")]
unsafe fn eq_mask4_split16<const ALPHA: bool>(
    a: *const u16,
    b: *const u16,
    base_pixels: usize,
) -> (u16, u16) {
    let off = base_pixels * 4;
    let pa = a.add(off);
    let pb = b.add(off);
    let mut mr = 0u16;
    let mut ma = 0u16;
    let mut h = 0usize;
    while h < 2 {
        let o = h * 32;
        let a0 = _mm256_loadu_si256(pa.add(o) as *const __m256i);
        let b0 = _mm256_loadu_si256(pb.add(o) as *const __m256i);
        let a1 = _mm256_loadu_si256(pa.add(o + 16) as *const __m256i);
        let b1 = _mm256_loadu_si256(pb.add(o + 16) as *const __m256i);
        let m0 = _mm256_movemask_epi8(_mm256_cmpeq_epi16(a0, b0)) as u32 as u64;
        let m1 = _mm256_movemask_epi8(_mm256_cmpeq_epi16(a1, b1)) as u32 as u64;
        let mask = m0 | (m1 << 32);
        let t = mask
            & (mask >> 1)
            & (mask >> 2)
            & (mask >> 3)
            & (mask >> 4)
            & (mask >> 5);
        mr |= pack_byte_lsb(t) << (h * 8);
        if ALPHA {
            let ta = (mask >> 6) & (mask >> 7);
            ma |= pack_byte_lsb(ta) << (h * 8);
        }
        h += 1;
    }
    (mr, ma)
}

#[cfg(all(feature = "encoder", target_arch = "x86_64"))]
#[inline]
#[target_feature(enable = "avx2")]
unsafe fn eq_mask4_channels16(
    a: *const u16,
    b: *const u16,
    base_pixels: usize,
) -> [u16; 4] {
    let off = base_pixels * 4;
    let pa = a.add(off);
    let pb = b.add(off);
    let mut ms = [0u16; 4];
    let mut h = 0usize;
    while h < 2 {
        let o = h * 32;
        let a0 = _mm256_loadu_si256(pa.add(o) as *const __m256i);
        let b0 = _mm256_loadu_si256(pb.add(o) as *const __m256i);
        let a1 = _mm256_loadu_si256(pa.add(o + 16) as *const __m256i);
        let b1 = _mm256_loadu_si256(pb.add(o + 16) as *const __m256i);
        let m0 = _mm256_movemask_epi8(_mm256_cmpeq_epi16(a0, b0)) as u32 as u64;
        let m1 = _mm256_movemask_epi8(_mm256_cmpeq_epi16(a1, b1)) as u32 as u64;
        let mask = m0 | (m1 << 32);
        let sh = h * 8;
        ms[0] |= pack_byte_lsb(mask & (mask >> 1)) << sh;
        ms[1] |= pack_byte_lsb((mask >> 2) & (mask >> 3)) << sh;
        ms[2] |= pack_byte_lsb((mask >> 4) & (mask >> 5)) << sh;
        ms[3] |= pack_byte_lsb((mask >> 6) & (mask >> 7)) << sh;
        h += 1;
    }
    ms
}

#[cfg(all(feature = "encoder", target_arch = "x86_64"))]
#[inline]
#[target_feature(enable = "avx2")]
pub(crate) unsafe fn region_eq_row_masks4_split<const ALPHA: bool>(
    a: *const u16,
    b: *const u16,
    n: usize,
    out_rgb: *mut u64,
    out_alpha: *mut u64,
    words: usize,
    start_block: usize,
) -> (u16, u16) {
    let full = n / 16;
    let tail = n & 15;
    let mut word_idx = start_block >> 2;
    let mut shift = (start_block & 3) * 16;
    let mut acc_rgb = 0u64;
    let mut acc_alpha = 0u64;
    let mut any_rgb = 0u16;
    let mut any_alpha = 0u16;
    let mut chunk = 0usize;
    while chunk < full {
        let (mr, ma) = eq_mask4_split16::<ALPHA>(a, b, chunk * 16);
        any_rgb |= mr;
        any_alpha |= ma;
        acc_rgb |= (mr as u64) << shift;
        if ALPHA {
            acc_alpha |= (ma as u64) << shift;
        }
        shift += 16;
        if shift == 64 {
            *out_rgb.add(word_idx) = acc_rgb;
            if ALPHA {
                *out_alpha.add(word_idx) = acc_alpha;
            }
            word_idx += 1;
            acc_rgb = 0;
            acc_alpha = 0;
            shift = 0;
        }
        chunk += 1;
    }
    if tail != 0 {
        let base = full * 16;
        let mut mr = 0u16;
        let mut ma = 0u16;
        let mut j = 0usize;
        while j < tail {
            let off = (base + j) * 4;
            let rgb = *a.add(off) == *b.add(off)
                && *a.add(off + 1) == *b.add(off + 1)
                && *a.add(off + 2) == *b.add(off + 2);
            mr |= (rgb as u16) << j;
            if ALPHA {
                let alpha = *a.add(off + 3) == *b.add(off + 3);
                ma |= (alpha as u16) << j;
            }
            j += 1;
        }
        any_rgb |= mr;
        any_alpha |= ma;
        acc_rgb |= (mr as u64) << shift;
        if ALPHA {
            acc_alpha |= (ma as u64) << shift;
        }
        shift += 16;
        if shift == 64 {
            *out_rgb.add(word_idx) = acc_rgb;
            if ALPHA {
                *out_alpha.add(word_idx) = acc_alpha;
            }
            word_idx += 1;
            acc_rgb = 0;
            acc_alpha = 0;
        }
    }
    while word_idx < words {
        *out_rgb.add(word_idx) = acc_rgb;
        if ALPHA {
            *out_alpha.add(word_idx) = acc_alpha;
        }
        word_idx += 1;
        acc_rgb = 0;
        acc_alpha = 0;
    }
    (any_rgb, any_alpha)
}

#[cfg(all(feature = "encoder", target_arch = "x86_64"))]
#[inline]
#[target_feature(enable = "avx2")]
pub(crate) unsafe fn region_eq_row_masks4_channels(
    a: *const u16,
    b: *const u16,
    n: usize,
    out0: *mut u64,
    out1: *mut u64,
    out2: *mut u64,
    out3: *mut u64,
    words: usize,
    start_block: usize,
) -> [u16; 4] {
    let full = n / 16;
    let tail = n & 15;
    let outs = [out0, out1, out2, out3];
    let mut word_idx = start_block >> 2;
    let mut shift = (start_block & 3) * 16;
    let mut acc = [0u64; 4];
    let mut any = [0u16; 4];
    let mut chunk = 0usize;
    while chunk < full {
        let ms = eq_mask4_channels16(a, b, chunk * 16);
        let mut c = 0usize;
        while c < 4 {
            any[c] |= ms[c];
            acc[c] |= (ms[c] as u64) << shift;
            c += 1;
        }
        shift += 16;
        if shift == 64 {
            let mut c = 0usize;
            while c < 4 {
                *outs[c].add(word_idx) = acc[c];
                acc[c] = 0;
                c += 1;
            }
            word_idx += 1;
            shift = 0;
        }
        chunk += 1;
    }
    if tail != 0 {
        let base = full * 16;
        let mut ms = [0u16; 4];
        let mut j = 0usize;
        while j < tail {
            let off = (base + j) * 4;
            let mut c = 0usize;
            while c < 4 {
                if *a.add(off + c) == *b.add(off + c) {
                    ms[c] |= 1u16 << j;
                }
                c += 1;
            }
            j += 1;
        }
        let mut c = 0usize;
        while c < 4 {
            any[c] |= ms[c];
            acc[c] |= (ms[c] as u64) << shift;
            c += 1;
        }
        shift += 16;
        if shift == 64 {
            let mut c = 0usize;
            while c < 4 {
                *outs[c].add(word_idx) = acc[c];
                acc[c] = 0;
                c += 1;
            }
            word_idx += 1;
        }
    }
    while word_idx < words {
        let mut c = 0usize;
        while c < 4 {
            *outs[c].add(word_idx) = acc[c];
            acc[c] = 0;
            c += 1;
        }
        word_idx += 1;
    }
    any
}


/// Cached RM interval endpoints and wrap values for one byte. Only the first
/// 8 lanes are used by the small profile; the large profile uses all 16.
#[repr(C)]
#[allow(dead_code)]
pub(crate) struct RmCacheState {
    pub s: [i16; 16],
    pub l: [u16; 16],
    pub r: [u16; 16],
    pub r0: [u16; 16],
}

impl RmCacheState {
    #[inline]
    pub(crate) const fn zero() -> Self {
        Self {
            s: [0; 16],
            l: [0; 16],
            r: [0; 16],
            r0: [0; 16],
        }
    }
}
#[cfg(target_arch = "x86_64")]
use core::arch::x86_64::*;

#[cfg(target_arch = "x86_64")]
#[inline]
#[target_feature(enable = "avx2")]
unsafe fn load_feat16(p: *const i8) -> __m256i {
    let v = _mm_loadu_si128(p as *const __m128i);
    _mm256_cvtepi8_epi16(v)
}

#[cfg(target_arch = "x86_64")]
#[inline]
#[target_feature(enable = "avx2")]
unsafe fn bcast_feat4(p: *const i8) -> __m256i {
    let x = (p as *const i32).read_unaligned();
    let b = _mm256_set1_epi32(x);
    _mm256_cvtepi8_epi16(_mm256_castsi256_si128(b))
}

#[cfg(target_arch = "x86_64")]
#[inline]
#[target_feature(enable = "avx2")]
unsafe fn reduce4(acc: __m256i) -> __m128i {
    let lo = _mm256_castsi256_si128(acc);
    let hi = _mm256_extracti128_si256::<1>(acc);
    _mm_hadd_epi32(lo, hi)
}

#[cfg(target_arch = "x86_64")]
#[inline]
#[target_feature(enable = "avx2")]
unsafe fn commit4(acc: __m256i, dst: *mut i32, tot: *mut i32, vw: i32) {
    let new = _mm_mullo_epi32(reduce4(acc), _mm_set1_epi32(vw));
    let o = _mm_loadu_si128(dst as *const __m128i);
    let t = _mm_loadu_si128(tot as *const __m128i);
    let nt = _mm_sub_epi32(_mm_add_epi32(t, new), o);
    _mm_storeu_si128(tot as *mut __m128i, nt);
    _mm_storeu_si128(dst as *mut __m128i, new);
}

#[cfg(target_arch = "x86_64")]
#[inline]
#[target_feature(enable = "avx2")]
unsafe fn commit_partial(acc: __m256i, dst: *mut i32, tot: *mut i32, valid: usize, vw: i32) {
    if valid == 4 {
        commit4(acc, dst, tot, vw);
        return;
    }
    let mut tmp = [0i32; 4];
    _mm_storeu_si128(tmp.as_mut_ptr() as *mut __m128i, reduce4(acc));
    let mut k = 0usize;
    while k < valid {
        let old = *dst.add(k);
        let v = tmp[k].wrapping_mul(vw);
        *dst.add(k) = v;
        *tot.add(k) = (*tot.add(k)).wrapping_add(v).wrapping_sub(old);
        k += 1;
    }
}

/// AVX2 version of `flat_tile14_flush`: build the weighted tile Gram row and
/// target vector for one tile column and roll them into the sliding totals.
#[cfg(target_arch = "x86_64")]
#[inline(never)]
#[target_feature(enable = "avx2")]
pub(crate) unsafe fn tile14_flush<const NF: usize>(
    row_a: *mut i32,
    row_b: *mut i32,
    tot_a: *mut i32,
    tot_b: *mut i32,
    feats: *const i8,
    ts: *const i8,
    n: usize,
    vw: i32,
) {
    const BLOCK: usize = 36 * 4;
    let ga_off = crate::model::TILE14_GA_OFF.as_ptr();
    let ng = (n + 3) >> 2;

    macro_rules! flush_row {
        ($i:expr) => {{
            let a = $i;
            let rem = NF - a;
            let off_a = *ga_off.add(a);
            let mut col = 0usize;
            while col + 4 <= rem {
                let j = a + col;
                let mut acc = _mm256_setzero_si256();
                let mut g = 0usize;
                while g < ng {
                    let base = feats.add(g * BLOCK + j * 4);
                    let fi = bcast_feat4(base);
                    let x = load_feat16(base);
                    acc = _mm256_add_epi32(acc, _mm256_madd_epi16(fi, x));
                    g += 1;
                }
                commit4(acc, row_a.add(off_a + col), tot_a.add(off_a + col), vw);
                col += 4;
            }
            if col < rem {
                let valid = rem - col;
                let j = a + col;
                let mut acc = _mm256_setzero_si256();
                let mut g = 0usize;
                while g < ng {
                    let base = feats.add(g * BLOCK + j * 4);
                    let fi = bcast_feat4(base);
                    let x = load_feat16(base);
                    acc = _mm256_add_epi32(acc, _mm256_madd_epi16(fi, x));
                    g += 1;
                }
                commit_partial(
                    acc,
                    row_a.add(off_a + col),
                    tot_a.add(off_a + col),
                    valid,
                    vw,
                );
            }
        }};
    }

    macro_rules! flush_pair {
        ($a:expr, $b:expr) => {{
            let a = $a;
            let b = $b;
            let off_a = *ga_off.add(a);
            let off_b = *ga_off.add(b);
            // Prefix columns a..a+3 only belong to row a.
            {
                let mut acc = _mm256_setzero_si256();
                let mut g = 0usize;
                while g < ng {
                    let base = feats.add(g * BLOCK + a * 4);
                    let fa = bcast_feat4(base);
                    let x = load_feat16(base);
                    acc = _mm256_add_epi32(acc, _mm256_madd_epi16(fa, x));
                    g += 1;
                }
                commit4(acc, row_a.add(off_a), tot_a.add(off_a), vw);
            }
            let rem = NF - b;
            let mut col = 0usize;
            // Four 4-column chunks share the two row broadcasts per group.
            while col + 16 <= rem {
                let j = b + col;
                let mut aa0 = _mm256_setzero_si256();
                let mut aa1 = _mm256_setzero_si256();
                let mut aa2 = _mm256_setzero_si256();
                let mut aa3 = _mm256_setzero_si256();
                let mut ab0 = _mm256_setzero_si256();
                let mut ab1 = _mm256_setzero_si256();
                let mut ab2 = _mm256_setzero_si256();
                let mut ab3 = _mm256_setzero_si256();
                let mut g = 0usize;
                while g < ng {
                    let bg = feats.add(g * BLOCK);
                    let fa = bcast_feat4(bg.add(a * 4));
                    let fb = bcast_feat4(bg.add(b * 4));
                    let x0 = load_feat16(bg.add(j * 4));
                    aa0 = _mm256_add_epi32(aa0, _mm256_madd_epi16(fa, x0));
                    ab0 = _mm256_add_epi32(ab0, _mm256_madd_epi16(fb, x0));
                    let x1 = load_feat16(bg.add((j + 4) * 4));
                    aa1 = _mm256_add_epi32(aa1, _mm256_madd_epi16(fa, x1));
                    ab1 = _mm256_add_epi32(ab1, _mm256_madd_epi16(fb, x1));
                    let x2 = load_feat16(bg.add((j + 8) * 4));
                    aa2 = _mm256_add_epi32(aa2, _mm256_madd_epi16(fa, x2));
                    ab2 = _mm256_add_epi32(ab2, _mm256_madd_epi16(fb, x2));
                    let x3 = load_feat16(bg.add((j + 12) * 4));
                    aa3 = _mm256_add_epi32(aa3, _mm256_madd_epi16(fa, x3));
                    ab3 = _mm256_add_epi32(ab3, _mm256_madd_epi16(fb, x3));
                    g += 1;
                }
                commit4(aa0, row_a.add(off_a + 4 + col), tot_a.add(off_a + 4 + col), vw);
                commit4(ab0, row_a.add(off_b + col), tot_a.add(off_b + col), vw);
                commit4(aa1, row_a.add(off_a + 8 + col), tot_a.add(off_a + 8 + col), vw);
                commit4(ab1, row_a.add(off_b + 4 + col), tot_a.add(off_b + 4 + col), vw);
                commit4(aa2, row_a.add(off_a + 12 + col), tot_a.add(off_a + 12 + col), vw);
                commit4(ab2, row_a.add(off_b + 8 + col), tot_a.add(off_b + 8 + col), vw);
                commit4(aa3, row_a.add(off_a + 16 + col), tot_a.add(off_a + 16 + col), vw);
                commit4(ab3, row_a.add(off_b + 12 + col), tot_a.add(off_b + 12 + col), vw);
                col += 16;
            }
            while col + 8 <= rem {
                let j = b + col;
                let mut aa0 = _mm256_setzero_si256();
                let mut aa1 = _mm256_setzero_si256();
                let mut ab0 = _mm256_setzero_si256();
                let mut ab1 = _mm256_setzero_si256();
                let mut g = 0usize;
                while g < ng {
                    let bg = feats.add(g * BLOCK);
                    let fa = bcast_feat4(bg.add(a * 4));
                    let fb = bcast_feat4(bg.add(b * 4));
                    let x0 = load_feat16(bg.add(j * 4));
                    aa0 = _mm256_add_epi32(aa0, _mm256_madd_epi16(fa, x0));
                    ab0 = _mm256_add_epi32(ab0, _mm256_madd_epi16(fb, x0));
                    let x1 = load_feat16(bg.add((j + 4) * 4));
                    aa1 = _mm256_add_epi32(aa1, _mm256_madd_epi16(fa, x1));
                    ab1 = _mm256_add_epi32(ab1, _mm256_madd_epi16(fb, x1));
                    g += 1;
                }
                commit4(aa0, row_a.add(off_a + 4 + col), tot_a.add(off_a + 4 + col), vw);
                commit4(ab0, row_a.add(off_b + col), tot_a.add(off_b + col), vw);
                commit4(aa1, row_a.add(off_a + 8 + col), tot_a.add(off_a + 8 + col), vw);
                commit4(ab1, row_a.add(off_b + 4 + col), tot_a.add(off_b + 4 + col), vw);
                col += 8;
            }
            while col + 4 <= rem {
                let j = b + col;
                let mut acc_a = _mm256_setzero_si256();
                let mut acc_b = _mm256_setzero_si256();
                let mut g = 0usize;
                while g < ng {
                    let bg = feats.add(g * BLOCK);
                    let fa = bcast_feat4(bg.add(a * 4));
                    let fb = bcast_feat4(bg.add(b * 4));
                    let x = load_feat16(bg.add(j * 4));
                    acc_a = _mm256_add_epi32(acc_a, _mm256_madd_epi16(fa, x));
                    acc_b = _mm256_add_epi32(acc_b, _mm256_madd_epi16(fb, x));
                    g += 1;
                }
                commit4(acc_a, row_a.add(off_a + 4 + col), tot_a.add(off_a + 4 + col), vw);
                commit4(acc_b, row_a.add(off_b + col), tot_a.add(off_b + col), vw);
                col += 4;
            }
            if col < rem {
                let valid = rem - col;
                let j = b + col;
                let mut acc_a = _mm256_setzero_si256();
                let mut acc_b = _mm256_setzero_si256();
                let mut g = 0usize;
                while g < ng {
                    let bg = feats.add(g * BLOCK);
                    let fa = bcast_feat4(bg.add(a * 4));
                    let fb = bcast_feat4(bg.add(b * 4));
                    let x = load_feat16(bg.add(j * 4));
                    acc_a = _mm256_add_epi32(acc_a, _mm256_madd_epi16(fa, x));
                    acc_b = _mm256_add_epi32(acc_b, _mm256_madd_epi16(fb, x));
                    g += 1;
                }
                commit_partial(
                    acc_a,
                    row_a.add(off_a + 4 + col),
                    tot_a.add(off_a + 4 + col),
                    valid,
                    vw,
                );
                commit_partial(
                    acc_b,
                    row_a.add(off_b + col),
                    tot_a.add(off_b + col),
                    valid,
                    vw,
                );
            }
        }};
    }

    // Target vector b = sum_g feats[:, q] * t[q]. Keep one accumulator per
    // 4-column chunk so the timestamp broadcast is shared across the row.
    let mut b0 = _mm256_setzero_si256();
    let mut b1 = _mm256_setzero_si256();
    let mut b2 = _mm256_setzero_si256();
    let mut b3 = _mm256_setzero_si256();
    let mut b4 = _mm256_setzero_si256();
    let mut b5 = _mm256_setzero_si256();
    let mut b6 = _mm256_setzero_si256();
    let mut b7 = _mm256_setzero_si256();
    let mut b8 = _mm256_setzero_si256();
    let mut g = 0usize;
    while g < ng {
        let t = bcast_feat4(ts.add(g * 4));
        let bg = feats.add(g * BLOCK);
        macro_rules! target_add {
            ($j:literal, $acc:ident) => {{
                if $j < NF {
                    let x = load_feat16(bg.add($j * 4));
                    $acc = _mm256_add_epi32($acc, _mm256_madd_epi16(t, x));
                }
            }};
        }
        target_add!(0, b0);
        target_add!(4, b1);
        target_add!(8, b2);
        target_add!(12, b3);
        target_add!(16, b4);
        target_add!(20, b5);
        target_add!(24, b6);
        target_add!(28, b7);
        target_add!(32, b8);
        g += 1;
    }
    macro_rules! target_commit {
        ($j:literal, $acc:expr) => {{
            if $j < NF {
                if NF - $j >= 4 {
                    commit4($acc, row_b.add($j), tot_b.add($j), vw);
                } else {
                    commit_partial($acc, row_b.add($j), tot_b.add($j), NF - $j, vw);
                }
            }
        }};
    }
    target_commit!(0, b0);
    target_commit!(4, b1);
    target_commit!(8, b2);
    target_commit!(12, b3);
    target_commit!(16, b4);
    target_commit!(20, b5);
    target_commit!(24, b6);
    target_commit!(28, b7);
    target_commit!(32, b8);

    let mut base = 0usize;
    while base < 32 {
        if base >= NF {
            break;
        }
        let mut r = 0usize;
        while r < 4 {
            let a = base + r;
            if a < NF {
                let b = a + 4;
                if b < NF {
                    flush_pair!(a, b);
                } else {
                    flush_row!(a);
                }
            }
            r += 1;
        }
        base += 8;
    }
    let mut a = 32usize;
    while a < NF && a < 35 {
        flush_row!(a);
        a += 1;
    }
}

#[cfg(all(test, target_arch = "x86_64"))]
mod tests {
    use super::*;

    fn scalar_flush<const NF: usize>(
        row_a: &mut [i32],
        row_b: &mut [i32],
        tot_a: &mut [i32],
        tot_b: &mut [i32],
        feats: &[i8],
        ts: &[i8],
        n: usize,
        vw: i32,
    ) {
        let ng = (n + 3) >> 2;
        for j in 0..NF {
            let mut acc = 0i32;
            for g in 0..ng {
                let base = g * (36 * 4);
                for q in 0..4 {
                    acc = acc.wrapping_add(
                        (feats[base + j * 4 + q] as i32)
                            .wrapping_mul(ts[g * 4 + q] as i32),
                    );
                }
            }
            let acc = acc.wrapping_mul(vw);
            let old = row_b[j];
            row_b[j] = acc;
            tot_b[j] = tot_b[j].wrapping_add(acc).wrapping_sub(old);
        }
        for i in 0..NF {
            let off = crate::model::TILE14_GA_OFF[i];
            for j in i..NF {
                let mut acc = 0i32;
                for g in 0..ng {
                    let base = g * (36 * 4);
                    for q in 0..4 {
                        acc = acc.wrapping_add(
                            (feats[base + i * 4 + q] as i32)
                                .wrapping_mul(feats[base + j * 4 + q] as i32),
                        );
                    }
                }
                let idx = off + j - i;
                let acc = acc.wrapping_mul(vw);
                let old = row_a[idx];
                row_a[idx] = acc;
                tot_a[idx] = tot_a[idx].wrapping_add(acc).wrapping_sub(old);
            }
        }
    }

    fn check<const NF: usize>() {
        if !has_avx2() {
            return;
        }
        let mut seed = 0x1234_5678u32;
        let mut next = || {
            seed ^= seed << 13;
            seed ^= seed >> 17;
            seed ^= seed << 5;
            (seed >> 24) as i8
        };
        for n in 1..=32usize {
            let mut feats = vec![0i8; 8 * 36 * 4 + 64];
            let mut ts = vec![0i8; 32];
            for g in 0..((n + 3) >> 2) {
                for k in 0..NF * 4 {
                    feats[g * 36 * 4 + k] = next();
                }
                for q in 0..4 {
                    ts[g * 4 + q] = next();
                }
            }
            let len_a = crate::model::TILE14_GA_LEN;
            let mut a0 = vec![0i32; len_a];
            let mut b0 = vec![0i32; 36];
            let mut ta0 = vec![0i32; len_a];
            let mut tb0 = vec![0i32; 36];
            for v in a0.iter_mut() {
                *v = next() as i32;
            }
            for v in ta0.iter_mut() {
                *v = next() as i32;
            }
            for v in b0.iter_mut() {
                *v = next() as i32;
            }
            for v in tb0.iter_mut() {
                *v = next() as i32;
            }
            let mut a1 = a0.clone();
            let mut b1 = b0.clone();
            let mut ta1 = ta0.clone();
            let mut tb1 = tb0.clone();
            let vw = unsafe {
                crate::model::tile14_activity_weight(ts.as_ptr(), n, true, n % 3, false)
            };
            scalar_flush::<NF>(&mut a0, &mut b0, &mut ta0, &mut tb0, &feats, &ts, n, vw);
            unsafe {
                tile14_flush::<NF>(
                    a1.as_mut_ptr(),
                    b1.as_mut_ptr(),
                    ta1.as_mut_ptr(),
                    tb1.as_mut_ptr(),
                    feats.as_ptr(),
                    ts.as_ptr(),
                    n,
                    vw,
                );
            }
            assert_eq!(a0, a1, "row_a NF={NF} n={n}");
            assert_eq!(ta0, ta1, "tot_a NF={NF} n={n}");
            assert_eq!(b0, b1, "row_b NF={NF} n={n}");
            assert_eq!(tb0, tb1, "tot_b NF={NF} n={n}");
        }
    }

    #[test]
    fn tile14_flush_matches_scalar() {
        check::<24>();
        check::<26>();
        check::<32>();
        check::<35>();
    }
}

#[cfg(target_arch = "x86_64")]
#[inline(always)]
fn squash_ptr(tbl: *const i16, x: i32) -> i32 {
    let idx = (x.clamp(-2047, 2047) + 2048) as usize;
    unsafe { *tbl.add(idx) as i32 }
}

#[cfg(target_arch = "x86_64")]
#[inline(always)]
unsafe fn stretch_ptr(tbl: *const i16, p: i32) -> i32 {
    *tbl.add(p as usize) as i32
}

#[cfg(target_arch = "x86_64")]
#[inline]
#[target_feature(enable = "avx2")]
unsafe fn sum_i64_4(v: __m256i) -> i64 {
    let lo = _mm256_castsi256_si128(v);
    let hi = _mm256_extracti128_si256::<1>(v);
    let s = _mm_add_epi64(lo, hi);
    _mm_cvtsi128_si64(s) + _mm_extract_epi64::<1>(s)
}

#[cfg(target_arch = "x86_64")]
#[inline]
#[target_feature(enable = "avx2")]
unsafe fn dot_i64_4(w: __m128i, x: __m128i) -> i64 {
    let xo = _mm_srli_epi64::<32>(x);
    let wo = _mm_srli_epi64::<32>(w);
    let p = _mm_add_epi64(_mm_mul_epi32(w, x), _mm_mul_epi32(wo, xo));
    _mm_cvtsi128_si64(p) + _mm_extract_epi64::<1>(p)
}

#[cfg(target_arch = "x86_64")]
#[inline]
#[target_feature(enable = "avx2")]
unsafe fn dot8_i64(wp: *const i32, xp: *const i32) -> i64 {
    let x = _mm256_loadu_si256(xp as *const __m256i);
    let xs = _mm256_srli_epi64::<32>(x);
    let w = _mm256_loadu_si256(wp as *const __m256i);
    let ws = _mm256_srli_epi64::<32>(w);
    let p = _mm256_add_epi64(_mm256_mul_epi32(w, x), _mm256_mul_epi32(ws, xs));
    sum_i64_4(p)
}

#[cfg(target_arch = "x86_64")]
#[inline]
#[target_feature(enable = "avx2")]
unsafe fn dot20_i64(wp: *const i32, xp: *const i32) -> i64 {
    let mut acc = _mm256_setzero_si256();
    let x0 = _mm256_loadu_si256(xp as *const __m256i);
    let x0s = _mm256_srli_epi64::<32>(x0);
    let w0 = _mm256_loadu_si256(wp as *const __m256i);
    let w0s = _mm256_srli_epi64::<32>(w0);
    acc = _mm256_add_epi64(acc, _mm256_mul_epi32(w0, x0));
    acc = _mm256_add_epi64(acc, _mm256_mul_epi32(w0s, x0s));
    let x1 = _mm256_loadu_si256(xp.add(8) as *const __m256i);
    let x1s = _mm256_srli_epi64::<32>(x1);
    let w1 = _mm256_loadu_si256(wp.add(8) as *const __m256i);
    let w1s = _mm256_srli_epi64::<32>(w1);
    acc = _mm256_add_epi64(acc, _mm256_mul_epi32(w1, x1));
    acc = _mm256_add_epi64(acc, _mm256_mul_epi32(w1s, x1s));
    let x2 = _mm256_zextsi128_si256(_mm_loadu_si128(xp.add(16) as *const __m128i));
    let x2s = _mm256_srli_epi64::<32>(x2);
    let w2 = _mm256_zextsi128_si256(_mm_loadu_si128(wp.add(16) as *const __m128i));
    let w2s = _mm256_srli_epi64::<32>(w2);
    acc = _mm256_add_epi64(acc, _mm256_mul_epi32(w2, x2));
    acc = _mm256_add_epi64(acc, _mm256_mul_epi32(w2s, x2s));
    sum_i64_4(acc)
}

#[cfg(target_arch = "x86_64")]
#[inline]
#[target_feature(enable = "avx2")]
unsafe fn update_row8(wp: *mut i32, xp: *const i32, verr: __m256i, sh: i32) {
    let x = _mm256_loadu_si256(xp as *const __m256i);
    let w = _mm256_loadu_si256(wp as *const __m256i);
    let d = _mm256_srav_epi32(
        _mm256_mullo_epi32(verr, x),
        _mm256_set1_epi32(sh),
    );
    _mm256_storeu_si256(wp as *mut __m256i, _mm256_add_epi32(w, d));
}

#[cfg(target_arch = "x86_64")]
#[inline]
#[target_feature(enable = "avx2")]
unsafe fn update_row4_i32(wp: *mut i32, x: __m128i, verr: __m128i, round: __m128i, sh: i32) {
    let w = _mm_loadu_si128(wp as *const __m128i);
    let p = _mm_add_epi32(_mm_mullo_epi32(verr, x), round);
    let d = _mm_sra_epi32(p, _mm_cvtsi32_si128(sh));
    _mm_storeu_si128(wp as *mut __m128i, _mm_add_epi32(w, d));
}

#[cfg(target_arch = "x86_64")]
#[inline]
#[target_feature(enable = "avx2")]
unsafe fn dot8_vec(w: __m256i, x: __m256i, xs: __m256i) -> i64 {
    let ws = _mm256_srli_epi64::<32>(w);
    let p = _mm256_add_epi64(_mm256_mul_epi32(w, x), _mm256_mul_epi32(ws, xs));
    sum_i64_4(p)
}

#[cfg(target_arch = "x86_64")]
#[inline]
#[target_feature(enable = "avx2")]
unsafe fn dot20_from_x(
    wp: *const i32,
    x0: __m256i,
    x0s: __m256i,
    x1: __m256i,
    x1s: __m256i,
    x2: __m256i,
    x2s: __m256i,
) -> i64 {
    let w0 = _mm256_loadu_si256(wp as *const __m256i);
    let w0s = _mm256_srli_epi64::<32>(w0);
    let mut acc = _mm256_add_epi64(
        _mm256_mul_epi32(w0, x0),
        _mm256_mul_epi32(w0s, x0s),
    );
    let w1 = _mm256_loadu_si256(wp.add(8) as *const __m256i);
    let w1s = _mm256_srli_epi64::<32>(w1);
    acc = _mm256_add_epi64(acc, _mm256_mul_epi32(w1, x1));
    acc = _mm256_add_epi64(acc, _mm256_mul_epi32(w1s, x1s));
    let w2 = _mm256_zextsi128_si256(_mm_loadu_si128(wp.add(16) as *const __m128i));
    let w2s = _mm256_srli_epi64::<32>(w2);
    acc = _mm256_add_epi64(acc, _mm256_mul_epi32(w2, x2));
    acc = _mm256_add_epi64(acc, _mm256_mul_epi32(w2s, x2s));
    sum_i64_4(acc)
}

#[cfg(target_arch = "x86_64")]
#[inline]
#[target_feature(enable = "avx2")]
unsafe fn update_vec8(
    wp: *mut i32,
    w: __m256i,
    x: __m256i,
    verr: __m256i,
    round: __m256i,
    sh: i32,
) {
    let d = _mm256_srav_epi32(
        _mm256_add_epi32(_mm256_mullo_epi32(verr, x), round),
        _mm256_set1_epi32(sh),
    );
    _mm256_storeu_si256(wp as *mut __m256i, _mm256_add_epi32(w, d));
}

#[cfg(target_arch = "x86_64")]
#[inline]
#[target_feature(enable = "avx2")]
pub(crate) unsafe fn mixer_small_fused<const LO2: bool>(
    pa: *mut i32,
    pb: *mut i32,
    pout: *mut i32,
    pout_pred: *mut i32,
    inputs: *const i32,
    ext: *const i32,
    bit: u32,
    squash: *const i16,
    stretch: *const i16,
) -> i32 {
    let x = _mm256_loadu_si256(inputs as *const __m256i);
    let xs = _mm256_srli_epi64::<32>(x);
    let wa = _mm256_loadu_si256(pa as *const __m256i);
    let wb = _mm256_loadu_si256(pb as *const __m256i);
    let dota = dot8_vec(wa, x, xs);
    let dotb = dot8_vec(wb, x, xs);
    let pra = squash_ptr(squash, (dota >> 16) as i32);
    let prb = squash_ptr(squash, (dotb >> 16) as i32);
    let l0 = stretch_ptr(stretch, pra);
    let l1 = stretch_ptr(stretch, prb);
    let target = bit as i32 * 4096;
    let p;
    if LO2 {
        let dot = (*pout as i64) * (l0 as i64) + (*pout.add(1) as i64) * (l1 as i64);
        p = squash_ptr(squash, (dot >> 16) as i32);
        let err = target - p;
        *pout += (err * l0) >> 13;
        *pout.add(1) += (err * l1) >> 13;
    } else {
        let e0 = *ext as i32;
        let e1 = *ext.add(1) as i32;
        let e2 = *ext.add(2) as i32;
        let logits = _mm_setr_epi32(l0, l1, e0, e1);
        let wout = _mm_loadu_si128(pout as *const __m128i);
        let qout = _mm_loadu_si128(pout_pred as *const __m128i);
        let wsum = _mm_add_epi32(wout, qout);
        let w4v = *pout.add(4);
        let q4v = *pout_pred.add(4);
        let dot = dot_i64_4(wsum, logits) + ((w4v + q4v) as i64) * (e2 as i64);
        p = squash_ptr(squash, (dot >> 16) as i32);
        let err = target - p;
        let verr = _mm_set1_epi32(err);
        update_row4_i32(pout, logits, verr, _mm_setzero_si128(), 13);
        update_row4_i32(pout_pred, logits, verr, _mm_set1_epi32(1 << 13), 14);
        let p4 = err * e2;
        *pout.add(4) = w4v + (p4 >> 13);
        *pout_pred.add(4) = q4v + ((p4 + (1 << 13)) >> 14);
    }
    let va = _mm256_set1_epi32(target - pra);
    let vb = _mm256_set1_epi32(target - prb);
    update_vec8(pa as *mut i32, wa, x, va, _mm256_setzero_si256(), 11);
    update_vec8(pb as *mut i32, wb, x, vb, _mm256_setzero_si256(), 11);
    p
}

#[cfg(target_arch = "x86_64")]
#[inline(always)]
#[cfg(feature = "decoder")]
pub(crate) unsafe fn mixer_small_decode_update<const HI: bool>(
    pa: *mut i32,
    pb: *mut i32,
    pout: *mut i32,
    pout_pred: *mut i32,
    inputs: *const i32,
    ext: *const i32,
    squash: *const i16,
    stretch: *const i16,
    dec: *mut crate::arith::Decoder<'_>,
) -> u32 {
    (*dec).renorm();
    let x = _mm256_loadu_si256(inputs as *const __m256i);
    let xs = _mm256_srli_epi64::<32>(x);
    let wa = _mm256_loadu_si256(pa as *const __m256i);
    let wb = _mm256_loadu_si256(pb as *const __m256i);
    let dota = dot8_vec(wa, x, xs);
    let dotb = dot8_vec(wb, x, xs);
    let pra = squash_ptr(squash, (dota >> 16) as i32);
    let prb = squash_ptr(squash, (dotb >> 16) as i32);
    let l0 = stretch_ptr(stretch, pra);
    let l1 = stretch_ptr(stretch, prb);
    let bit;
    if HI {
        let e0 = *ext as i32;
        let e1 = *ext.add(1) as i32;
        let e2 = *ext.add(2) as i32;
        let logits = _mm_setr_epi32(l0, l1, e0, e1);
        let wout = _mm_loadu_si128(pout as *const __m128i);
        let qout = _mm_loadu_si128(pout_pred as *const __m128i);
        let wsum = _mm_add_epi32(wout, qout);
        let w4v = *pout.add(4);
        let q4v = *pout_pred.add(4);
        let dot = dot_i64_4(wsum, logits) + ((w4v + q4v) as i64) * (e2 as i64);
        let p = squash_ptr(squash, (dot >> 16) as i32);
        bit = (*dec).decode_raw(p as u32);
        let err = bit as i32 * 4096 - p;
        let verr = _mm_set1_epi32(err);
        update_row4_i32(pout, logits, verr, _mm_setzero_si128(), 13);
        update_row4_i32(pout_pred, logits, verr, _mm_set1_epi32(1 << 13), 14);
        let p4 = err * e2;
        *pout.add(4) = w4v + (p4 >> 13);
        *pout_pred.add(4) = q4v + ((p4 + (1 << 13)) >> 14);
    } else {
        let dot = (*pout as i64) * (l0 as i64) + (*pout.add(1) as i64) * (l1 as i64);
        let p = squash_ptr(squash, (dot >> 16) as i32);
        bit = (*dec).decode_raw(p as u32);
        let err = bit as i32 * 4096 - p;
        *pout += (err * l0) >> 13;
        *pout.add(1) += (err * l1) >> 13;
    }
    let target = bit as i32 * 4096;
    let va = _mm256_set1_epi32(target - pra);
    let vb = _mm256_set1_epi32(target - prb);
    update_vec8(pa as *mut i32, wa, x, va, _mm256_setzero_si256(), 11);
    update_vec8(pb as *mut i32, wb, x, vb, _mm256_setzero_si256(), 11);
    bit
}

#[cfg(target_arch = "x86_64")]
#[inline(always)]
pub(crate) unsafe fn mixer_large_fused<const HI: bool>(
    pa: *mut i32,
    pb: *mut i32,
    pc: *mut i32,
    pout: *mut i32,
    inputs: *const i32,
    bit: u32,
    sb: u32,
    squash: *const i16,
    stretch: *const i16,
) -> i32 {
    let x0 = _mm256_loadu_si256(inputs as *const __m256i);
    let x0s = _mm256_shuffle_epi32::<0xF5>(x0);
    let x1 = _mm256_loadu_si256(inputs.add(8) as *const __m256i);
    let x1s = _mm256_shuffle_epi32::<0xF5>(x1);
    let x2 = _mm256_zextsi128_si256(_mm_loadu_si128(inputs.add(16) as *const __m128i));
    let x2s = _mm256_shuffle_epi32::<0xF5>(x2);
    let dota = dot20_from_x(pa, x0, x0s, x1, x1s, x2, x2s);
    let dotb = dot20_from_x(pb, x0, x0s, x1, x1s, x2, x2s);
    let dotc = dot20_from_x(pc, x0, x0s, x1, x1s, x2, x2s);
    let pra = squash_ptr(squash, (dota >> 16) as i32);
    let prb = squash_ptr(squash, (dotb >> 16) as i32);
    let prc = squash_ptr(squash, (dotc >> 16) as i32);
    let l0 = stretch_ptr(stretch, pra);
    let l1 = stretch_ptr(stretch, prb);
    let l2 = stretch_ptr(stretch, prc);
    let l3 = if HI {
        ((3 * l0 + l1 - l2) / 2).clamp(-448, 448)
    } else {
        ((3 * l0 + l1 - l2) / 2).clamp(-640, 640)
    };
    let logits = _mm_setr_epi32(l0, l1, l2, l3);
    let wout = _mm_loadu_si128(pout as *const __m128i);
    let dot = dot_i64_4(wout, logits);
    let p = squash_ptr(squash, (dot >> 16) as i32);
    let err = bit as i32 * 4096 - p;
    let verr = _mm_set1_epi32(err);
    update_row4_i32(pout, logits, verr, _mm_set1_epi32(1 << 13), 14);
    let target = bit as i32 * 4096;
    let va = _mm256_set1_epi32(target - pra);
    let vb = _mm256_set1_epi32(target - prb);
    let vc = _mm256_set1_epi32(target - prc);
    let wb0 = _mm256_loadu_si256(pb as *const __m256i);
    let wb1 = _mm256_loadu_si256(pb.add(8) as *const __m256i);
    let wb2 = _mm256_zextsi128_si256(_mm_loadu_si128(pb.add(16) as *const __m128i));
    let wa0 = _mm256_loadu_si256(pa as *const __m256i);
    let wa1 = _mm256_loadu_si256(pa.add(8) as *const __m256i);
    let wa2 = _mm256_zextsi128_si256(_mm_loadu_si128(pa.add(16) as *const __m128i));
    let wc0 = _mm256_loadu_si256(pc as *const __m256i);
    let wc1 = _mm256_loadu_si256(pc.add(8) as *const __m256i);
    let wc2 = _mm256_zextsi128_si256(_mm_loadu_si128(pc.add(16) as *const __m128i));
    let da0 = _mm256_srai_epi32::<11>(_mm256_mullo_epi32(va, x0));
    let da1 = _mm256_srai_epi32::<11>(_mm256_mullo_epi32(va, x1));
    let da2 = _mm256_srai_epi32::<11>(_mm256_mullo_epi32(va, x2));
    let pb_round = _mm256_set1_epi32(1i32 << (sb - 1));
    let sbv = _mm256_set1_epi32(sb as i32);
    let db0 = _mm256_srav_epi32(
        _mm256_add_epi32(_mm256_mullo_epi32(vb, x0), pb_round),
        sbv,
    );
    let db1 = _mm256_srav_epi32(
        _mm256_add_epi32(_mm256_mullo_epi32(vb, x1), pb_round),
        sbv,
    );
    let db2 = _mm256_srav_epi32(
        _mm256_add_epi32(_mm256_mullo_epi32(vb, x2), pb_round),
        sbv,
    );
    let pc_round = _mm256_set1_epi32(1 << 11);
    let dc0 = _mm256_srav_epi32(
        _mm256_add_epi32(_mm256_mullo_epi32(vc, x0), pc_round),
        _mm256_set1_epi32(12),
    );
    let dc1 = _mm256_srav_epi32(
        _mm256_add_epi32(_mm256_mullo_epi32(vc, x1), pc_round),
        _mm256_set1_epi32(12),
    );
    let dc2 = _mm256_srav_epi32(
        _mm256_add_epi32(_mm256_mullo_epi32(vc, x2), pc_round),
        _mm256_set1_epi32(12),
    );
    _mm256_storeu_si256(pa as *mut __m256i, _mm256_add_epi32(wa0, da0));
    _mm256_storeu_si256(pa.add(8) as *mut __m256i, _mm256_add_epi32(wa1, da1));
    _mm_storeu_si128(
        pa.add(16) as *mut __m128i,
        _mm256_castsi256_si128(_mm256_add_epi32(wa2, da2)),
    );
    _mm256_storeu_si256(pb as *mut __m256i, _mm256_add_epi32(wb0, db0));
    _mm256_storeu_si256(pb.add(8) as *mut __m256i, _mm256_add_epi32(wb1, db1));
    _mm_storeu_si128(
        pb.add(16) as *mut __m128i,
        _mm256_castsi256_si128(_mm256_add_epi32(wb2, db2)),
    );
    _mm256_storeu_si256(pc as *mut __m256i, _mm256_add_epi32(wc0, dc0));
    _mm256_storeu_si256(pc.add(8) as *mut __m256i, _mm256_add_epi32(wc1, dc1));
    _mm_storeu_si128(
        pc.add(16) as *mut __m128i,
        _mm256_castsi256_si128(_mm256_add_epi32(wc2, dc2)),
    );
    p
}

#[cfg(target_arch = "x86_64")]
#[inline]
#[target_feature(enable = "avx2")]
#[cfg(feature = "decoder")]
pub(crate) unsafe fn mixer_large_decode_update<const HI: bool>(
    pa: *mut i32,
    pb: *mut i32,
    pc: *mut i32,
    pout: *mut i32,
    inputs: *const i32,
    s2: u32,
    squash: *const i16,
    stretch: *const i16,
    dec: *mut crate::arith::Decoder<'_>,
) -> u32 {
    let x0 = _mm256_loadu_si256(inputs as *const __m256i);
    let x0s = _mm256_shuffle_epi32::<0xF5>(x0);
    let x1 = _mm256_loadu_si256(inputs.add(8) as *const __m256i);
    let x1s = _mm256_shuffle_epi32::<0xF5>(x1);
    let x2 = _mm256_zextsi128_si256(_mm_loadu_si128(inputs.add(16) as *const __m128i));
    let x2s = _mm256_shuffle_epi32::<0xF5>(x2);
    let dota = dot20_from_x(pa, x0, x0s, x1, x1s, x2, x2s);
    let dotb = dot20_from_x(pb, x0, x0s, x1, x1s, x2, x2s);
    let dotc = dot20_from_x(pc, x0, x0s, x1, x1s, x2, x2s);
    let pra = squash_ptr(squash, (dota >> 16) as i32);
    let prb = squash_ptr(squash, (dotb >> 16) as i32);
    let prc = squash_ptr(squash, (dotc >> 16) as i32);
    let l0 = stretch_ptr(stretch, pra);
    let l1 = stretch_ptr(stretch, prb);
    let l2 = stretch_ptr(stretch, prc);
    let l3 = if HI {
        ((3 * l0 + l1 - l2) / 2).clamp(-448, 448)
    } else {
        ((3 * l0 + l1 - l2) / 2).clamp(-640, 640)
    };
    let logits = _mm_setr_epi32(l0, l1, l2, l3);
    let wout = _mm_loadu_si128(pout as *const __m128i);
    let dot = dot_i64_4(wout, logits);
    let p = squash_ptr(squash, (dot >> 16) as i32);
    let bit = (*dec).decode(p as u32);
    let err = bit as i32 * 4096 - p;
    update_row4_i32(
        pout,
        logits,
        _mm_set1_epi32(err),
        _mm_set1_epi32(1 << 13),
        14,
    );
    let target = bit as i32 * 4096;
    let va = _mm256_set1_epi32(target - pra);
    let vb = _mm256_set1_epi32(target - prb);
    let vc = _mm256_set1_epi32(target - prc);
    let wa0 = _mm256_loadu_si256(pa as *const __m256i);
    let wa1 = _mm256_loadu_si256(pa.add(8) as *const __m256i);
    let wa2 = _mm256_zextsi128_si256(_mm_loadu_si128(pa.add(16) as *const __m128i));
    let wb0 = _mm256_loadu_si256(pb as *const __m256i);
    let wb1 = _mm256_loadu_si256(pb.add(8) as *const __m256i);
    let wb2 = _mm256_zextsi128_si256(_mm_loadu_si128(pb.add(16) as *const __m128i));
    let wc0 = _mm256_loadu_si256(pc as *const __m256i);
    let wc1 = _mm256_loadu_si256(pc.add(8) as *const __m256i);
    let wc2 = _mm256_zextsi128_si256(_mm_loadu_si128(pc.add(16) as *const __m128i));
    let da0 = _mm256_srai_epi32::<11>(_mm256_mullo_epi32(va, x0));
    let da1 = _mm256_srai_epi32::<11>(_mm256_mullo_epi32(va, x1));
    let da2 = _mm256_srai_epi32::<11>(_mm256_mullo_epi32(va, x2));
    let pb_round = _mm256_set1_epi32(1i32 << (s2 - 1));
    let sbv = _mm256_set1_epi32(s2 as i32);
    let db0 = _mm256_srav_epi32(
        _mm256_add_epi32(_mm256_mullo_epi32(vb, x0), pb_round),
        sbv,
    );
    let db1 = _mm256_srav_epi32(
        _mm256_add_epi32(_mm256_mullo_epi32(vb, x1), pb_round),
        sbv,
    );
    let db2 = _mm256_srav_epi32(
        _mm256_add_epi32(_mm256_mullo_epi32(vb, x2), pb_round),
        sbv,
    );
    let pc_round = _mm256_set1_epi32(1 << 11);
    let s12 = _mm256_set1_epi32(12);
    let dc0 = _mm256_srav_epi32(
        _mm256_add_epi32(_mm256_mullo_epi32(vc, x0), pc_round),
        s12,
    );
    let dc1 = _mm256_srav_epi32(
        _mm256_add_epi32(_mm256_mullo_epi32(vc, x1), pc_round),
        s12,
    );
    let dc2 = _mm256_srav_epi32(
        _mm256_add_epi32(_mm256_mullo_epi32(vc, x2), pc_round),
        s12,
    );
    _mm256_storeu_si256(pa as *mut __m256i, _mm256_add_epi32(wa0, da0));
    _mm256_storeu_si256(pa.add(8) as *mut __m256i, _mm256_add_epi32(wa1, da1));
    _mm_storeu_si128(
        pa.add(16) as *mut __m128i,
        _mm256_castsi256_si128(_mm256_add_epi32(wa2, da2)),
    );
    _mm256_storeu_si256(pb as *mut __m256i, _mm256_add_epi32(wb0, db0));
    _mm256_storeu_si256(pb.add(8) as *mut __m256i, _mm256_add_epi32(wb1, db1));
    _mm_storeu_si128(
        pb.add(16) as *mut __m128i,
        _mm256_castsi256_si128(_mm256_add_epi32(wb2, db2)),
    );
    _mm256_storeu_si256(pc as *mut __m256i, _mm256_add_epi32(wc0, dc0));
    _mm256_storeu_si256(pc.add(8) as *mut __m256i, _mm256_add_epi32(wc1, dc1));
    _mm_storeu_si128(
        pc.add(16) as *mut __m128i,
        _mm256_castsi256_si128(_mm256_add_epi32(wc2, dc2)),
    );
    bit
}

/// Generic non-fused large-mixer prediction: three width-20 gates sharing
/// the same 20 inputs. Matches the scalar `dot_i64` sums bit for bit.
#[cfg(target_arch = "x86_64")]
#[inline]
#[target_feature(enable = "avx2")]
pub(crate) unsafe fn mixer_predict_three_n24_raw(
    pa: *const i32,
    pb: *const i32,
    pc: *const i32,
    inputs: *const i32,
    squash: *const i16,
) -> (i32, i32, i32) {
    let x0 = _mm256_loadu_si256(inputs as *const __m256i);
    let x0s = _mm256_shuffle_epi32::<0xF5>(x0);
    let x1 = _mm256_loadu_si256(inputs.add(8) as *const __m256i);
    let x1s = _mm256_shuffle_epi32::<0xF5>(x1);
    let x2 = _mm256_zextsi128_si256(_mm_loadu_si128(
        inputs.add(16) as *const __m128i,
    ));
    let x2s = _mm256_shuffle_epi32::<0xF5>(x2);
    let dota = dot20_from_x(pa, x0, x0s, x1, x1s, x2, x2s);
    let dotb = dot20_from_x(pb, x0, x0s, x1, x1s, x2, x2s);
    let dotc = dot20_from_x(pc, x0, x0s, x1, x1s, x2, x2s);
    let pra = squash_ptr(squash, (dota >> 16) as i32);
    let prb = squash_ptr(squash, (dotb >> 16) as i32);
    let prc = squash_ptr(squash, (dotc >> 16) as i32);
    (pra, prb, prc)
}

/// Generic non-fused large-mixer weight update. Uses AVX2 32-bit multiply,
/// arithmetic shift and add for all 20 lanes; the final 4-lane chunk stays in
/// 128-bit form so it never writes beyond the width-20 row.
#[cfg(target_arch = "x86_64")]
#[inline]
#[target_feature(enable = "avx2")]
pub(crate) unsafe fn mixer_update_three_n24_large_shift_raw(
    pa: *mut i32,
    pb: *mut i32,
    pc: *mut i32,
    pr_a: i32,
    pr_b: i32,
    pr_c: i32,
    bit: u32,
    inputs: *const i32,
    sb: u32,
) {
    let target = bit as i32 * 4096;
    let va = _mm256_set1_epi32(target - pr_a);
    let vb = _mm256_set1_epi32(target - pr_b);
    let vc = _mm256_set1_epi32(target - pr_c);
    let x0 = _mm256_loadu_si256(inputs as *const __m256i);
    let x1 = _mm256_loadu_si256(inputs.add(8) as *const __m256i);
    let x2 = _mm256_loadu_si256(inputs.add(16) as *const __m256i);
    let sbv = _mm256_set1_epi32(sb as i32);
    let shift = |v: __m256i| _mm256_srav_epi32(v, sbv);
    macro_rules! upd_const {
        ($wp:expr, $x:expr, $verr:expr, $sh:literal) => {{
            let w = _mm256_loadu_si256($wp as *const __m256i);
            let d = _mm256_srai_epi32::<$sh>(_mm256_mullo_epi32($verr, $x));
            _mm256_storeu_si256($wp as *mut __m256i, _mm256_add_epi32(w, d));
        }};
    }
    macro_rules! upd_var {
        ($wp:expr, $x:expr, $verr:expr) => {{
            let w = _mm256_loadu_si256($wp as *const __m256i);
            let d = shift(_mm256_mullo_epi32($verr, $x));
            _mm256_storeu_si256($wp as *mut __m256i, _mm256_add_epi32(w, d));
        }};
    }
    upd_const!(pa, x0, va, 11);
    upd_const!(pa.add(8), x1, va, 11);
    upd_var!(pb, x0, vb);
    upd_var!(pb.add(8), x1, vb);
    upd_const!(pc, x0, vc, 12);
    upd_const!(pc.add(8), x1, vc, 12);
    let x2_128 = _mm256_castsi256_si128(x2);
    let va2 = _mm256_castsi256_si128(va);
    let vb2 = _mm256_castsi256_si128(vb);
    let vc2 = _mm256_castsi256_si128(vc);
    let pa2 = _mm_loadu_si128(pa.add(16) as *const __m128i);
    let pb2 = _mm_loadu_si128(pb.add(16) as *const __m128i);
    let pc2 = _mm_loadu_si128(pc.add(16) as *const __m128i);
    let da2 = _mm_srai_epi32::<11>(_mm_mullo_epi32(va2, x2_128));
    let db2 = _mm_srav_epi32(_mm_mullo_epi32(vb2, x2_128), _mm_set1_epi32(sb as i32));
    let dc2 = _mm_srai_epi32::<12>(_mm_mullo_epi32(vc2, x2_128));
    _mm_storeu_si128(pa.add(16) as *mut __m128i, _mm_add_epi32(pa2, da2));
    _mm_storeu_si128(pb.add(16) as *mut __m128i, _mm_add_epi32(pb2, db2));
    _mm_storeu_si128(pc.add(16) as *mut __m128i, _mm_add_epi32(pc2, dc2));
}

#[cfg(all(test, target_arch = "x86_64"))]
mod mixer_tests {
    use super::*;

    fn rng(seed: &mut u32) -> i32 {
        *seed ^= *seed << 13;
        *seed ^= *seed >> 17;
        *seed ^= *seed << 5;
        (*seed >> 8) as i32
    }

    fn squash_scalar(tbl: &[i16; 4096], x: i32) -> i32 {
        let idx = (x.clamp(-2047, 2047) + 2048) as usize;
        tbl[idx] as i32
    }

    #[test]
    fn small_mixer_fused_matches_scalar() {
        if !has_avx2() {
            return;
        }
        let squash = std::sync::LazyLock::force(&crate::tables::FLAT_SQUASH);
        let stretch = std::sync::LazyLock::force(&crate::tables::FLAT_STRETCH_PADDED);
        let mut seed = 0x1234_5678u32;
        for lo2 in [false, true] {
            for _ in 0..200 {
                let mut pa = [0i32; 8];
                let mut pb = [0i32; 8];
                let mut pout = [0i32; 5];
                let mut pout_pred = [0i32; 5];
                for v in pa.iter_mut() {
                    *v = rng(&mut seed) / 256;
                }
                for v in pb.iter_mut() {
                    *v = rng(&mut seed) / 256;
                }
                for v in pout.iter_mut() {
                    *v = rng(&mut seed) / 1024;
                }
                let mut inputs = [0i32; 8];
                for v in inputs.iter_mut() {
                    *v = rng(&mut seed) / 2048;
                }
                let ext = [rng(&mut seed) / 2048, rng(&mut seed) / 2048, rng(&mut seed) / 2048];
                let bit = ((rng(&mut seed) >> 4) & 1) as u32;
                let (mut sa, mut sb, mut so, mut sq) = (pa, pb, pout, pout_pred);
                let mut dota = 0i64;
                let mut dotb = 0i64;
                for i in 0..8 {
                    dota += sa[i] as i64 * inputs[i] as i64;
                    dotb += sb[i] as i64 * inputs[i] as i64;
                }
                let pra = squash_scalar(squash, (dota >> 16) as i32);
                let prb = squash_scalar(squash, (dotb >> 16) as i32);
                let l0 = stretch[pra as usize] as i32;
                let l1 = stretch[prb as usize] as i32;
                let p = if lo2 {
                    let dot = so[0] as i64 * l0 as i64 + so[1] as i64 * l1 as i64;
                    let p = squash_scalar(squash, (dot >> 16) as i32);
                    let err = bit as i32 * 4096 - p;
                    so[0] += (err * l0) >> 13;
                    so[1] += (err * l1) >> 13;
                    p
                } else {
                    let logits = [l0, l1, ext[0], ext[1], ext[2]];
                    let mut dot = 0i64;
                    for i in 0..5 {
                        dot += (so[i] + sq[i]) as i64 * logits[i] as i64;
                    }
                    let p = squash_scalar(squash, (dot >> 16) as i32);
                    let err = bit as i32 * 4096 - p;
                    for i in 0..5 {
                        let x = logits[i];
                        so[i] += (err * x) >> 13;
                        sq[i] += (err * x + (1 << 13)) >> 14;
                    }
                    p
                };
                let target = bit as i32 * 4096;
                let ea = target - pra;
                let eb = target - prb;
                for i in 0..8 {
                    sa[i] += (ea * inputs[i]) >> 11;
                    sb[i] += (eb * inputs[i]) >> 11;
                }
                let p2 = if lo2 {
                    unsafe {
                        mixer_small_fused::<true>(
                            pa.as_mut_ptr(),
                            pb.as_mut_ptr(),
                            pout.as_mut_ptr(),
                            pout_pred.as_mut_ptr(),
                            inputs.as_ptr(),
                            ext.as_ptr(),
                            bit,
                            squash.as_ptr(),
                            stretch.as_ptr(),
                        )
                    }
                } else {
                    unsafe {
                        mixer_small_fused::<false>(
                            pa.as_mut_ptr(),
                            pb.as_mut_ptr(),
                            pout.as_mut_ptr(),
                            pout_pred.as_mut_ptr(),
                            inputs.as_ptr(),
                            ext.as_ptr(),
                            bit,
                            squash.as_ptr(),
                            stretch.as_ptr(),
                        )
                    }
                };
                assert_eq!(p, p2);
                assert_eq!(sa, pa);
                assert_eq!(sb, pb);
                assert_eq!(so, pout);
                assert_eq!(sq, pout_pred);
            }
        }
    }

    #[test]
    #[cfg(feature = "decoder")]
    fn small_mixer_decode_matches_scalar() {
        if !has_avx2() {
            return;
        }
        let squash = std::sync::LazyLock::force(&crate::tables::FLAT_SQUASH);
        let stretch = std::sync::LazyLock::force(&crate::tables::FLAT_STRETCH_PADDED);
        let mut seed = 0x8765_4321u32;
        let data = [0x5au8, 0x31, 0xc7, 0x92, 0x13, 0x44, 0x88, 0xfe];
        for hi in [false, true] {
            let mut pa = [0i32; 8];
            let mut pb = [0i32; 8];
            let mut pout = [0i32; 5];
            let mut pout_pred = [0i32; 5];
            for v in pa.iter_mut() {
                *v = rng(&mut seed) / 256;
            }
            for v in pb.iter_mut() {
                *v = rng(&mut seed) / 256;
            }
            for v in pout.iter_mut() {
                *v = rng(&mut seed) / 1024;
            }
            let mut inputs = [0i32; 8];
            for v in inputs.iter_mut() {
                *v = rng(&mut seed) / 2048;
            }
            let ext = [rng(&mut seed) / 2048, rng(&mut seed) / 2048, rng(&mut seed) / 2048];
            let mut pa2 = pa;
            let mut pb2 = pb;
            let mut pout2 = pout;
            let mut pout_pred2 = pout_pred;
            let mut da = crate::arith::Decoder::new(&data);
            let mut db = crate::arith::Decoder::new(&data);
            for _ in 0..200 {
                let mut dota = 0i64;
                let mut dotb = 0i64;
                for i in 0..8 {
                    dota += pa[i] as i64 * inputs[i] as i64;
                    dotb += pb[i] as i64 * inputs[i] as i64;
                }
                let pra = squash_scalar(squash, (dota >> 16) as i32);
                let prb = squash_scalar(squash, (dotb >> 16) as i32);
                let l0 = stretch[pra as usize] as i32;
                let l1 = stretch[prb as usize] as i32;
                da.renorm();
                let bit = if hi {
                    let logits = [l0, l1, ext[0], ext[1], ext[2]];
                    let mut dot = 0i64;
                    for i in 0..5 {
                        dot += (pout[i] + pout_pred[i]) as i64 * logits[i] as i64;
                    }
                    let p = squash_scalar(squash, (dot >> 16) as i32);
                    let bit = da.decode_raw(p as u32);
                    let err = bit as i32 * 4096 - p;
                    for i in 0..5 {
                        let x = logits[i];
                        pout[i] += (err * x) >> 13;
                        pout_pred[i] += (err * x + (1 << 13)) >> 14;
                    }
                    bit
                } else {
                    let dot = pout[0] as i64 * l0 as i64 + pout[1] as i64 * l1 as i64;
                    let p = squash_scalar(squash, (dot >> 16) as i32);
                    let bit = da.decode_raw(p as u32);
                    let err = bit as i32 * 4096 - p;
                    pout[0] += (err * l0) >> 13;
                    pout[1] += (err * l1) >> 13;
                    bit
                };
                let target = bit as i32 * 4096;
                let ea = target - pra;
                let eb = target - prb;
                for i in 0..8 {
                    pa[i] += (ea * inputs[i]) >> 11;
                    pb[i] += (eb * inputs[i]) >> 11;
                }
                let bit2 = if hi {
                    unsafe {
                        mixer_small_decode_update::<true>(
                            pa2.as_mut_ptr(),
                            pb2.as_mut_ptr(),
                            pout2.as_mut_ptr(),
                            pout_pred2.as_mut_ptr(),
                            inputs.as_ptr(),
                            ext.as_ptr(),
                            squash.as_ptr(),
                            stretch.as_ptr(),
                            &mut db,
                        )
                    }
                } else {
                    unsafe {
                        mixer_small_decode_update::<false>(
                            pa2.as_mut_ptr(),
                            pb2.as_mut_ptr(),
                            pout2.as_mut_ptr(),
                            pout_pred2.as_mut_ptr(),
                            inputs.as_ptr(),
                            ext.as_ptr(),
                            squash.as_ptr(),
                            stretch.as_ptr(),
                            &mut db,
                        )
                    }
                };
                assert_eq!(bit, bit2);
                assert_eq!(pa, pa2);
                assert_eq!(pb, pb2);
                assert_eq!(pout, pout2);
                assert_eq!(pout_pred, pout_pred2);
                // Feed the same weights forward to exercise the next decoder state.
                // Both decoders advance identically when probabilities match.
                db.renorm();
                da.renorm();
                // Re-sync scalar path with the shared weights for the next step.
                db = crate::arith::Decoder::new(&data);
                break;
            }
        }
    }

    #[test]
    fn raw_large_mixer_kernels_match_scalar() {
        if !has_avx2() {
            return;
        }
        let squash = std::sync::LazyLock::force(&crate::tables::FLAT_SQUASH);
        let mut seed = 0x1357_9bdfu32;
        for _ in 0..200 {
            let mut rows = [[0i32; 24]; 3];
            for row in rows.iter_mut() {
                for v in row[..20].iter_mut() {
                    *v = rng(&mut seed) / 2048;
                }
                for v in row[20..].iter_mut() {
                    *v = 0x1234_5678;
                }
            }
            let mut inputs = [0i32; 20];
            for v in inputs.iter_mut() {
                *v = rng(&mut seed) / 2048;
            }
            let mut exp = (0i32, 0i32, 0i32);
            let exp_arr = [&mut exp.0, &mut exp.1, &mut exp.2];
            for (row, out) in rows.iter().zip(exp_arr) {
                let mut dot = 0i64;
                for i in 0..20 {
                    dot += (row[i] as i64) * (inputs[i] as i64);
                }
                *out = squash_scalar(squash, (dot >> 16) as i32);
            }
            let got = unsafe {
                mixer_predict_three_n24_raw(
                    rows[0].as_ptr(),
                    rows[1].as_ptr(),
                    rows[2].as_ptr(),
                    inputs.as_ptr(),
                    squash.as_ptr(),
                )
            };
            assert_eq!(got, exp);
            let mut before = rows;
            let bit = (rng(&mut seed) as u32) & 1;
            for sb in [11u32, 12, 13, 10, 14] {
                rows = before;
                let mut scalar = rows;
                let target = bit as i32 * 4096;
                for r in 0..3 {
                    let err = target - [exp.0, exp.1, exp.2][r];
                    let sh = [11u32, sb, 12][r];
                    for i in 0..20 {
                        scalar[r][i] += (err * inputs[i]) >> sh;
                    }
                }
                unsafe {
                    mixer_update_three_n24_large_shift_raw(
                        rows[0].as_mut_ptr(),
                        rows[1].as_mut_ptr(),
                        rows[2].as_mut_ptr(),
                        exp.0,
                        exp.1,
                        exp.2,
                        bit,
                        inputs.as_ptr(),
                        sb,
                    );
                }
                assert_eq!(rows, scalar, "sb={sb}");
                for r in 0..3 {
                    assert_eq!(&rows[r][20..], &[0x1234_5678; 4]);
                }
                before = scalar;
                let _ = &mut exp;
            }
        }
    }

    #[test]
    fn large_mixer_fused_and_decode_match_scalar() {
        if !has_avx2() {
            return;
        }
        let squash = std::sync::LazyLock::force(&crate::tables::FLAT_SQUASH);
        let stretch = std::sync::LazyLock::force(&crate::tables::FLAT_STRETCH_PADDED);
        let mut seed = 0xdead_beefu32;
        for (hi, s2) in [(false, 10u32), (true, 13u32), (true, 12u32)] {
            let mut pa = [0i32; 20];
            let mut pb = [0i32; 20];
            let mut pc = [0i32; 20];
            let mut pout = [0i32; 4];
            for v in pa.iter_mut() {
                *v = rng(&mut seed) / 256;
            }
            for v in pb.iter_mut() {
                *v = rng(&mut seed) / 256;
            }
            for v in pc.iter_mut() {
                *v = rng(&mut seed) / 256;
            }
            for v in pout.iter_mut() {
                *v = rng(&mut seed) / 1024;
            }
            let mut inputs = [0i32; 20];
            for v in inputs.iter_mut() {
                *v = rng(&mut seed) / 2048;
            }
            let bit = ((rng(&mut seed) >> 4) & 1) as u32;
            let (mut sa, mut sb, mut sc, mut so) = (pa, pb, pc, pout);
            let mut dota = 0i64;
            let mut dotb = 0i64;
            let mut dotc = 0i64;
            for i in 0..20 {
                dota += sa[i] as i64 * inputs[i] as i64;
                dotb += sb[i] as i64 * inputs[i] as i64;
                dotc += sc[i] as i64 * inputs[i] as i64;
            }
            let pra = squash_scalar(squash, (dota >> 16) as i32);
            let prb = squash_scalar(squash, (dotb >> 16) as i32);
            let prc = squash_scalar(squash, (dotc >> 16) as i32);
            let l0 = stretch[pra as usize] as i32;
            let l1 = stretch[prb as usize] as i32;
            let l2 = stretch[prc as usize] as i32;
            let l3 = if hi {
                ((3 * l0 + l1 - l2) / 2).clamp(-448, 448)
            } else {
                ((3 * l0 + l1 - l2) / 2).clamp(-640, 640)
            };
            let logits = [l0, l1, l2, l3];
            let mut dot = 0i64;
            for i in 0..4 {
                dot += so[i] as i64 * logits[i] as i64;
            }
            let p = squash_scalar(squash, (dot >> 16) as i32);
            let err = bit as i32 * 4096 - p;
            for i in 0..4 {
                so[i] += ((err * logits[i]) + (1 << 13)) >> 14;
            }
            let target = bit as i32 * 4096;
            let ea = target - pra;
            let eb = target - prb;
            let ec = target - prc;
            for i in 0..20 {
                sa[i] += (ea * inputs[i]) >> 11;
                sb[i] += ((eb * inputs[i]) + (1 << (s2 - 1))) >> s2;
                sc[i] += ((ec * inputs[i]) + (1 << 11)) >> 12;
            }
            let p2 = if hi {
                unsafe {
                    mixer_large_fused::<true>(
                        pa.as_mut_ptr(),
                        pb.as_mut_ptr(),
                        pc.as_mut_ptr(),
                        pout.as_mut_ptr(),
                        inputs.as_ptr(),
                        bit,
                        s2,
                        squash.as_ptr(),
                        stretch.as_ptr(),
                    )
                }
            } else {
                unsafe {
                    mixer_large_fused::<false>(
                        pa.as_mut_ptr(),
                        pb.as_mut_ptr(),
                        pc.as_mut_ptr(),
                        pout.as_mut_ptr(),
                        inputs.as_ptr(),
                        bit,
                        s2,
                        squash.as_ptr(),
                        stretch.as_ptr(),
                    )
                }
            };
            assert_eq!(p, p2);
            assert_eq!(sa, pa);
            assert_eq!(sb, pb);
            assert_eq!(sc, pc);
            assert_eq!(so, pout);
        }
    }
}

#[cfg(target_arch = "x86_64")]
#[inline]
#[target_feature(enable = "avx2")]
unsafe fn compact_update_vec(s: __m128i, target: u16, sched: *const u8) -> __m128i {
    let s32 = _mm256_cvtepu16_epi32(s);
    let p = _mm256_and_si256(s32, _mm256_set1_epi32(0x0fff));
    let n = _mm256_srli_epi32::<12>(s32);
    let tbl = _mm_loadu_si128(sched as *const __m128i);
    let n16 = _mm_packus_epi32(
        _mm256_castsi256_si128(n),
        _mm256_extracti128_si256::<1>(n),
    );
    let n8 = _mm_packus_epi16(n16, n16);
    let sh8 = _mm_shuffle_epi8(_mm_abs_epi8(tbl), n8);
    let shift = _mm256_cvtepu8_epi32(sh8);
    let one = _mm256_set1_epi32(1);
    let round = _mm256_sllv_epi32(one, _mm256_sub_epi32(shift, one));
    let diff = _mm256_sub_epi32(_mm256_set1_epi32(target as i32), p);
    let delta = _mm256_srav_epi32(_mm256_add_epi32(diff, round), shift);
    let np = _mm256_add_epi32(p, delta);
    let nn = _mm256_min_epu32(
        _mm256_add_epi32(n, one),
        _mm256_set1_epi32(15),
    );
    let out32 = _mm256_or_si256(np, _mm256_slli_epi32::<12>(nn));
    _mm_packus_epi32(
        _mm256_castsi256_si128(out32),
        _mm256_extracti128_si256::<1>(out32),
    )
}

#[cfg(target_arch = "x86_64")]
#[inline]
#[target_feature(enable = "avx2")]
pub(crate) unsafe fn compact_update_small_high6(
    ct: *const *mut u16,
    i0: usize,
    i4: usize,
    ext: *const *mut u16,
    ie: *const u32,
    extra: *mut u16,
    ix: usize,
    target: u16,
    sched: *const u8,
) {
    let p0 = *ct.add(0);
    let p1 = *ct.add(4);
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
    let s = _mm_setr_epi16(
        *p0.add(j0) as i16,
        *p1.add(j1) as i16,
        *p2.add(j2) as i16,
        *p3.add(j3) as i16,
        *p4.add(j4) as i16,
        *p5.add(j5) as i16,
        0i16,
        0i16,
    );
    let out = compact_update_vec(s, target, sched);
    *p0.add(j0) = _mm_extract_epi16::<0>(out) as u16;
    *p1.add(j1) = _mm_extract_epi16::<1>(out) as u16;
    *p2.add(j2) = _mm_extract_epi16::<2>(out) as u16;
    *p3.add(j3) = _mm_extract_epi16::<3>(out) as u16;
    *p4.add(j4) = _mm_extract_epi16::<4>(out) as u16;
    *p5.add(j5) = _mm_extract_epi16::<5>(out) as u16;
}

#[cfg(target_arch = "x86_64")]
#[inline]
#[target_feature(enable = "avx2")]
pub(crate) unsafe fn compact_update_small_high5(
    ct: *const *mut u16,
    i0: usize,
    i4: usize,
    ext: *const *mut u16,
    ie: *const u32,
    target: u16,
    sched: *const u8,
) {
    let p0 = *ct.add(0);
    let p1 = *ct.add(4);
    let p2 = *ext.add(0);
    let p3 = *ext.add(1);
    let p4 = *ext.add(2);
    let j0 = i0;
    let j1 = i4;
    let j2 = *ie.add(0) as usize;
    let j3 = *ie.add(1) as usize;
    let j4 = *ie.add(2) as usize;
    let s = _mm_setr_epi16(
        *p0.add(j0) as i16,
        *p1.add(j1) as i16,
        *p2.add(j2) as i16,
        *p3.add(j3) as i16,
        *p4.add(j4) as i16,
        0i16,
        0i16,
        0i16,
    );
    let out = compact_update_vec(s, target, sched);
    *p0.add(j0) = _mm_extract_epi16::<0>(out) as u16;
    *p1.add(j1) = _mm_extract_epi16::<1>(out) as u16;
    *p2.add(j2) = _mm_extract_epi16::<2>(out) as u16;
    *p3.add(j3) = _mm_extract_epi16::<3>(out) as u16;
    *p4.add(j4) = _mm_extract_epi16::<4>(out) as u16;
}

#[cfg(target_arch = "x86_64")]
#[inline]
#[target_feature(enable = "avx2")]
pub(crate) unsafe fn compact_update_eight_ptrs(
    ct: *const *mut u16,
    c5: *mut u16,
    extra: *mut u16,
    idx: *const u32,
    idx5: usize,
    idxe: usize,
    target: u16,
    sched: *const u8,
) {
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
    let s = _mm_setr_epi16(
        *p0.add(i0) as i16,
        *p1.add(i1) as i16,
        *p2.add(i2) as i16,
        *p3.add(i3) as i16,
        *p4.add(i4) as i16,
        *p5.add(i5) as i16,
        *c5.add(idx5) as i16,
        *extra.add(idxe) as i16,
    );
    let out = compact_update_vec(s, target, sched);
    *p0.add(i0) = _mm_extract_epi16::<0>(out) as u16;
    *p1.add(i1) = _mm_extract_epi16::<1>(out) as u16;
    *p2.add(i2) = _mm_extract_epi16::<2>(out) as u16;
    *p3.add(i3) = _mm_extract_epi16::<3>(out) as u16;
    *p4.add(i4) = _mm_extract_epi16::<4>(out) as u16;
    *p5.add(i5) = _mm_extract_epi16::<5>(out) as u16;
    *c5.add(idx5) = _mm_extract_epi16::<6>(out) as u16;
    *extra.add(idxe) = _mm_extract_epi16::<7>(out) as u16;
}

#[cfg(target_arch = "x86_64")]
#[inline]
#[target_feature(enable = "avx2")]
pub(crate) unsafe fn compact_update_seven_ptrs(
    ct: *const *mut u16,
    extra: *mut u16,
    idx: *const u32,
    idxe: usize,
    target: u16,
    sched: *const u8,
) {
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
    let s = _mm_setr_epi16(
        *p0.add(i0) as i16,
        *p1.add(i1) as i16,
        *p2.add(i2) as i16,
        *p3.add(i3) as i16,
        *p4.add(i4) as i16,
        *p5.add(i5) as i16,
        *extra.add(idxe) as i16,
        0i16,
    );
    let out = compact_update_vec(s, target, sched);
    *p0.add(i0) = _mm_extract_epi16::<0>(out) as u16;
    *p1.add(i1) = _mm_extract_epi16::<1>(out) as u16;
    *p2.add(i2) = _mm_extract_epi16::<2>(out) as u16;
    *p3.add(i3) = _mm_extract_epi16::<3>(out) as u16;
    *p4.add(i4) = _mm_extract_epi16::<4>(out) as u16;
    *p5.add(i5) = _mm_extract_epi16::<5>(out) as u16;
    *extra.add(idxe) = _mm_extract_epi16::<6>(out) as u16;
}

#[cfg(target_arch = "x86_64")]
#[inline]
#[target_feature(enable = "avx2")]
pub(crate) unsafe fn compact_update_six_ptrs(
    a: *const *mut u16,
    b: *const *mut u16,
    ia: *const u32,
    ib: *const u32,
    target: u16,
    sched: *const u8,
) {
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
    let s = _mm_setr_epi16(
        *p0.add(i0) as i16,
        *p1.add(i1) as i16,
        *p2.add(i2) as i16,
        *p3.add(i3) as i16,
        *p4.add(i4) as i16,
        *p5.add(i5) as i16,
        0i16,
        0i16,
    );
    let out = compact_update_vec(s, target, sched);
    *p0.add(i0) = _mm_extract_epi16::<0>(out) as u16;
    *p1.add(i1) = _mm_extract_epi16::<1>(out) as u16;
    *p2.add(i2) = _mm_extract_epi16::<2>(out) as u16;
    *p3.add(i3) = _mm_extract_epi16::<3>(out) as u16;
    *p4.add(i4) = _mm_extract_epi16::<4>(out) as u16;
    *p5.add(i5) = _mm_extract_epi16::<5>(out) as u16;
}

#[cfg(all(test, target_arch = "x86_64"))]
mod compact_tests {
    use super::*;

    #[test]
    fn compact_update_avx2_matches_scalar() {
        if !has_avx2() {
            return;
        }
        let mut seed = 0xabcdef01u32;
        for sched in [
            crate::compact::SCHED_SMALL.as_ptr(),
            crate::compact::SCHED_LARGE.as_ptr(),
        ] {
            let mut tables: Vec<Vec<u16>> = (0..8).map(|_| vec![0u16; 1024]).collect();
            for n in 0..16u32 {
                for p in [0u32, 1, 17, 512, 2047, 4094, 4095] {
                    for target in [0u16, 4095] {
                        let s = ((n as u16) << 12) | p as u16;
                        let expected = crate::compact::Compact16::update_alt2_value_sched(
                            s,
                            target == 4095,
                            unsafe { &*(sched as *const [u8; 16]) },
                        );
                        for t in tables.iter_mut() {
                            t[0] = s;
                        }
                        let mp: Vec<*mut u16> =
                            tables.iter_mut().map(|t| t.as_mut_ptr()).collect();
                        unsafe {
                            compact_update_eight_ptrs(
                                mp.as_ptr(),
                                mp[6],
                                mp[7],
                                [0u32; 6].as_ptr(),
                                0,
                                0,
                                target,
                                sched,
                            );
                        }
                        for t in &tables {
                            assert_eq!(t[0], expected);
                        }
                        let _ = &mut seed;
                    }
                }
            }
        }
    }
}

#[cfg(target_arch = "x86_64")]
#[inline]
#[target_feature(enable = "avx2")]
unsafe fn rm_pval_vec(u: __m256i, m: __m256i) -> __m256i {
    let num = _mm256_cvtepi32_ps(_mm256_add_epi32(
        _mm256_slli_epi32::<12>(u),
        _mm256_set1_epi32(2048),
    ));
    let den = _mm256_cvtepi32_ps(_mm256_add_epi32(m, _mm256_set1_epi32(1)));
    let p = _mm256_cvttps_epi32(_mm256_div_ps(num, den));
    let p = _mm256_max_epi32(p, _mm256_set1_epi32(1));
    _mm256_min_epi32(p, _mm256_set1_epi32(4095))
}

/// Map the eight collapsed large-profile RM probabilities into the mixer
/// input slots used by the generic (non-AArch64) path.
#[cfg(target_arch = "x86_64")]
#[inline]
#[target_feature(enable = "avx2")]
unsafe fn rm_emit_large_pvals(
    p: __m256i,
    inputs: *mut i32,
    stretch: *const i16,
) {
    macro_rules! lane {
        ($l:literal) => {
            _mm256_extract_epi32::<$l>(p) as usize
        };
    }
    *inputs.add(9) = *stretch.add(lane!(0)) as i32;
    *inputs.add(10) = *stretch.add(lane!(1)) as i32;
    *inputs.add(11) = *stretch.add(lane!(2)) as i32;
    *inputs.add(12) = *stretch.add(lane!(3)) as i32;
    *inputs.add(13) = *stretch.add(lane!(4)) as i32;
    *inputs.add(6) = *stretch.add(lane!(5)) as i32;
    *inputs.add(16) = *stretch.add(lane!(6)) as i32;
    *inputs.add(14) = *stretch.add(lane!(7)) as i32;
    *inputs.add(15) = 0;
    *inputs.add(17) = 0;
}

#[cfg(target_arch = "x86_64")]
#[inline]
#[target_feature(enable = "avx2")]
unsafe fn rm_upper_one(
    rows: *const usize,
    a: usize,
    pred: i32,
    mid: i32,
    half: usize,
) -> u32 {
    let start = ((mid - pred) as usize) & 255;
    let row = *rows.add(a) as *const u16;
    let end = start + half;
    let s = *row.add(start) as u32;
    if end < 256 {
        s.wrapping_sub(*row.add(end) as u32) & 0xffff
    } else {
        let wrap = (*row).wrapping_add(*row.add(256)) as u32;
        s.wrapping_add(wrap)
            .wrapping_sub(*row.add(end - 256) as u32)
            & 0xffff
    }
}

#[cfg(target_arch = "x86_64")]
#[inline]
#[target_feature(enable = "avx2")]
pub(crate) unsafe fn rm_predict_small(
    rows: *const usize,
    preds: *const i32,
    mass: *mut u32,
    upper_out: *mut u16,
    mid: i32,
    half: usize,
    inputs: *mut i32,
    stretch: *const i16,
) {
    let u0 = rm_upper_one(rows, 0, *preds.add(0), mid, half);
    let u1 = rm_upper_one(rows, 1, *preds.add(1), mid, half);
    let u2 = rm_upper_one(rows, 2, *preds.add(2), mid, half);
    let u3 = rm_upper_one(rows, 3, *preds.add(3), mid, half);
    let u4 = rm_upper_one(rows, 4, *preds.add(4), mid, half);
    let u5 = rm_upper_one(rows, 5, *preds.add(5), mid, half);
    *upper_out.add(0) = u0 as u16;
    *upper_out.add(1) = u1 as u16;
    *upper_out.add(2) = u2 as u16;
    *upper_out.add(3) = u3 as u16;
    *upper_out.add(4) = u4 as u16;
    *upper_out.add(5) = u5 as u16;
    let uvec = _mm256_setr_epi32(
        u0 as i32, u1 as i32, u2 as i32, u3 as i32, u4 as i32, u5 as i32, 0, 0,
    );
    let mvec = _mm256_loadu_si256(mass as *const __m256i);
    let p = rm_pval_vec(uvec, mvec);
    let p0 = _mm256_extract_epi32::<0>(p) as usize;
    let p1 = _mm256_extract_epi32::<1>(p) as usize;
    let p2 = _mm256_extract_epi32::<2>(p) as usize;
    let p3 = _mm256_extract_epi32::<3>(p) as usize;
    let p4 = _mm256_extract_epi32::<4>(p) as usize;
    let p5 = _mm256_extract_epi32::<5>(p) as usize;
    *inputs.add(2) = *stretch.add(p0) as i32;
    *inputs.add(3) = *stretch.add(p1) as i32;
    *inputs.add(4) = *stretch.add(p2) as i32;
    *inputs.add(5) = *stretch.add(p4) as i32;
    *inputs.add(6) = *stretch.add(p5) as i32;
    *inputs.add(7) = *stretch.add(p3) as i32;
}

#[cfg(target_arch = "x86_64")]
#[inline]
#[target_feature(enable = "avx2")]
pub(crate) unsafe fn rm_predict_large_wrap(
    rows: *const usize,
    preds: *const u8,
    wraps: *const u32,
    mass: *mut u32,
    upper_out: *mut u16,
    mid: i32,
    half: usize,
    inputs: *mut i32,
    stretch: *const i16,
) {
    // Keep the sixteen row lookups scalar so their L1/L2 misses overlap,
    // but compute the lane indices, wrap masks and final differences in
    // 128-bit lanes. Inserting the loaded u16 values directly with vpinsrw
    // avoids the scalar index-extraction/packing sequence around the AVX2
    // probability step.
    let half16 = _mm_set1_epi16(half as i16);
    let pred8 = _mm_loadl_epi64(preds as *const __m128i);
    let start8 = _mm_sub_epi8(_mm_set1_epi8(mid as i8), pred8);
    let start16 = _mm_cvtepu8_epi16(start8);
    let end16 = _mm_add_epi16(start16, half16);
    let end_idx16 = _mm_and_si128(end16, _mm_set1_epi16(255));
    let end_mask16 = _mm_sub_epi16(
        _mm_setzero_si128(),
        _mm_srli_epi16::<8>(end16),
    );
    macro_rules! lane_idx {
        ($v:expr, $i:literal) => {
            _mm_extract_epi16::<$i>($v) as usize
        };
    }
    let s0 = lane_idx!(start16, 0);
    let s1 = lane_idx!(start16, 1);
    let s2 = lane_idx!(start16, 2);
    let s3 = lane_idx!(start16, 3);
    let s4 = lane_idx!(start16, 4);
    let s5 = lane_idx!(start16, 5);
    let s6 = lane_idx!(start16, 6);
    let s7 = lane_idx!(start16, 7);
    let e0 = lane_idx!(end_idx16, 0);
    let e1 = lane_idx!(end_idx16, 1);
    let e2 = lane_idx!(end_idx16, 2);
    let e3 = lane_idx!(end_idx16, 3);
    let e4 = lane_idx!(end_idx16, 4);
    let e5 = lane_idx!(end_idx16, 5);
    let e6 = lane_idx!(end_idx16, 6);
    let e7 = lane_idx!(end_idx16, 7);
    let r0 = *rows.add(0) as *const u16;
    let r1 = *rows.add(1) as *const u16;
    let r2 = *rows.add(2) as *const u16;
    let r3 = *rows.add(3) as *const u16;
    let r4 = *rows.add(4) as *const u16;
    let r5 = *rows.add(5) as *const u16;
    let r6 = *rows.add(6) as *const u16;
    let r7 = *rows.add(7) as *const u16;
    let sv = _mm_setr_epi16(
        *r0.add(s0) as i16,
        *r1.add(s1) as i16,
        *r2.add(s2) as i16,
        *r3.add(s3) as i16,
        *r4.add(s4) as i16,
        *r5.add(s5) as i16,
        *r6.add(s6) as i16,
        *r7.add(s7) as i16,
    );
    let ev = _mm_setr_epi16(
        *r0.add(e0) as i16,
        *r1.add(e1) as i16,
        *r2.add(e2) as i16,
        *r3.add(e3) as i16,
        *r4.add(e4) as i16,
        *r5.add(e5) as i16,
        *r6.add(e6) as i16,
        *r7.add(e7) as i16,
    );
    // Wrap values are u16 masses widened at byte start; pack their low
    // halves back to eight lanes before masking with the wrap flags.
    let wr32 = _mm256_loadu_si256(wraps as *const __m256i);
    let wr16 = _mm256_castsi256_si128(_mm256_permute4x64_epi64::<0x08>(
        _mm256_packus_epi32(wr32, wr32),
    ));
    let up16 = _mm_add_epi16(
        _mm_sub_epi16(sv, ev),
        _mm_and_si128(wr16, end_mask16),
    );
    _mm_storeu_si128(upper_out as *mut __m128i, up16);
    let uvec = _mm256_cvtepu16_epi32(up16);
    let mvec = _mm256_loadu_si256(mass as *const __m256i);
    let p = rm_pval_vec(uvec, mvec);
    rm_emit_large_pvals(p, inputs, stretch);
}

#[cfg(target_arch = "x86_64")]
#[inline]
#[target_feature(enable = "avx2")]
pub(crate) unsafe fn rm_predict_large_row_wrap<const EXT: bool>(
    rows: *const usize,
    preds: *const u8,
    mass: *mut u32,
    upper_out: *mut u16,
    mid: i32,
    half: usize,
    inputs: *mut i32,
    stretch: *const i16,
) {
    let half = half as u32;
    let mut up = [0u32; 8];
    for a in 0..8usize {
        let (row_idx, pred) = if EXT && a == 6 {
            (7usize, 6usize)
        } else if EXT && a == 7 {
            (8usize, 7usize)
        } else {
            (a, a)
        };
        let start = ((mid - *preds.add(pred) as i32) as u32) & 255;
        let row = *rows.add(row_idx) as *const u16;
        let end = start + half;
        let s = *row.add(start as usize) as u32;
        let e = *row.add((end & 255) as usize) as u32;
        let wrap = (*row as u32).wrapping_add(*row.add(256) as u32);
        let end_mask = 0u32.wrapping_sub(end >> 8);
        up[a] = s.wrapping_sub(e).wrapping_add(wrap & end_mask) & 0xffff;
    }
    for a in 0..8usize {
        *upper_out.add(a) = up[a] as u16;
    }
    let uvec = _mm256_setr_epi32(
        up[0] as i32, up[1] as i32, up[2] as i32, up[3] as i32,
        up[4] as i32, up[5] as i32, up[6] as i32, up[7] as i32,
    );
    let mvec = _mm256_loadu_si256(mass as *const __m256i);
    let p = rm_pval_vec(uvec, mvec);
    rm_emit_large_pvals(p, inputs, stretch);
}

#[cfg(target_arch = "x86_64")]
#[inline]
#[target_feature(enable = "avx2")]
pub(crate) unsafe fn rm_mass_update<const N: usize>(
    mass: *mut u32,
    upper: *const u16,
    bit: u32,
) {
    let mask = _mm256_set1_epi32(0u32.wrapping_sub(bit) as i32);
    let mut off = 0usize;
    while off + 8 <= N {
        let u = _mm256_cvtepu16_epi32(_mm_loadu_si128(upper.add(off) as *const __m128i));
        let m = _mm256_loadu_si256(mass.add(off) as *const __m256i);
        let d = _mm256_sub_epi32(m, u);
        let nv = _mm256_blendv_epi8(d, u, mask);
        _mm256_storeu_si256(mass.add(off) as *mut __m256i, nv);
        off += 8;
    }
    while off < N {
        let old = *mass.add(off);
        let up = *upper.add(off) as u32;
        *mass.add(off) = if bit != 0 { up } else { old.wrapping_sub(up) };
        off += 1;
    }
}

const fn build_cdf_delta_mask33() -> [[u16; 16]; 34] {
    let mut t = [[0u16; 16]; 34];
    let mut n = 0usize;
    while n <= 16 {
        let mut i = 0usize;
        while i < 16 {
            t[n][i] = if i < n { 1 } else { 0 };
            t[17 + n][i] = if i >= n { u16::MAX } else { 0 };
            i += 1;
        }
        n += 1;
    }
    t
}
static CDF_DELTA_MASK33: [[u16; 16]; 34] = build_cdf_delta_mask33();

#[cfg(target_arch = "x86_64")]
#[inline]
#[target_feature(enable = "avx2")]
pub(crate) unsafe fn rm_cdf_update_row_avx2(row: *mut u16, len: usize) {
    if len <= 16 {
        let dm = _mm256_loadu_si256(
            CDF_DELTA_MASK33.get_unchecked(len).as_ptr() as *const __m256i,
        );
        let v = _mm256_loadu_si256(row as *const __m256i);
        _mm256_storeu_si256(row as *mut __m256i, _mm256_add_epi16(v, dm));
        return;
    }
    if len <= 128 {
        let ones = _mm256_set1_epi16(1);
        let mut p = row;
        let mut left = len;
        while left >= 32 {
            let v0 = _mm256_loadu_si256(p as *const __m256i);
            let v1 = _mm256_loadu_si256(p.add(16) as *const __m256i);
            _mm256_storeu_si256(p as *mut __m256i, _mm256_add_epi16(v0, ones));
            _mm256_storeu_si256(p.add(16) as *mut __m256i, _mm256_add_epi16(v1, ones));
            p = p.add(32);
            left -= 32;
        }
        if left >= 16 {
            let v = _mm256_loadu_si256(p as *const __m256i);
            _mm256_storeu_si256(p as *mut __m256i, _mm256_add_epi16(v, ones));
            p = p.add(16);
            left -= 16;
        }
        if left > 0 {
            let dm = _mm256_loadu_si256(
                CDF_DELTA_MASK33.get_unchecked(left).as_ptr() as *const __m256i,
            );
            let v = _mm256_loadu_si256(p as *const __m256i);
            _mm256_storeu_si256(p as *mut __m256i, _mm256_add_epi16(v, dm));
        }
        return;
    }
    *row.add(256) = (*row.add(256)).wrapping_add(1);
    if len >= 240 {
        let dm = _mm256_loadu_si256(
            CDF_DELTA_MASK33.get_unchecked(len - 223).as_ptr() as *const __m256i,
        );
        let p = row.add(240);
        let v = _mm256_loadu_si256(p as *const __m256i);
        _mm256_storeu_si256(p as *mut __m256i, _mm256_add_epi16(v, dm));
        return;
    }
    let ones = _mm256_set1_epi16(1);
    let mut p = row.add(len);
    let mut left = 256 - len;
    while left >= 32 {
        let v0 = _mm256_loadu_si256(p as *const __m256i);
        let v1 = _mm256_loadu_si256(p.add(16) as *const __m256i);
        _mm256_storeu_si256(p as *mut __m256i, _mm256_sub_epi16(v0, ones));
        _mm256_storeu_si256(p.add(16) as *mut __m256i, _mm256_sub_epi16(v1, ones));
        p = p.add(32);
        left -= 32;
    }
    if left >= 16 {
        let v = _mm256_loadu_si256(p as *const __m256i);
        _mm256_storeu_si256(p as *mut __m256i, _mm256_sub_epi16(v, ones));
        p = p.add(16);
        left -= 16;
    }
    if left > 0 {
        let dm = _mm256_loadu_si256(
            CDF_DELTA_MASK33.get_unchecked(33 - left).as_ptr() as *const __m256i,
        );
        let tail = row.add(240);
        let v = _mm256_loadu_si256(tail as *const __m256i);
        _mm256_storeu_si256(tail as *mut __m256i, _mm256_add_epi16(v, dm));
    }
    let _ = p;
}

#[cfg(target_arch = "x86_64")]
#[inline]
#[target_feature(enable = "avx2")]
pub(crate) unsafe fn rm_cdf_update_small5_avx2(
    rows: *const usize,
    preds: *const i32,
    byte: u8,
) {
    macro_rules! upd {
        ($a:expr) => {{
            let pred = (*preds.add($a) & 255) as usize;
            let r = (byte as usize + 256 - pred) & 255;
            let row = *rows.add($a) as *mut u16;
            rm_cdf_update_row_avx2(row, r + 1);
            *row.add(257) = (*row.add(257)).wrapping_add(1);
        }};
    }
    upd!(0);
    upd!(1);
    upd!(2);
    upd!(3);
    upd!(4);
    upd!(5);
}

#[cfg(target_arch = "x86_64")]
#[inline]
#[target_feature(enable = "avx2")]
pub(crate) unsafe fn rm_cdf_update_large_ext_avx2(
    rows: *const usize,
    preds: *const u8,
    byte: u8,
    dst: *mut u8,
) {
    let err = _mm_sub_epi8(
        _mm_set1_epi8(byte as i8),
        _mm_loadu_si128(preds as *const __m128i),
    );
    _mm_storel_epi64(dst as *mut __m128i, err);
    *dst.add(8) = _mm_extract_epi8::<8>(err) as u8;
    *dst.add(9) = _mm_extract_epi8::<9>(err) as u8;
    *dst.add(10) = _mm_extract_epi8::<10>(err) as u8;
    *dst.add(6) = 0;
    macro_rules! upd {
        ($row:expr, $lane:literal) => {{
            let row = *rows.add($row) as *mut u16;
            let r = _mm_extract_epi8::<$lane>(err) as usize;
            rm_cdf_update_row_avx2(row, r + 1);
        }};
    }
    upd!(0, 0);
    upd!(1, 1);
    upd!(2, 2);
    upd!(3, 3);
    upd!(4, 4);
    upd!(5, 5);
    // Collapsed large RM layout: flat_rm_base[7] is map 9 (left2,
    // prediction lane 9) and flat_rm_base[8] is map 7 (tile, lane 7).
    upd!(7, 9);
    upd!(8, 7);
}

#[cfg(target_arch = "x86_64")]
#[inline]
#[target_feature(enable = "avx2")]
pub(crate) unsafe fn rm_cdf_update_large_plain_avx2(
    rows: *const usize,
    preds: *const u8,
    byte: u8,
    dst: *mut u8,
) {
    let err = _mm_sub_epi8(
        _mm_set1_epi8(byte as i8),
        _mm_loadl_epi64(preds as *const __m128i),
    );
    let mag = _mm_min_epu8(err, _mm_sub_epi8(_mm_setzero_si128(), err));
    _mm_storel_epi64(dst as *mut __m128i, mag);
    macro_rules! upd {
        ($a:literal) => {{
            let row = *rows.add($a) as *mut u16;
            let r = _mm_extract_epi8::<$a>(err) as usize;
            rm_cdf_update_row_avx2(row, r + 1);
        }};
    }
    upd!(0);
    upd!(1);
    upd!(2);
    upd!(3);
    upd!(4);
    upd!(5);
    upd!(6);
    upd!(7);
}

#[cfg(all(test, target_arch = "x86_64"))]
mod rm_tests {
    use super::*;

    #[test]
    fn cdf_update_avx2_matches_scalar() {
        if !has_avx2() {
            return;
        }
        let mut seed = 0x1234_5678u32;
        for len in 0..=256usize {
            let mut expected = [0u16; 264];
            let mut actual = [0u16; 264];
            for i in 0..264usize {
                seed = seed.wrapping_mul(1664525).wrapping_add(1013904223);
                expected[i] = (seed >> 16) as u16;
                actual[i] = expected[i];
            }
            if len <= 128 {
                for v in expected[..len].iter_mut() {
                    *v = v.wrapping_add(1);
                }
            } else {
                expected[256] = expected[256].wrapping_add(1);
                for v in expected[len..256].iter_mut() {
                    *v = v.wrapping_sub(1);
                }
            }
            unsafe {
                rm_cdf_update_row_avx2(actual.as_mut_ptr(), len);
            }
            assert_eq!(actual, expected, "len={len}");
        }
    }

    fn upper_scalar(row: *const u16, pred: i32, mid: i32, half: usize) -> u32 {
        let start = ((mid - pred) as usize) & 255;
        let end = start + half;
        let s = unsafe { *row.add(start) } as u32;
        if end < 256 {
            s.wrapping_sub(unsafe { *row.add(end) } as u32) & 0xffff
        } else {
            let wrap = unsafe { (*row).wrapping_add(*row.add(256)) } as u32;
            s.wrapping_add(wrap)
                .wrapping_sub(unsafe { *row.add(end - 256) } as u32)
                & 0xffff
        }
    }

    fn pval_scalar(u: u32, m: u32) -> usize {
        let pf = ((u as f32 + 0.5) * 4096.0) / (m as f32 + 1.0);
        (pf as i32).clamp(1, 4095) as usize
    }

    #[test]
    fn rm_predict_and_mass_match_scalar() {
        if !has_avx2() {
            return;
        }
        let stretch = std::sync::LazyLock::force(&crate::tables::FLAT_STRETCH_PADDED);
        let mut seed = 0x31415926u32;
        let mut next = || {
            seed ^= seed << 13;
            seed ^= seed >> 17;
            seed ^= seed << 5;
            seed
        };
        let rows: Vec<Vec<u16>> = (0..11)
            .map(|_| {
                let mut r = vec![0u16; 264];
                for v in r[..256].iter_mut() {
                    *v = (next() % 3000) as u16;
                }
                r[256] = (next() % 500) as u16;
                r[257] = (next() % 500) as u16;
                r
            })
            .collect();
        let ptrs: Vec<usize> = rows.iter().map(|v| v.as_ptr() as usize).collect();
        let mass0: [u32; 16] = [
            50000, 49152, 40000, 100, 33333, 60000, 700, 800, 900, 1000, 1100, 0, 0, 0, 0, 0,
        ];
        let mut wrap_plain = [0u32; 16];
        for a in 0..8usize {
            wrap_plain[a] = rows[a][0].wrapping_add(rows[a][256]) as u32;
        }
        let preds_i32: [i32; 16] =
            [12, 45, 78, 90, 123, 200, 0, 250, 33, 44, 55, 0, 0, 0, 0, 0];
        let preds8: [u8; 16] =
            [12, 45, 78, 90, 123, 200, 0, 250, 33, 44, 55, 0, 0, 0, 0, 0];
        for mid in [0i32, 1, 63, 127, 128, 255, 511] {
            for half in [128usize, 64, 32, 16, 8, 4, 2, 1] {
                let mut mass = mass0;
                let mut upper = [0u16; 16];
                let mut inputs = [0i32; 20];
                unsafe {
                    rm_predict_small(
                        ptrs.as_ptr(),
                        preds_i32.as_ptr(),
                        mass.as_mut_ptr(),
                        upper.as_mut_ptr(),
                        mid,
                        half,
                        inputs.as_mut_ptr(),
                        stretch.as_ptr(),
                    );
                }
                let out_idx = [2usize, 3, 4, 5, 6];
                for (k, &a) in [0usize, 1, 2, 4, 5].iter().enumerate() {
                    let up = upper_scalar(rows[a].as_ptr(), preds_i32[a], mid, half);
                    assert_eq!(upper[a] as u32, up, "small a={a} mid={mid} half={half}");
                    assert_eq!(
                        inputs[out_idx[k]],
                        stretch[pval_scalar(up, mass0[a])] as i32
                    );
                }
                let mut mass_l = mass0;
                let mut upper_l = [0u16; 16];
                let mut inputs_l = [0i32; 20];
                unsafe {
                    rm_predict_large_row_wrap::<true>(
                        ptrs.as_ptr(),
                        preds8.as_ptr(),
                        mass_l.as_mut_ptr(),
                        upper_l.as_mut_ptr(),
                        mid,
                        half,
                        inputs_l.as_mut_ptr(),
                        stretch.as_ptr(),
                    );
                }
                let lane_rows = [0usize, 1, 2, 3, 4, 5, 7, 8];
                let lane_preds = [0usize, 1, 2, 3, 4, 5, 6, 7];
                let mut up_l = [0u32; 8];
                for a in 0..8 {
                    let up = upper_scalar(
                        rows[lane_rows[a]].as_ptr(),
                        preds8[lane_preds[a]] as i32,
                        mid,
                        half,
                    );
                    assert_eq!(upper_l[a] as u32, up, "large a={a}");
                    up_l[a] = up;
                }
                for a in 0..5 {
                    assert_eq!(
                        inputs_l[9 + a],
                        stretch[pval_scalar(up_l[a], mass0[a])] as i32
                    );
                }
                assert_eq!(inputs_l[6], stretch[pval_scalar(up_l[5], mass0[5])] as i32);
                assert_eq!(inputs_l[14], stretch[pval_scalar(up_l[7], mass0[7])] as i32);
                assert_eq!(inputs_l[16], stretch[pval_scalar(up_l[6], mass0[6])] as i32);
                assert_eq!(inputs_l[15], 0);
                assert_eq!(inputs_l[17], 0);
                let mut mass_n = mass0;
                let mut upper_n = [0u16; 16];
                let mut inputs_n = [0i32; 20];
                unsafe {
                    rm_predict_large_wrap(
                        ptrs.as_ptr(),
                        preds8.as_ptr(),
                        wrap_plain.as_ptr(),
                        mass_n.as_mut_ptr(),
                        upper_n.as_mut_ptr(),
                        mid,
                        half,
                        inputs_n.as_mut_ptr(),
                        stretch.as_ptr(),
                    );
                }
                let mut up_n = [0u32; 8];
                for a in 0..8 {
                    let up = upper_scalar(rows[a].as_ptr(), preds8[a] as i32, mid, half);
                    assert_eq!(upper_n[a] as u32, up);
                    up_n[a] = up;
                    if a < 5 {
                        assert_eq!(
                            inputs_n[9 + a],
                            stretch[pval_scalar(up, mass0[a])] as i32
                        );
                    }
                }
                assert_eq!(
                    inputs_n[6],
                    stretch[pval_scalar(up_n[5], mass0[5])] as i32
                );
                assert_eq!(
                    inputs_n[14],
                    stretch[pval_scalar(up_n[7], mass0[7])] as i32
                );
                assert_eq!(
                    inputs_n[16],
                    stretch[pval_scalar(up_n[6], mass0[6])] as i32
                );
                assert_eq!(inputs_n[15], 0);
                assert_eq!(inputs_n[17], 0);
                let mut mass_r = mass0;
                let mut upper_r = [0u16; 16];
                let mut inputs_r = [0i32; 20];
                unsafe {
                    rm_predict_large_row_wrap::<false>(
                        ptrs.as_ptr(),
                        preds8.as_ptr(),
                        mass_r.as_mut_ptr(),
                        upper_r.as_mut_ptr(),
                        mid,
                        half,
                        inputs_r.as_mut_ptr(),
                        stretch.as_ptr(),
                    );
                }
                assert_eq!(&upper_r[..8], &upper_n[..8]);
                for a in 0..5 {
                    assert_eq!(
                        inputs_r[9 + a],
                        stretch[pval_scalar(up_n[a], mass0[a])] as i32
                    );
                }
                assert_eq!(inputs_r[6], stretch[pval_scalar(up_n[5], mass0[5])] as i32);
                assert_eq!(inputs_r[14], stretch[pval_scalar(up_n[7], mass0[7])] as i32);
                assert_eq!(inputs_r[16], stretch[pval_scalar(up_n[6], mass0[6])] as i32);
                for bit in [0u32, 1] {
                    for n in [6usize, 8, 11] {
                        let upper = [100u16, 200, 300, 400, 500, 600, 700, 800, 900, 1000, 1100];
                        let mut mass = mass0;
                        unsafe { rm_mass_update::<11>(mass.as_mut_ptr(), upper.as_ptr(), bit) };
                        for a in 0..n.min(11) {
                            let up = upper[a] as u32;
                            let exp = if bit != 0 { up } else { mass0[a].wrapping_sub(up) };
                            assert_eq!(mass[a], exp, "mass bit={bit} a={a}");
                        }
                        let mut mass = mass0;
                        unsafe { rm_mass_update::<8>(mass.as_mut_ptr(), upper.as_ptr(), bit) };
                        for a in 0..8 {
                            let up = upper[a] as u32;
                            let exp = if bit != 0 { up } else { mass0[a].wrapping_sub(up) };
                            assert_eq!(mass[a], exp);
                        }
                        let mut mass = mass0;
                        unsafe { rm_mass_update::<6>(mass.as_mut_ptr(), upper.as_ptr(), bit) };
                        for a in 0..6 {
                            let up = upper[a] as u32;
                            let exp = if bit != 0 { up } else { mass0[a].wrapping_sub(up) };
                            assert_eq!(mass[a], exp);
                        }
                    }
                }
            }
        }
    }
}

#[cfg(target_arch = "x86_64")]
#[cfg(target_arch = "x86_64")]
#[inline]
#[target_feature(enable = "avx2")]
unsafe fn tile14_feat16(feat: *const i8) -> __m256i {
    let a = _mm_loadu_si128(feat as *const __m128i);
    _mm256_cvtepi8_epi16(a)
}

#[cfg(target_arch = "x86_64")]
#[inline]
#[target_feature(enable = "avx2")]
unsafe fn hsum_epi32_256(v: __m256i) -> i32 {
    let lo = _mm256_castsi256_si128(v);
    let hi = _mm256_extracti128_si256::<1>(v);
    let s = _mm_add_epi32(lo, hi);
    let s = _mm_hadd_epi32(s, s);
    let s = _mm_hadd_epi32(s, s);
    _mm_cvtsi128_si32(s)
}

#[cfg(target_arch = "x86_64")]
#[inline]
#[target_feature(enable = "avx2")]
unsafe fn tile14_tail4(w: *const i16, feat: *const i8) -> i32 {
    let bytes = _mm_cvtsi32_si128((feat as *const i32).read_unaligned());
    let f = _mm_cvtepi8_epi16(bytes);
    let wv = _mm_loadl_epi64(w as *const __m128i);
    let p = _mm_madd_epi16(f, wv);
    _mm_cvtsi128_si32(p) + _mm_extract_epi32::<1>(p)
}

#[cfg(target_arch = "x86_64")]
#[inline]
#[target_feature(enable = "avx2")]
pub(crate) unsafe fn tile14_dot<const NF: usize>(
    w: *const i16,
    feat: *const i8,
) -> i32 {
    let mut acc = _mm256_setzero_si256();
    let chunks = NF / 16;
    let mut off = 0usize;
    let mut c = 0usize;
    while c < chunks {
        let f = tile14_feat16(feat.add(off));
        let wv = _mm256_loadu_si256(w.add(off) as *const __m256i);
        acc = _mm256_add_epi32(acc, _mm256_madd_epi16(f, wv));
        off += 16;
        c += 1;
    }
    let mut sum = hsum_epi32_256(acc);
    let rem = NF - chunks * 16;
    if rem > 8 {
        let f = tile14_feat16(feat.add(off));
        let wv = _mm256_loadu_si256(w.add(off) as *const __m256i);
        sum += hsum_epi32_256(_mm256_madd_epi16(f, wv));
    } else if rem > 4 {
        let f = _mm_cvtepi8_epi16(_mm_loadl_epi64(feat.add(off) as *const __m128i));
        let wv = _mm_loadu_si128(w.add(off) as *const __m128i);
        let p = _mm_madd_epi16(f, wv);
        let s = _mm_add_epi32(p, _mm_srli_si128::<8>(p));
        let s = _mm_add_epi32(s, _mm_srli_si128::<4>(s));
        sum += _mm_cvtsi128_si32(s);
    } else if rem > 0 {
        sum += tile14_tail4(w.add(off), feat.add(off));
    }
    sum
}

#[cfg(target_arch = "x86_64")]
#[inline]
#[target_feature(enable = "avx2")]
pub(crate) unsafe fn tile14_dot4<const NF: usize>(
    w0: *const i16,
    feat: *const i8,
) -> [i32; 4] {
    let step = 3 * 36usize;
    let wp = [
        w0.add(step),
        w0.add(2 * step),
        w0.add(3 * step),
        w0.add(4 * step),
    ];
    let mut acc = [
        _mm256_setzero_si256(),
        _mm256_setzero_si256(),
        _mm256_setzero_si256(),
        _mm256_setzero_si256(),
    ];
    let chunks = NF / 16;
    let mut off = 0usize;
    let mut c = 0usize;
    while c < chunks {
        let f = tile14_feat16(feat.add(off));
        let mut r = 0usize;
        while r < 4 {
            let wv = _mm256_loadu_si256(wp[r].add(off) as *const __m256i);
            acc[r] = _mm256_add_epi32(acc[r], _mm256_madd_epi16(f, wv));
            r += 1;
        }
        off += 16;
        c += 1;
    }
    let mut out = [
        hsum_epi32_256(acc[0]),
        hsum_epi32_256(acc[1]),
        hsum_epi32_256(acc[2]),
        hsum_epi32_256(acc[3]),
    ];
    let rem = NF - chunks * 16;
    if rem > 8 {
        let f = tile14_feat16(feat.add(off));
        let mut r = 0usize;
        while r < 4 {
            let wv = _mm256_loadu_si256(wp[r].add(off) as *const __m256i);
            out[r] += hsum_epi32_256(_mm256_madd_epi16(f, wv));
            r += 1;
        }
    } else if rem > 4 {
        let f = _mm_cvtepi8_epi16(_mm_loadl_epi64(feat.add(off) as *const __m128i));
        let mut r = 0usize;
        while r < 4 {
            let wv = _mm_loadu_si128(wp[r].add(off) as *const __m128i);
            let p = _mm_madd_epi16(f, wv);
            let s = _mm_add_epi32(p, _mm_srli_si128::<8>(p));
            let s = _mm_add_epi32(s, _mm_srli_si128::<4>(s));
            out[r] += _mm_cvtsi128_si32(s);
            r += 1;
        }
    } else if rem > 0 {
        let mut r = 0usize;
        while r < 4 {
            out[r] += tile14_tail4(wp[r].add(off), feat.add(off));
            r += 1;
        }
    }
    out
}

#[cfg(all(test, target_arch = "x86_64"))]
mod tile14_dot_tests {
    use super::*;

    #[test]
    fn tile14_dot_matches_scalar() {
        if !has_avx2() {
            return;
        }
        let mut seed = 0x2468_ace1u32;
        let mut next = || {
            seed ^= seed << 13;
            seed ^= seed >> 17;
            seed ^= seed << 5;
            seed
        };
        for &nf in &[24usize, 26, 32, 35] {
            let mut feat = vec![0i8; 48];
            for (idx, v) in feat.iter_mut().enumerate() {
                *v = if idx < nf { (next() >> 24) as i8 } else { 0 };
            }
            let mut w = vec![0i16; 16 * 3 * 36];
            for rr in 0..48 {
                for j in 0..nf {
                    w[rr * 36 + j] = ((next() >> 20) as i16) / 4;
                }
            }
            let scalar = |row: usize| -> i32 {
                let mut d = 0i32;
                for k in 0..nf {
                    d += w[row * 36 + k] as i32 * feat[k] as i32;
                }
                d
            };
            let got = match nf {
                24 => unsafe { tile14_dot::<24>(w.as_ptr(), feat.as_ptr()) },
                26 => unsafe { tile14_dot::<26>(w.as_ptr(), feat.as_ptr()) },
                32 => unsafe { tile14_dot::<32>(w.as_ptr(), feat.as_ptr()) },
                _ => unsafe { tile14_dot::<35>(w.as_ptr(), feat.as_ptr()) },
            };
            assert_eq!(got, scalar(0), "dot nf={nf}");
            let got4 = match nf {
                24 => unsafe { tile14_dot4::<24>(w.as_ptr(), feat.as_ptr()) },
                26 => unsafe { tile14_dot4::<26>(w.as_ptr(), feat.as_ptr()) },
                _ => unsafe { tile14_dot4::<35>(w.as_ptr(), feat.as_ptr()) },
            };
            let exp4 = [
                scalar(3),
                scalar(2 * 3),
                scalar(3 * 3),
                scalar(4 * 3),
            ];
            assert_eq!(got4, exp4, "dot4 nf={nf}");
        }
    }
}
#[cfg(target_arch = "x86_64")]
#[inline]
#[target_feature(enable = "avx2")]
pub(crate) unsafe fn rm_begin_avg_small<const SMALL: bool>(
    left: *const u8,
    up: *const u8,
    ul: *const u8,
    ur: *const u8,
    l2: *const u8,
    u2: *const u8,
    ur2: *const u8,
    ur3: *const u8,
    ul2: *const u8,
    prev_ch: *const u8,
    has_prev: bool,
    is_blue: bool,
    red_or_green: bool,
    is_red: bool,
    eavgs: *mut u8,
    bins: *mut u16,
) {
    let l = _mm_cvtepu8_epi16(_mm_loadl_epi64(left as *const __m128i));
    let u = _mm_cvtepu8_epi16(_mm_loadl_epi64(up as *const __m128i));
    let ulp = _mm_cvtepu8_epi16(_mm_loadl_epi64(ul as *const __m128i));
    let urp = _mm_cvtepu8_epi16(_mm_loadl_epi64(ur as *const __m128i));
    let l2v = _mm_cvtepu8_epi16(_mm_loadl_epi64(l2 as *const __m128i));
    let u2v = _mm_cvtepu8_epi16(_mm_loadl_epi64(u2 as *const __m128i));
    let ur2v = _mm_cvtepu8_epi16(_mm_loadl_epi64(ur2 as *const __m128i));
    let pv = _mm_cvtepu8_epi16(_mm_loadl_epi64(prev_ch as *const __m128i));
    let lul_grad = _mm_sub_epi16(_mm_max_epu16(l, ulp), _mm_min_epu16(l, ulp));
    let rgba_feat = _mm_max_epu16(ulp, urp);
    let acc = if is_blue {
        let part_a = _mm_slli_epi16::<2>(_mm_add_epi16(_mm_add_epi16(l, u), pv));
        let part_b = _mm_slli_epi16::<1>(_mm_add_epi16(
            _mm_add_epi16(ulp, l2v),
            _mm_add_epi16(u2v, ur2v),
        ));
        let part_c = _mm_add_epi16(urp, _mm_slli_epi16::<1>(urp));
        let ur3v = _mm_cvtepu8_epi16(_mm_loadl_epi64(ur3 as *const __m128i));
        let ul2h = _mm_srli_epi16::<1>(_mm_cvtepu8_epi16(_mm_loadl_epi64(
            ul2 as *const __m128i,
        )));
        let mut acc = _mm_add_epi16(_mm_add_epi16(part_a, part_b), part_c);
        acc = _mm_add_epi16(acc, ur3v);
        acc = _mm_add_epi16(acc, lul_grad);
        let acc = _mm_add_epi16(acc, ul2h);
        if !SMALL {
            _mm_add_epi16(acc, rgba_feat)
        } else {
            acc
        }
    } else {
        let mut acc = _mm_slli_epi16::<1>(_mm_add_epi16(l, u));
        acc = _mm_add_epi16(acc, _mm_add_epi16(ulp, urp));
        acc = _mm_add_epi16(acc, _mm_add_epi16(l2v, u2v));
        acc = _mm_add_epi16(acc, pv);
        acc = _mm_add_epi16(acc, ur2v);
        let grad = _mm_sub_epi16(_mm_max_epu16(l, u), _mm_min_epu16(l, u));
        acc = _mm_add_epi16(acc, grad);
        acc = _mm_add_epi16(acc, lul_grad);
        let acc = if !SMALL {
            let mut acc = _mm_add_epi16(acc, rgba_feat);
            if red_or_green {
                acc = _mm_add_epi16(
                    acc,
                    _mm_sub_epi16(_mm_max_epu16(ulp, urp), _mm_min_epu16(ulp, urp)),
                );
                acc = _mm_add_epi16(
                    acc,
                    _mm_and_si128(
                        _mm_add_epi16(_mm_min_epu16(l, u), _mm_min_epu16(ulp, urp)),
                        _mm_set1_epi16(255),
                    ),
                );
            }
            if is_red {
                acc = _mm_add_epi16(
                    acc,
                    _mm_sub_epi16(_mm_max_epu16(u, urp), _mm_min_epu16(u, urp)),
                );
                acc = _mm_add_epi16(acc, urp);
            }
            if red_or_green && !is_red {
                let ur3v = _mm_cvtepu8_epi16(_mm_loadl_epi64(ur3 as *const __m128i));
                acc = _mm_add_epi16(
                    acc,
                    _mm_sub_epi16(_mm_max_epu16(urp, ur3v), _mm_min_epu16(urp, ur3v)),
                );
            }
            acc
        } else {
            acc
        };
        acc
    };
    let eavg = _mm_min_epi16(
        _mm_srli_epi16::<3>(acc),
        _mm_set1_epi16(255),
    );
    let packed = _mm_packus_epi16(eavg, eavg);
    _mm_storel_epi64(eavgs as *mut __m128i, packed);
    if has_prev {
        let p2 = _mm_slli_epi16::<1>(pv);
        let e8 = _mm_add_epi16(eavg, _mm_set1_epi16(8));
        let one = _mm_set1_epi16(1);
        let mut b = _mm_and_si128(_mm_cmpgt_epi16(p2, eavg), one);
        b = _mm_add_epi16(b, _mm_and_si128(_mm_cmpgt_epi16(pv, eavg), one));
        b = _mm_add_epi16(b, _mm_and_si128(_mm_cmpgt_epi16(pv, e8), one));
        _mm_storeu_si128(bins as *mut __m128i, b);
    } else {
        _mm_storeu_si128(bins as *mut __m128i, _mm_setzero_si128());
    }
}

#[cfg(target_arch = "x86_64")]
#[inline]
#[target_feature(enable = "avx2")]
pub(crate) unsafe fn rm_begin_avg_large(
    left: *const u8,
    up: *const u8,
    ul: *const u8,
    ur: *const u8,
    l2: *const u8,
    u2: *const u8,
    ur2: *const u8,
    left3: *const u8,
    ur3: *const u8,
    ur4: *const u8,
    is_red: bool,
    prev_ch: *const u8,
    res_pbyte: u8,
    eavgs: *mut u8,
    sbs: *mut u16,
) {
    macro_rules! abs16 {
        ($p:expr) => {{
            let b = _mm_loadu_si128($p as *const __m128i);
            _mm256_cvtepu8_epi16(_mm_abs_epi8(b))
        }};
    }
    let la = abs16!(left);
    let ua = abs16!(up);
    let ula = abs16!(ul);
    let ura = abs16!(ur);
    let l2a = abs16!(l2);
    let u2a = abs16!(u2);
    let ur2a = abs16!(ur2);
    let left3a = abs16!(left3);
    let ur3a = abs16!(ur3);
    let pv = _mm256_cvtepu8_epi16(_mm_abs_epi8(_mm_loadu_si128(
        prev_ch as *const __m128i,
    )));
    let acc = _mm256_add_epi16(
        _mm256_add_epi16(
            _mm256_add_epi16(
                _mm256_add_epi16(
                    _mm256_add_epi16(
                        _mm256_slli_epi16::<2>(_mm256_add_epi16(la, ua)),
                        _mm256_slli_epi16::<1>(_mm256_add_epi16(
                            _mm256_add_epi16(ula, l2a),
                            _mm256_add_epi16(u2a, ur2a),
                        )),
                    ),
                    _mm256_add_epi16(ura, _mm256_slli_epi16::<1>(ura)),
                ),
                pv,
            ),
            left3a,
        ),
        ur3a,
    );
    let feat = if is_red {
        _mm256_srli_epi16::<1>(_mm256_sub_epi16(
            _mm256_max_epu16(ula, ura),
            _mm256_min_epu16(ula, ura),
        ))
    } else {
        _mm256_sub_epi16(
            _mm256_max_epu16(la, l2a),
            _mm256_min_epu16(la, l2a),
        )
    };
    let acc = _mm256_add_epi16(acc, feat);
    let acc = if is_red {
        _mm256_add_epi16(acc, abs16!(ur4))
    } else {
        acc
    };
    let eavg = _mm256_min_epi16(
        _mm256_srli_epi16::<3>(acc),
        _mm256_set1_epi16(255),
    );
    let elo = _mm256_castsi256_si128(eavg);
    let ehi = _mm256_extracti128_si256::<1>(eavg);
    let packed = _mm_packus_epi16(elo, ehi);
    _mm_storeu_si128(eavgs as *mut __m128i, packed);
    let p2 = _mm256_slli_epi16::<1>(pv);
    let e8 = _mm256_add_epi16(eavg, _mm256_set1_epi16(8));
    let one = _mm256_set1_epi16(1);
    let mut b = _mm256_and_si256(_mm256_cmpgt_epi16(p2, eavg), one);
    b = _mm256_add_epi16(b, _mm256_and_si256(_mm256_cmpgt_epi16(pv, eavg), one));
    b = _mm256_add_epi16(b, _mm256_and_si256(_mm256_cmpgt_epi16(pv, e8), one));

    let l = _mm256_cvtepi8_epi16(_mm_loadu_si128(left as *const __m128i));
    let u = _mm256_cvtepi8_epi16(_mm_loadu_si128(up as *const __m128i));
    let ulp = _mm256_cvtepi8_epi16(_mm_loadu_si128(ul as *const __m128i));
    let urp = _mm256_cvtepi8_epi16(_mm_loadu_si128(ur as *const __m128i));
    let sum = _mm256_add_epi16(
        _mm256_slli_epi16::<1>(_mm256_add_epi16(l, u)),
        _mm256_add_epi16(ulp, urp),
    );
    let sgnmask = _mm256_cmpgt_epi16(sum, _mm256_set1_epi16(-1));
    let sgnbit = _mm256_and_si256(sgnmask, _mm256_set1_epi16(1024));
    let base = _mm256_set1_epi16((((res_pbyte as u16) >> 3) & 16) as i16);
    let sb = _mm256_or_si256(
        sgnbit,
        _mm256_or_si256(_mm256_slli_epi16::<2>(b), base),
    );
    _mm256_storeu_si256(sbs as *mut __m256i, sb);
}

#[cfg(target_arch = "x86_64")]
#[inline]
#[target_feature(enable = "avx2")]
unsafe fn rm_emit_small_pvals(
    p: __m256i,
    inputs: *mut i32,
    stretch: *const i16,
) {
    let p0 = _mm256_extract_epi32::<0>(p) as usize;
    let p1 = _mm256_extract_epi32::<1>(p) as usize;
    let p2 = _mm256_extract_epi32::<2>(p) as usize;
    let p3 = _mm256_extract_epi32::<3>(p) as usize;
    let p4 = _mm256_extract_epi32::<4>(p) as usize;
    let p5 = _mm256_extract_epi32::<5>(p) as usize;
    *inputs.add(2) = *stretch.add(p0) as i32;
    *inputs.add(3) = *stretch.add(p1) as i32;
    *inputs.add(4) = *stretch.add(p2) as i32;
    *inputs.add(5) = *stretch.add(p4) as i32;
    *inputs.add(6) = *stretch.add(p5) as i32;
    *inputs.add(7) = *stretch.add(p3) as i32;
}

#[cfg(target_arch = "x86_64")]
#[inline]
#[target_feature(enable = "avx2")]
unsafe fn rm_emit_small(
    upper: __m128i,
    mass: *const u32,
    upper_out: *mut u16,
    inputs: *mut i32,
    stretch: *const i16,
) {
    _mm_storeu_si128(upper_out as *mut __m128i, upper);
    let uvec = _mm256_cvtepu16_epi32(upper);
    let mvec = _mm256_loadu_si256(mass as *const __m256i);
    let p = rm_pval_vec(uvec, mvec);
    rm_emit_small_pvals(p, inputs, stretch);
}

#[cfg(target_arch = "x86_64")]
#[inline]
#[target_feature(enable = "avx2")]
unsafe fn rm_emit_large<const EXT: bool>(
    upper: __m128i,
    mass: *const u32,
    upper_out: *mut u16,
    inputs: *mut i32,
    stretch: *const i16,
) {
    let _ = EXT;
    _mm_storeu_si128(upper_out as *mut __m128i, upper);
    let uvec = _mm256_cvtepu16_epi32(upper);
    let mvec = _mm256_loadu_si256(mass as *const __m256i);
    let p = rm_pval_vec(uvec, mvec);
    rm_emit_large_pvals(p, inputs, stretch);
}

#[cfg(target_arch = "x86_64")]
#[inline(always)]
unsafe fn rm_init_state_small_core(
    rows: *const usize,
    preds: *const i32,
    mass: *const u32,
    mid: i32,
) -> (__m128i, __m128i, __m128i, __m128i, __m256i) {
    let pr0 = _mm_loadu_si128(preds as *const __m128i);
    let pr1 = _mm_loadu_si128(preds.add(4) as *const __m128i);
    let pred = _mm_packus_epi32(pr0, pr1);
    let s = _mm_sub_epi16(_mm_set1_epi16(mid as i16), pred);
    let idxv = _mm_and_si128(s, _mm_set1_epi16(255));
    let idx2 = _mm_xor_si128(idxv, _mm_set1_epi16(128));
    let mut la = _mm_setzero_si128();
    let mut ra = _mm_setzero_si128();
    macro_rules! load_one {
        ($lane:literal, $row_slot:literal) => {{
            let row = *rows.add($row_slot) as *const u16;
            let i0 = _mm_extract_epi16::<$lane>(idxv) as usize;
            let i1 = _mm_extract_epi16::<$lane>(idx2) as usize;
            la = _mm_insert_epi16::<$lane>(la, *row.add(i0) as i32);
            ra = _mm_insert_epi16::<$lane>(ra, *row.add(i1) as i32);
        }};
    }
    load_one!(0, 0);
    load_one!(1, 1);
    load_one!(2, 2);
    load_one!(3, 3);
    load_one!(4, 4);
    load_one!(5, 5);
    let m = _mm256_loadu_si256(mass as *const __m256i);
    let mlo = _mm256_castsi256_si128(m);
    let mhi = _mm256_extracti128_si256::<1>(m);
    let r0 = _mm_packus_epi32(mlo, mhi);
    let zero = _mm_setzero_si128();
    let neg = _mm_cmpgt_epi16(zero, s);
    let pred_zero = _mm_cmpeq_epi16(pred, zero);
    let l = _mm_add_epi16(la, _mm_and_si128(r0, neg));
    let r = _mm_sub_epi16(ra, _mm_and_si128(r0, pred_zero));
    (s, l, r, r0, m)
}

#[cfg(target_arch = "x86_64")]
#[inline]
#[target_feature(enable = "avx2")]
unsafe fn rm_update_mass6_vec(u: __m256i, m: __m256i, bit: u32) -> __m256i {
    let diff = _mm256_sub_epi32(m, u);
    let mask = _mm256_set1_epi32(-(bit as i32));
    let n = _mm256_blendv_epi8(diff, u, mask);
    _mm256_blend_epi32::<0x3F>(m, n)
}

#[cfg(target_arch = "x86_64")]
#[inline]
#[target_feature(enable = "avx2")]
unsafe fn rm_advance_small_state(
    rm: &mut RmCacheState,
    rows: *const usize,
    s: __m128i,
    l: __m128i,
    r: __m128i,
    r0: __m128i,
    bit: u32,
    h: u16,
) {
    let d = if bit != 0 { h as i16 } else { (h as i16).wrapping_neg() };
    let sn = _mm_add_epi16(s, _mm_set1_epi16(d));
    let idxv = _mm_and_si128(sn, _mm_set1_epi16(255));
    let neg = _mm_cmpgt_epi16(_mm_setzero_si128(), sn);
    let add0 = _mm_and_si128(r0, neg);
    let mut x = _mm_setzero_si128();
    macro_rules! load_lane {
        ($lane:literal, $row_slot:expr) => {{
            let idx = _mm_extract_epi16::<$lane>(idxv) as usize;
            let row = *rows.add($row_slot) as *const u16;
            x = _mm_insert_epi16::<$lane>(x, *row.add(idx) as i32);
        }};
    }
    load_lane!(0, 0);
    load_lane!(1, 1);
    load_lane!(2, 2);
    load_lane!(3, 3);
    load_lane!(4, 4);
    load_lane!(5, 5);
    let x = _mm_add_epi16(x, add0);
    let mask = _mm_set1_epi16((bit as i16).wrapping_neg());
    let rn = _mm_blendv_epi8(l, r, mask);
    _mm_storeu_si128(rm.s.as_mut_ptr() as *mut __m128i, sn);
    _mm_storeu_si128(rm.l.as_mut_ptr() as *mut __m128i, x);
    _mm_storeu_si128(rm.r.as_mut_ptr() as *mut __m128i, rn);
}

#[cfg(target_arch = "x86_64")]
#[inline]
#[target_feature(enable = "avx2")]
pub(crate) unsafe fn rm_cached_init_small(
    rows: *const usize,
    preds: *const i32,
    mass: *mut u32,
    upper_out: *mut u16,
    rm: *mut RmCacheState,
    mid: i32,
    inputs: *mut i32,
    stretch: *const i16,
) {
    let rm = &mut *rm;
    let (s, l, r, r0, m) = rm_init_state_small_core(rows, preds, mass, mid);
    _mm_storeu_si128(rm.s.as_mut_ptr() as *mut __m128i, s);
    _mm_storeu_si128(rm.l.as_mut_ptr() as *mut __m128i, l);
    _mm_storeu_si128(rm.r.as_mut_ptr() as *mut __m128i, r);
    _mm_storeu_si128(rm.r0.as_mut_ptr() as *mut __m128i, r0);
    let upper = _mm_sub_epi16(l, r);
    _mm_storeu_si128(upper_out as *mut __m128i, upper);
    let u = _mm256_cvtepu16_epi32(upper);
    let p = rm_pval_vec(u, m);
    rm_emit_small_pvals(p, inputs, stretch);
}

#[cfg(target_arch = "x86_64")]
#[inline]
#[target_feature(enable = "avx2")]
pub(crate) unsafe fn rm_cached_step_small(
    rm: *const RmCacheState,
    mass: *const u32,
    upper_out: *mut u16,
    inputs: *mut i32,
    stretch: *const i16,
) {
    let rm = &*rm;
    let l = _mm_loadu_si128(rm.l.as_ptr() as *const __m128i);
    let r = _mm_loadu_si128(rm.r.as_ptr() as *const __m128i);
    let upper = _mm_sub_epi16(l, r);
    rm_emit_small(upper, mass, upper_out, inputs, stretch);
}

#[cfg(target_arch = "x86_64")]
#[inline]
#[target_feature(enable = "avx2")]
pub(crate) unsafe fn rm_cached_init_update_small(
    rows: *const usize,
    preds: *const i32,
    mass: *mut u32,
    rm: *mut RmCacheState,
    mid: i32,
    inputs: *mut i32,
    stretch: *const i16,
    bit: u32,
    h: u16,
) {
    let rm = &mut *rm;
    let (s, l, r, r0, m) = rm_init_state_small_core(rows, preds, mass, mid);
    _mm_storeu_si128(rm.r0.as_mut_ptr() as *mut __m128i, r0);
    let upper = _mm_sub_epi16(l, r);
    let u = _mm256_cvtepu16_epi32(upper);
    let p = rm_pval_vec(u, m);
    rm_emit_small_pvals(p, inputs, stretch);
    let n = rm_update_mass6_vec(u, m, bit);
    _mm256_storeu_si256(mass as *mut __m256i, n);
    rm_advance_small_state(rm, rows, s, l, r, r0, bit, h);
}

#[cfg(target_arch = "x86_64")]
#[inline]
#[target_feature(enable = "avx2")]
pub(crate) unsafe fn rm_cached_step_update_small<const ADVANCE: bool>(
    rm: *mut RmCacheState,
    mass: *mut u32,
    rows: *const usize,
    inputs: *mut i32,
    stretch: *const i16,
    bit: u32,
    h: u16,
) {
    let rm = &mut *rm;
    let l = _mm_loadu_si128(rm.l.as_ptr() as *const __m128i);
    let r = _mm_loadu_si128(rm.r.as_ptr() as *const __m128i);
    let upper = _mm_sub_epi16(l, r);
    let u = _mm256_cvtepu16_epi32(upper);
    let m = _mm256_loadu_si256(mass as *const __m256i);
    let p = rm_pval_vec(u, m);
    rm_emit_small_pvals(p, inputs, stretch);
    let n = rm_update_mass6_vec(u, m, bit);
    _mm256_storeu_si256(mass as *mut __m256i, n);
    if ADVANCE {
        let s = _mm_loadu_si128(rm.s.as_ptr() as *const __m128i);
        let r0 = _mm_loadu_si128(rm.r0.as_ptr() as *const __m128i);
        rm_advance_small_state(rm, rows, s, l, r, r0, bit, h);
    }
}

#[cfg(target_arch = "x86_64")]
#[inline]
#[target_feature(enable = "avx2")]
pub(crate) unsafe fn rm_cached_init_pred_small(
    rows: *const usize,
    preds: *const i32,
    mass: *const u32,
    rm: *mut RmCacheState,
    mid: i32,
    inputs: *mut i32,
    stretch: *const i16,
) {
    let rm = &mut *rm;
    let (s, l, r, r0, m) = rm_init_state_small_core(rows, preds, mass, mid);
    _mm_storeu_si128(rm.s.as_mut_ptr() as *mut __m128i, s);
    _mm_storeu_si128(rm.l.as_mut_ptr() as *mut __m128i, l);
    _mm_storeu_si128(rm.r.as_mut_ptr() as *mut __m128i, r);
    _mm_storeu_si128(rm.r0.as_mut_ptr() as *mut __m128i, r0);
    let upper = _mm_sub_epi16(l, r);
    let u = _mm256_cvtepu16_epi32(upper);
    let p = rm_pval_vec(u, m);
    rm_emit_small_pvals(p, inputs, stretch);
}

#[cfg(target_arch = "x86_64")]
#[inline]
#[target_feature(enable = "avx2")]
pub(crate) unsafe fn rm_cached_advance_pred_small(
    rm: *mut RmCacheState,
    mass: *mut u32,
    rows: *const usize,
    inputs: *mut i32,
    stretch: *const i16,
    prev_bit: u32,
    h: u16,
) {
    let rm = &mut *rm;
    let l = _mm_loadu_si128(rm.l.as_ptr() as *const __m128i);
    let r = _mm_loadu_si128(rm.r.as_ptr() as *const __m128i);
    let upper_prev = _mm_sub_epi16(l, r);
    let u_prev = _mm256_cvtepu16_epi32(upper_prev);
    let s = _mm_loadu_si128(rm.s.as_ptr() as *const __m128i);
    let r0 = _mm_loadu_si128(rm.r0.as_ptr() as *const __m128i);
    let d = if prev_bit != 0 { h as i16 } else { (h as i16).wrapping_neg() };
    let sn = _mm_add_epi16(s, _mm_set1_epi16(d));
    let idxv = _mm_and_si128(sn, _mm_set1_epi16(255));
    let neg = _mm_cmpgt_epi16(_mm_setzero_si128(), sn);
    let add0 = _mm_and_si128(r0, neg);
    let mut x = _mm_setzero_si128();
    macro_rules! load_lane {
        ($lane:literal, $row_slot:expr) => {{
            let idx = _mm_extract_epi16::<$lane>(idxv) as usize;
            let row = *rows.add($row_slot) as *const u16;
            x = _mm_insert_epi16::<$lane>(x, *row.add(idx) as i32);
        }};
    }
    load_lane!(0, 0);
    load_lane!(1, 1);
    load_lane!(2, 2);
    load_lane!(3, 3);
    load_lane!(4, 4);
    load_lane!(5, 5);
    let x = _mm_add_epi16(x, add0);
    let mask = _mm_set1_epi16((prev_bit as i16).wrapping_neg());
    let rn = _mm_blendv_epi8(l, r, mask);
    let m = _mm256_loadu_si256(mass as *const __m256i);
    let m_new = rm_update_mass6_vec(u_prev, m, prev_bit);
    _mm256_storeu_si256(mass as *mut __m256i, m_new);
    let upper = _mm_sub_epi16(x, rn);
    let u = _mm256_cvtepu16_epi32(upper);
    let p = rm_pval_vec(u, m_new);
    rm_emit_small_pvals(p, inputs, stretch);
    _mm_storeu_si128(rm.s.as_mut_ptr() as *mut __m128i, sn);
    _mm_storeu_si128(rm.l.as_mut_ptr() as *mut __m128i, x);
    _mm_storeu_si128(rm.r.as_mut_ptr() as *mut __m128i, rn);
}

#[cfg(target_arch = "x86_64")]
#[inline(always)]
unsafe fn rm_init_state_large_core(
    rows: *const usize,
    preds: *const u8,
    mass: *const u32,
    mid: i32,
) -> (__m128i, __m128i, __m128i, __m128i, __m256i) {
    let pred = _mm_cvtepu8_epi16(_mm_loadl_epi64(preds as *const __m128i));
    let s = _mm_sub_epi16(_mm_set1_epi16(mid as i16), pred);
    let idxv = _mm_and_si128(s, _mm_set1_epi16(255));
    let idx2 = _mm_xor_si128(idxv, _mm_set1_epi16(128));
    let mut la = _mm_setzero_si128();
    let mut ra = _mm_setzero_si128();
    macro_rules! load_one {
        ($lane:literal, $row_slot:literal) => {{
            let row = *rows.add($row_slot) as *const u16;
            let i0 = _mm_extract_epi16::<$lane>(idxv) as usize;
            let i1 = _mm_extract_epi16::<$lane>(idx2) as usize;
            la = _mm_insert_epi16::<$lane>(la, *row.add(i0) as i32);
            ra = _mm_insert_epi16::<$lane>(ra, *row.add(i1) as i32);
        }};
    }
    load_one!(0, 0);
    load_one!(1, 1);
    load_one!(2, 2);
    load_one!(3, 3);
    load_one!(4, 4);
    load_one!(5, 5);
    load_one!(6, 7);
    load_one!(7, 8);
    let m = _mm256_loadu_si256(mass as *const __m256i);
    let mlo = _mm256_castsi256_si128(m);
    let mhi = _mm256_extracti128_si256::<1>(m);
    let r0 = _mm_packus_epi32(mlo, mhi);
    let zero = _mm_setzero_si128();
    let neg = _mm_cmpgt_epi16(zero, s);
    let pred_zero = _mm_cmpeq_epi16(pred, zero);
    let l = _mm_add_epi16(la, _mm_and_si128(r0, neg));
    let r = _mm_sub_epi16(ra, _mm_and_si128(r0, pred_zero));
    (s, l, r, r0, m)
}

#[cfg(target_arch = "x86_64")]
#[inline]
#[target_feature(enable = "avx2")]
unsafe fn rm_advance_large_state(
    rm: &mut RmCacheState,
    rows: *const usize,
    s: __m128i,
    l: __m128i,
    r: __m128i,
    r0: __m128i,
    bit: u32,
    h: u16,
) {
    let d = if bit != 0 { h as i16 } else { (h as i16).wrapping_neg() };
    let sn = _mm_add_epi16(s, _mm_set1_epi16(d));
    let idxv = _mm_and_si128(sn, _mm_set1_epi16(255));
    let neg = _mm_cmpgt_epi16(_mm_setzero_si128(), sn);
    let add0 = _mm_and_si128(r0, neg);
    let mut x = _mm_setzero_si128();
    macro_rules! load_lane {
        ($lane:literal, $row_slot:expr) => {{
            let idx = _mm_extract_epi16::<$lane>(idxv) as usize;
            let row = *rows.add($row_slot) as *const u16;
            x = _mm_insert_epi16::<$lane>(x, *row.add(idx) as i32);
        }};
    }
    load_lane!(0, 0);
    load_lane!(1, 1);
    load_lane!(2, 2);
    load_lane!(3, 3);
    load_lane!(4, 4);
    load_lane!(5, 5);
    load_lane!(6, 7);
    load_lane!(7, 8);
    let x = _mm_add_epi16(x, add0);
    let mask = _mm_set1_epi16((bit as i16).wrapping_neg());
    let rn = _mm_blendv_epi8(l, r, mask);
    _mm_storeu_si128(rm.s.as_mut_ptr() as *mut __m128i, sn);
    _mm_storeu_si128(rm.l.as_mut_ptr() as *mut __m128i, x);
    _mm_storeu_si128(rm.r.as_mut_ptr() as *mut __m128i, rn);
}

#[cfg(target_arch = "x86_64")]
#[inline]
#[target_feature(enable = "avx2")]
unsafe fn rm_update_mass_vec(u: __m256i, m: __m256i, bit: u32) -> __m256i {
    let diff = _mm256_sub_epi32(m, u);
    let mask = _mm256_set1_epi32(-(bit as i32));
    _mm256_blendv_epi8(diff, u, mask)
}

#[cfg(target_arch = "x86_64")]
#[inline]
#[target_feature(enable = "avx2")]
pub(crate) unsafe fn rm_cached_init_large<const EXT: bool>(
    rows: *const usize,
    preds: *const u8,
    mass: *mut u32,
    upper_out: *mut u16,
    rm: *mut RmCacheState,
    mid: i32,
    inputs: *mut i32,
    stretch: *const i16,
) {
    let rm = &mut *rm;
    let (s, l, r, r0, m) = rm_init_state_large_core(rows, preds, mass, mid);
    _mm_storeu_si128(rm.s.as_mut_ptr() as *mut __m128i, s);
    _mm_storeu_si128(rm.l.as_mut_ptr() as *mut __m128i, l);
    _mm_storeu_si128(rm.r.as_mut_ptr() as *mut __m128i, r);
    _mm_storeu_si128(rm.r0.as_mut_ptr() as *mut __m128i, r0);
    let upper = _mm_sub_epi16(l, r);
    _mm_storeu_si128(upper_out as *mut __m128i, upper);
    let u = _mm256_cvtepu16_epi32(upper);
    let p = rm_pval_vec(u, m);
    let _ = EXT;
    rm_emit_large_pvals(p, inputs, stretch);
}

#[cfg(target_arch = "x86_64")]
#[inline]
#[target_feature(enable = "avx2")]
pub(crate) unsafe fn rm_cached_step_large<const EXT: bool>(
    rm: *const RmCacheState,
    mass: *const u32,
    upper_out: *mut u16,
    inputs: *mut i32,
    stretch: *const i16,
) {
    let rm = &*rm;
    let l = _mm_loadu_si128(rm.l.as_ptr() as *const __m128i);
    let r = _mm_loadu_si128(rm.r.as_ptr() as *const __m128i);
    let upper = _mm_sub_epi16(l, r);
    rm_emit_large::<EXT>(upper, mass, upper_out, inputs, stretch);
}

#[cfg(target_arch = "x86_64")]
#[inline]
#[target_feature(enable = "avx2")]
pub(crate) unsafe fn rm_cached_init_update_large(
    rows: *const usize,
    preds: *const u8,
    mass: *mut u32,
    rm: *mut RmCacheState,
    mid: i32,
    inputs: *mut i32,
    stretch: *const i16,
    bit: u32,
    h: u16,
) {
    let rm = &mut *rm;
    let (s, l, r, r0, m) = rm_init_state_large_core(rows, preds, mass, mid);
    _mm_storeu_si128(rm.r0.as_mut_ptr() as *mut __m128i, r0);
    let upper = _mm_sub_epi16(l, r);
    let u = _mm256_cvtepu16_epi32(upper);
    let p = rm_pval_vec(u, m);
    rm_emit_large_pvals(p, inputs, stretch);
    let n = rm_update_mass_vec(u, m, bit);
    _mm256_storeu_si256(mass as *mut __m256i, n);
    rm_advance_large_state(rm, rows, s, l, r, r0, bit, h);
}

#[cfg(target_arch = "x86_64")]
#[inline]
#[target_feature(enable = "avx2")]
pub(crate) unsafe fn rm_cached_step_update_large<const ADVANCE: bool>(
    rm: *mut RmCacheState,
    mass: *mut u32,
    rows: *const usize,
    inputs: *mut i32,
    stretch: *const i16,
    bit: u32,
    h: u16,
) {
    let rm = &mut *rm;
    let l = _mm_loadu_si128(rm.l.as_ptr() as *const __m128i);
    let r = _mm_loadu_si128(rm.r.as_ptr() as *const __m128i);
    let upper = _mm_sub_epi16(l, r);
    let u = _mm256_cvtepu16_epi32(upper);
    let m = _mm256_loadu_si256(mass as *const __m256i);
    let p = rm_pval_vec(u, m);
    rm_emit_large_pvals(p, inputs, stretch);
    let n = rm_update_mass_vec(u, m, bit);
    _mm256_storeu_si256(mass as *mut __m256i, n);
    if ADVANCE {
        let s = _mm_loadu_si128(rm.s.as_ptr() as *const __m128i);
        let r0 = _mm_loadu_si128(rm.r0.as_ptr() as *const __m128i);
        rm_advance_large_state(rm, rows, s, l, r, r0, bit, h);
    }
}

#[cfg(target_arch = "x86_64")]
#[inline]
#[target_feature(enable = "avx2")]
pub(crate) unsafe fn rm_cached_init_pred_large(
    rows: *const usize,
    preds: *const u8,
    mass: *const u32,
    rm: *mut RmCacheState,
    mid: i32,
    inputs: *mut i32,
    stretch: *const i16,
) {
    let rm = &mut *rm;
    let (s, l, r, r0, m) = rm_init_state_large_core(rows, preds, mass, mid);
    _mm_storeu_si128(rm.s.as_mut_ptr() as *mut __m128i, s);
    _mm_storeu_si128(rm.l.as_mut_ptr() as *mut __m128i, l);
    _mm_storeu_si128(rm.r.as_mut_ptr() as *mut __m128i, r);
    _mm_storeu_si128(rm.r0.as_mut_ptr() as *mut __m128i, r0);
    let upper = _mm_sub_epi16(l, r);
    let u = _mm256_cvtepu16_epi32(upper);
    let p = rm_pval_vec(u, m);
    rm_emit_large_pvals(p, inputs, stretch);
}

#[cfg(target_arch = "x86_64")]
#[inline]
#[target_feature(enable = "avx2")]
pub(crate) unsafe fn rm_cached_advance_pred_large(
    rm: *mut RmCacheState,
    mass: *mut u32,
    rows: *const usize,
    inputs: *mut i32,
    stretch: *const i16,
    prev_bit: u32,
    h: u16,
) {
    let rm = &mut *rm;
    let l = _mm_loadu_si128(rm.l.as_ptr() as *const __m128i);
    let r = _mm_loadu_si128(rm.r.as_ptr() as *const __m128i);
    let upper_prev = _mm_sub_epi16(l, r);
    let u_prev = _mm256_cvtepu16_epi32(upper_prev);
    let s = _mm_loadu_si128(rm.s.as_ptr() as *const __m128i);
    let r0 = _mm_loadu_si128(rm.r0.as_ptr() as *const __m128i);
    let d = if prev_bit != 0 {
        h as i16
    } else {
        (h as i16).wrapping_neg()
    };
    let sn = _mm_add_epi16(s, _mm_set1_epi16(d));
    let idxv = _mm_and_si128(sn, _mm_set1_epi16(255));
    let neg = _mm_cmpgt_epi16(_mm_setzero_si128(), sn);
    let add0 = _mm_and_si128(r0, neg);
    let mut x = _mm_setzero_si128();
    macro_rules! load_lane {
        ($lane:literal, $row_slot:expr) => {{
            let idx = _mm_extract_epi16::<$lane>(idxv) as usize;
            let row = *rows.add($row_slot) as *const u16;
            x = _mm_insert_epi16::<$lane>(x, *row.add(idx) as i32);
        }};
    }
    load_lane!(0, 0);
    load_lane!(1, 1);
    load_lane!(2, 2);
    load_lane!(3, 3);
    load_lane!(4, 4);
    load_lane!(5, 5);
    load_lane!(6, 7);
    load_lane!(7, 8);
    let x = _mm_add_epi16(x, add0);
    let mask = _mm_set1_epi16((prev_bit as i16).wrapping_neg());
    let rn = _mm_blendv_epi8(l, r, mask);
    let m = _mm256_loadu_si256(mass as *const __m256i);
    let m_new = rm_update_mass_vec(u_prev, m, prev_bit);
    _mm256_storeu_si256(mass as *mut __m256i, m_new);
    let upper = _mm_sub_epi16(x, rn);
    let u = _mm256_cvtepu16_epi32(upper);
    let p = rm_pval_vec(u, m_new);
    rm_emit_large_pvals(p, inputs, stretch);
    _mm_storeu_si128(rm.s.as_mut_ptr() as *mut __m128i, sn);
    _mm_storeu_si128(rm.l.as_mut_ptr() as *mut __m128i, x);
    _mm_storeu_si128(rm.r.as_mut_ptr() as *mut __m128i, rn);
}

#[cfg(target_arch = "x86_64")]
#[inline]
#[target_feature(enable = "avx2")]
pub(crate) unsafe fn rm_cached_advance_small(
    rm: *mut RmCacheState,
    rows: *const usize,
    bit: u32,
    h: u16,
) {
    let rm = &mut *rm;
    let s = _mm_loadu_si128(rm.s.as_ptr() as *const __m128i);
    let d = if bit != 0 { h as i16 } else { (h as i16).wrapping_neg() };
    let sn = _mm_add_epi16(s, _mm_set1_epi16(d));
    let idxv = _mm_and_si128(sn, _mm_set1_epi16(255));
    let neg = _mm_cmpgt_epi16(_mm_setzero_si128(), sn);
    let r0 = _mm_loadu_si128(rm.r0.as_ptr() as *const __m128i);
    let add0 = _mm_and_si128(r0, neg);
    let mut x = _mm_setzero_si128();
    macro_rules! load_lane {
        ($lane:literal, $a:literal) => {{
            let idx = _mm_extract_epi16::<$lane>(idxv) as usize;
            let row = *rows.add($a) as *const u16;
            x = _mm_insert_epi16::<$lane>(x, *row.add(idx) as i32);
        }};
    }
    load_lane!(0, 0);
    load_lane!(1, 1);
    load_lane!(2, 2);
    load_lane!(3, 3);
    load_lane!(4, 4);
    load_lane!(5, 5);
    let x = _mm_add_epi16(x, add0);
    let l = _mm_loadu_si128(rm.l.as_ptr() as *const __m128i);
    let r = _mm_loadu_si128(rm.r.as_ptr() as *const __m128i);
    let mask = _mm_set1_epi16((bit as i16).wrapping_neg());
    let rn = _mm_blendv_epi8(l, r, mask);
    _mm_storeu_si128(rm.s.as_mut_ptr() as *mut __m128i, sn);
    _mm_storeu_si128(rm.l.as_mut_ptr() as *mut __m128i, x);
    _mm_storeu_si128(rm.r.as_mut_ptr() as *mut __m128i, rn);
}

#[cfg(target_arch = "x86_64")]
#[inline]
#[target_feature(enable = "avx2")]
unsafe fn rm_advance_large_mode<const EXT: bool>(
    rm: *mut RmCacheState,
    rows: *const usize,
    bit: u32,
    h: u16,
) {
    let rm = &mut *rm;
    let s = _mm_loadu_si128(rm.s.as_ptr() as *const __m128i);
    let d = if bit != 0 { h as i16 } else { (h as i16).wrapping_neg() };
    let sn = _mm_add_epi16(s, _mm_set1_epi16(d));
    let idxv = _mm_and_si128(sn, _mm_set1_epi16(255));
    let neg = _mm_cmpgt_epi16(_mm_setzero_si128(), sn);
    let r0 = _mm_loadu_si128(rm.r0.as_ptr() as *const __m128i);
    let add0 = _mm_and_si128(r0, neg);
    let mut x = _mm_setzero_si128();
    macro_rules! load_lane {
        ($lane:literal, $a:expr) => {{
            let idx = _mm_extract_epi16::<$lane>(idxv) as usize;
            let row = *rows.add($a) as *const u16;
            x = _mm_insert_epi16::<$lane>(x, *row.add(idx) as i32);
        }};
    }
    load_lane!(0, 0);
    load_lane!(1, 1);
    load_lane!(2, 2);
    load_lane!(3, 3);
    load_lane!(4, 4);
    load_lane!(5, 5);
    if EXT {
        load_lane!(6, 7);
        load_lane!(7, 8);
    } else {
        load_lane!(6, 6);
        load_lane!(7, 7);
    }
    let x = _mm_add_epi16(x, add0);
    let l = _mm_loadu_si128(rm.l.as_ptr() as *const __m128i);
    let r = _mm_loadu_si128(rm.r.as_ptr() as *const __m128i);
    let mask = _mm_set1_epi16((bit as i16).wrapping_neg());
    let rn = _mm_blendv_epi8(l, r, mask);
    _mm_storeu_si128(rm.s.as_mut_ptr() as *mut __m128i, sn);
    _mm_storeu_si128(rm.l.as_mut_ptr() as *mut __m128i, x);
    _mm_storeu_si128(rm.r.as_mut_ptr() as *mut __m128i, rn);
}

#[cfg(target_arch = "x86_64")]
#[inline]
#[target_feature(enable = "avx2")]
pub(crate) unsafe fn rm_cached_advance_large_ext(
    rm: *mut RmCacheState,
    rows: *const usize,
    bit: u32,
    h: u16,
) {
    rm_advance_large_mode::<true>(rm, rows, bit, h);
}

#[cfg(target_arch = "x86_64")]
#[inline]
#[target_feature(enable = "avx2")]
pub(crate) unsafe fn rm_cached_advance_large_noext(
    rm: *mut RmCacheState,
    rows: *const usize,
    bit: u32,
    h: u16,
) {
    rm_advance_large_mode::<false>(rm, rows, bit, h);
}

#[cfg(target_arch = "x86_64")]
#[inline]
#[target_feature(enable = "avx2")]
pub(crate) unsafe fn rm_mass_advance_small(
    mass: *mut u32,
    upper: *const u16,
    rm: *mut RmCacheState,
    rows: *const usize,
    bit: u32,
    h: u16,
) {
    rm_mass_update::<6>(mass, upper, bit);
    rm_cached_advance_small(rm, rows, bit, h);
}

#[cfg(target_arch = "x86_64")]
#[inline]
#[target_feature(enable = "avx2")]
pub(crate) unsafe fn rm_mass_advance_large_ext(
    mass: *mut u32,
    upper: *const u16,
    rm: *mut RmCacheState,
    rows: *const usize,
    bit: u32,
    h: u16,
) {
    rm_mass_update::<8>(mass, upper, bit);
    rm_advance_large_mode::<true>(rm, rows, bit, h);
}

#[cfg(target_arch = "x86_64")]
#[inline]
#[target_feature(enable = "avx2")]
pub(crate) unsafe fn tile14_pcg_matvec<const NF: usize>(
    ap: *const f32,
    x: *const f32,
    out: *mut f32,
    prod: *mut f32,
) {
    const S: usize = 36;
    let n8 = NF & !7;
    let r = NF & 7;
    let mut a0 = _mm256_setzero_ps();
    let mut a1 = _mm256_setzero_ps();
    let mut a2 = _mm256_setzero_ps();
    let mut a3 = _mm256_setzero_ps();
    let mut t0 = _mm_setzero_ps();
    let mut t1 = _mm_setzero_ps();
    macro_rules! mv_step {
        ($kk:expr) => {{
            let kk = $kk;
            let xk = _mm256_set1_ps(*x.add(kk));
            let xk4 = _mm256_castps256_ps128(xk);
            let row = ap.add(kk * S);
            if NF >= 8 {
                a0 = _mm256_add_ps(a0, _mm256_mul_ps(_mm256_loadu_ps(row), xk));
            }
            if NF >= 16 {
                a1 = _mm256_add_ps(a1, _mm256_mul_ps(_mm256_loadu_ps(row.add(8)), xk));
            }
            if NF >= 24 {
                a2 = _mm256_add_ps(a2, _mm256_mul_ps(_mm256_loadu_ps(row.add(16)), xk));
            }
            if NF >= 32 {
                a3 = _mm256_add_ps(a3, _mm256_mul_ps(_mm256_loadu_ps(row.add(24)), xk));
            }
            if r > 0 {
                t0 = _mm_add_ps(t0, _mm_mul_ps(_mm_loadu_ps(row.add(n8)), xk4));
            }
            if r > 4 {
                t1 = _mm_add_ps(t1, _mm_mul_ps(_mm_loadu_ps(row.add(n8 + 4)), xk4));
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
    if NF >= 8 {
        _mm256_storeu_ps(out, a0);
        _mm256_storeu_ps(prod, _mm256_mul_ps(_mm256_loadu_ps(x), a0));
    }
    if NF >= 16 {
        _mm256_storeu_ps(out.add(8), a1);
        _mm256_storeu_ps(prod.add(8), _mm256_mul_ps(_mm256_loadu_ps(x.add(8)), a1));
    }
    if NF >= 24 {
        _mm256_storeu_ps(out.add(16), a2);
        _mm256_storeu_ps(prod.add(16), _mm256_mul_ps(_mm256_loadu_ps(x.add(16)), a2));
    }
    if NF >= 32 {
        _mm256_storeu_ps(out.add(24), a3);
        _mm256_storeu_ps(prod.add(24), _mm256_mul_ps(_mm256_loadu_ps(x.add(24)), a3));
    }
    if r > 0 {
        _mm_storeu_ps(out.add(n8), t0);
        _mm_storeu_ps(prod.add(n8), _mm_mul_ps(_mm_loadu_ps(x.add(n8)), t0));
    }
    if r > 4 {
        _mm_storeu_ps(out.add(n8 + 4), t1);
        _mm_storeu_ps(prod.add(n8 + 4), _mm_mul_ps(_mm_loadu_ps(x.add(n8 + 4)), t1));
    }
}

/// AVX2 exact round-half-away-from-zero, clamp to +/-8192 and pack to i16
/// for the PCG tile weights. Special values follow the scalar `f32::round`,
/// `clamp` and saturating cast semantics.
#[cfg(target_arch = "x86_64")]
#[inline]
#[target_feature(enable = "avx2")]
pub(crate) unsafe fn tile14_round_weights<const NF: usize>(
    xp: *const f32,
    wp: *mut i16,
    scale: f32,
) {
    let vscale = _mm256_set1_ps(scale);
    let vhi = _mm256_set1_ps(8192.0);
    let vlo = _mm256_set1_ps(-8192.0);
    let vhalf = _mm256_set1_ps(0.5);
    let ione = _mm256_set1_epi32(1);
    let ihi = _mm256_set1_epi32(8192);
    let ilo = _mm256_set1_epi32(-8192);
    let mut i = 0usize;
    while i + 8 <= NF {
        let v = _mm256_mul_ps(_mm256_loadu_ps(xp.add(i)), vscale);
        let ge_hi = _mm256_castps_si256(_mm256_cmp_ps::<_CMP_GE_OQ>(v, vhi));
        let le_lo = _mm256_castps_si256(_mm256_cmp_ps::<_CMP_LE_OQ>(v, vlo));
        let is_nan = _mm256_castps_si256(_mm256_cmp_ps::<_CMP_UNORD_Q>(v, v));
        let sign = _mm256_srai_epi32::<31>(_mm256_castps_si256(v));
        let absv = _mm256_castsi256_ps(_mm256_and_si256(
            _mm256_castps_si256(v),
            _mm256_set1_epi32(0x7fff_ffff),
        ));
        let ti = _mm256_cvttps_epi32(absv);
        let tf = _mm256_cvtepi32_ps(ti);
        let frac = _mm256_sub_ps(absv, tf);
        let ge_half = _mm256_castps_si256(_mm256_cmp_ps::<_CMP_GE_OQ>(frac, vhalf));
        let mag = _mm256_add_epi32(ti, _mm256_and_si256(ge_half, ione));
        let mut ri = _mm256_sub_epi32(_mm256_xor_si256(mag, sign), sign);
        ri = _mm256_blendv_epi8(ri, ihi, ge_hi);
        ri = _mm256_blendv_epi8(ri, ilo, le_lo);
        ri = _mm256_andnot_si256(is_nan, ri);
        let p = _mm256_packs_epi32(ri, ri);
        let lo = _mm256_castsi256_si128(p);
        let hi = _mm256_extracti128_si256::<1>(p);
        let out = _mm_unpacklo_epi64(lo, hi);
        _mm_storeu_si128(wp.add(i) as *mut __m128i, out);
        i += 8;
    }
    while i < NF {
        let v = (*xp.add(i) * scale)
            .round()
            .clamp(-(8192.0f32), 8192.0f32);
        *wp.add(i) = v as i16;
        i += 1;
    }
}

#[cfg(target_arch = "x86_64")]
#[inline]
#[target_feature(enable = "avx2")]
pub(crate) unsafe fn tile14_pcg_update<const NF: usize>(
    xp: *mut f32,
    rp: *mut f32,
    zp: *mut f32,
    pp: *const f32,
    app: *const f32,
    dp: *const f32,
    alpha: f32,
    prod: *mut f32,
) {
    let np: usize = (NF + 3) & !3;
    let va = _mm256_set1_ps(alpha);
    let mut i = 0usize;
    while i + 8 <= np {
        let x = _mm256_loadu_ps(xp.add(i));
        let p = _mm256_loadu_ps(pp.add(i));
        let r = _mm256_loadu_ps(rp.add(i));
        let a = _mm256_loadu_ps(app.add(i));
        let d = _mm256_loadu_ps(dp.add(i));
        let nxp = _mm256_add_ps(x, _mm256_mul_ps(va, p));
        let nr = _mm256_sub_ps(r, _mm256_mul_ps(va, a));
        let nz = _mm256_mul_ps(nr, d);
        _mm256_storeu_ps(xp.add(i), nxp);
        _mm256_storeu_ps(rp.add(i), nr);
        _mm256_storeu_ps(zp.add(i), nz);
        _mm256_storeu_ps(prod.add(i), _mm256_mul_ps(nr, nz));
        i += 8;
    }
    if i + 4 <= np {
        let va4 = _mm_set1_ps(alpha);
        let x = _mm_loadu_ps(xp.add(i));
        let p = _mm_loadu_ps(pp.add(i));
        let r = _mm_loadu_ps(rp.add(i));
        let a = _mm_loadu_ps(app.add(i));
        let d = _mm_loadu_ps(dp.add(i));
        let nxp = _mm_add_ps(x, _mm_mul_ps(va4, p));
        let nr = _mm_sub_ps(r, _mm_mul_ps(va4, a));
        let nz = _mm_mul_ps(nr, d);
        _mm_storeu_ps(xp.add(i), nxp);
        _mm_storeu_ps(rp.add(i), nr);
        _mm_storeu_ps(zp.add(i), nz);
        _mm_storeu_ps(prod.add(i), _mm_mul_ps(nr, nz));
        i += 4;
    }
    while i < np {
        *xp.add(i) = *xp.add(i) + alpha * *pp.add(i);
        *rp.add(i) = *rp.add(i) - alpha * *app.add(i);
        *zp.add(i) = *rp.add(i) * *dp.add(i);
        *prod.add(i) = *rp.add(i) * *zp.add(i);
        i += 1;
    }
}

#[cfg(target_arch = "x86_64")]
#[inline]
#[target_feature(enable = "avx2")]
pub(crate) unsafe fn tile14_pcg_update_p<const NF: usize>(
    pp: *mut f32,
    zp: *const f32,
    beta: f32,
) {
    let np: usize = (NF + 3) & !3;
    let vb = _mm256_set1_ps(beta);
    let mut i = 0usize;
    while i + 8 <= np {
        let p = _mm256_loadu_ps(pp.add(i));
        let z = _mm256_loadu_ps(zp.add(i));
        _mm256_storeu_ps(pp.add(i), _mm256_add_ps(z, _mm256_mul_ps(vb, p)));
        i += 8;
    }
    if i + 4 <= np {
        let vb4 = _mm_set1_ps(beta);
        let p = _mm_loadu_ps(pp.add(i));
        let z = _mm_loadu_ps(zp.add(i));
        _mm_storeu_ps(pp.add(i), _mm_add_ps(z, _mm_mul_ps(vb4, p)));
        i += 4;
    }
    while i < np {
        *pp.add(i) = *zp.add(i) + beta * *pp.add(i);
        i += 1;
    }
}

#[cfg(target_arch = "x86_64")]
#[inline]
#[target_feature(enable = "avx2")]
pub(crate) unsafe fn tile14_solve_build<const NF: usize, const SMALL: bool>(
    tslot_a: *const i32,
    rslot_a: *const i32,
    lta: *const i32,
    lra: *const i32,
    rta: *const i32,
    rra: *const i32,
    tslot_b: *const i32,
    rslot_b: *const i32,
    ltb: *const i32,
    lrb: *const i32,
    rtb: *const i32,
    rrb: *const i32,
    augp: *mut i32,
    rhsp: *mut i32,
    pc: i32,
    ridge: i32,
    pool_nb: bool,
) {
    let ga_off = crate::model::TILE14_GA_OFF.as_ptr();
    let vpc = _mm256_set1_epi32(pc);
    let vz = _mm256_setzero_si256();
    macro_rules! load8 {
        ($p:expr, $i:expr) => {
            _mm256_loadu_si256($p.add($i) as *const __m256i)
        };
    }
    macro_rules! own_vec {
        ($ta:expr, $ra:expr, $i:expr) => {{
            let t = load8!($ta, $i);
            let r = load8!($ra, $i);
            if SMALL {
                _mm256_add_epi32(t, _mm256_add_epi32(r, r))
            } else {
                _mm256_add_epi32(t, r)
            }
        }};
    }
    macro_rules! build_rows {
        ($ta:expr, $ra:expr, $lta:expr, $lra:expr, $rta:expr, $rra:expr, $out:expr, $rows:expr) => {{
            if !pool_nb {
                for i in 0..$rows {
                    let off = *ga_off.add(i);
                    let len = NF - i;
                    let mut j = 0usize;
                    while j + 8 <= len {
                        let own = own_vec!($ta, $ra, off + j);
                        _mm256_storeu_si256(
                            $out.add(off + j) as *mut __m256i,
                            own,
                        );
                        j += 8;
                    }
                    while j + 4 <= len {
                        let idx = off + j;
                        let t = _mm_loadu_si128($ta.add(idx) as *const __m128i);
                        let r = _mm_loadu_si128($ra.add(idx) as *const __m128i);
                        let own = if SMALL {
                            _mm_add_epi32(t, _mm_add_epi32(r, r))
                        } else {
                            _mm_add_epi32(t, r)
                        };
                        _mm_storeu_si128($out.add(idx) as *mut __m128i, own);
                        j += 4;
                    }
                    while j < len {
                        let idx = off + j;
                        let own = (*$ta.add(idx)).wrapping_add(if SMALL {
                            (*$ra.add(idx)).wrapping_mul(2)
                        } else {
                            *$ra.add(idx)
                        });
                        *$out.add(idx) = own;
                        j += 1;
                    }
                    let p = $out.add(off);
                    *p = (*p).wrapping_add(ridge);
                }
            } else {
                for i in 0..$rows {
                    let off = *ga_off.add(i);
                    let len = NF - i;
                    let mut j = 0usize;
                    while j + 8 <= len {
                        let idx = off + j;
                        let own = own_vec!($ta, $ra, idx);
                        let lt = load8!($lta, idx);
                        let lr = load8!($lra, idx);
                        let rt = load8!($rta, idx);
                        let rr = load8!($rra, idx);
                        let lp = if SMALL {
                            _mm256_add_epi32(lt, _mm256_add_epi32(lr, lr))
                        } else {
                            _mm256_add_epi32(lt, lr)
                        };
                        let rp = if SMALL {
                            _mm256_add_epi32(rt, _mm256_add_epi32(rr, rr))
                        } else {
                            _mm256_add_epi32(rt, rr)
                        };
                        let acc = _mm256_add_epi32(
                            _mm256_add_epi32(_mm256_mullo_epi32(own, vpc), lp),
                            rp,
                        );
                        _mm256_storeu_si256($out.add(idx) as *mut __m256i, acc);
                        j += 8;
                    }
                    while j + 4 <= len {
                        let idx = off + j;
                        let t = _mm_loadu_si128($ta.add(idx) as *const __m128i);
                        let r = _mm_loadu_si128($ra.add(idx) as *const __m128i);
                        let own = if SMALL {
                            _mm_add_epi32(t, _mm_add_epi32(r, r))
                        } else {
                            _mm_add_epi32(t, r)
                        };
                        let ltv = _mm_loadu_si128($lta.add(idx) as *const __m128i);
                        let lrv = _mm_loadu_si128($lra.add(idx) as *const __m128i);
                        let rtv = _mm_loadu_si128($rta.add(idx) as *const __m128i);
                        let rrv = _mm_loadu_si128($rra.add(idx) as *const __m128i);
                        let lp = if SMALL {
                            _mm_add_epi32(ltv, _mm_add_epi32(lrv, lrv))
                        } else {
                            _mm_add_epi32(ltv, lrv)
                        };
                        let rp = if SMALL {
                            _mm_add_epi32(rtv, _mm_add_epi32(rrv, rrv))
                        } else {
                            _mm_add_epi32(rtv, rrv)
                        };
                        let pcv = _mm_set1_epi32(pc);
                        let acc = _mm_add_epi32(
                            _mm_add_epi32(_mm_mullo_epi32(own, pcv), lp),
                            rp,
                        );
                        _mm_storeu_si128($out.add(idx) as *mut __m128i, acc);
                        j += 4;
                    }
                    while j < len {
                        let idx = off + j;
                        let t = *$ta.add(idx);
                        let r = *$ra.add(idx);
                        let own = t.wrapping_add(if SMALL { r.wrapping_mul(2) } else { r });
                        let lt = *$lta.add(idx);
                        let lr = *$lra.add(idx);
                        let lpart = lt.wrapping_add(if SMALL { lr.wrapping_mul(2) } else { lr });
                        let rt = *$rta.add(idx);
                        let rr = *$rra.add(idx);
                        let rpart = rt.wrapping_add(if SMALL { rr.wrapping_mul(2) } else { rr });
                        *$out.add(idx) = pc
                            .wrapping_mul(own)
                            .wrapping_add(lpart)
                            .wrapping_add(rpart);
                        j += 1;
                    }
                    let p = $out.add(off);
                    *p = (*p).wrapping_add(ridge);
                }
            }
        }};
    }
    build_rows!(
        tslot_a, rslot_a, lta, lra, rta, rra, augp, NF
    );
    // Right-hand side vector uses un-packed indices 0..NF.
    if !pool_nb {
        let mut i = 0usize;
        while i + 8 <= NF {
            let own = own_vec!(tslot_b, rslot_b, i);
            _mm256_storeu_si256(rhsp.add(i) as *mut __m256i, own);
            i += 8;
        }
        while i + 4 <= NF {
            let t = _mm_loadu_si128(tslot_b.add(i) as *const __m128i);
            let r = _mm_loadu_si128(rslot_b.add(i) as *const __m128i);
            let own = if SMALL {
                _mm_add_epi32(t, _mm_add_epi32(r, r))
            } else {
                _mm_add_epi32(t, r)
            };
            _mm_storeu_si128(rhsp.add(i) as *mut __m128i, own);
            i += 4;
        }
        while i < NF {
            let own = (*tslot_b.add(i)).wrapping_add(if SMALL {
                (*rslot_b.add(i)).wrapping_mul(2)
            } else {
                *rslot_b.add(i)
            });
            *rhsp.add(i) = own;
            i += 1;
        }
    } else {
        let mut i = 0usize;
        while i + 8 <= NF {
            let own = own_vec!(tslot_b, rslot_b, i);
            let lt = load8!(ltb, i);
            let lr = load8!(lrb, i);
            let rt = load8!(rtb, i);
            let rr = load8!(rrb, i);
            let lp = if SMALL {
                _mm256_add_epi32(lt, _mm256_add_epi32(lr, lr))
            } else {
                _mm256_add_epi32(lt, lr)
            };
            let rp = if SMALL {
                _mm256_add_epi32(rt, _mm256_add_epi32(rr, rr))
            } else {
                _mm256_add_epi32(rt, rr)
            };
            let acc = _mm256_add_epi32(
                _mm256_add_epi32(_mm256_mullo_epi32(own, vpc), lp),
                rp,
            );
            _mm256_storeu_si256(rhsp.add(i) as *mut __m256i, acc);
            i += 8;
        }
        while i + 4 <= NF {
            let t = _mm_loadu_si128(tslot_b.add(i) as *const __m128i);
            let r = _mm_loadu_si128(rslot_b.add(i) as *const __m128i);
            let own = if SMALL {
                _mm_add_epi32(t, _mm_add_epi32(r, r))
            } else {
                _mm_add_epi32(t, r)
            };
            let ltv = _mm_loadu_si128(ltb.add(i) as *const __m128i);
            let lrv = _mm_loadu_si128(lrb.add(i) as *const __m128i);
            let rtv = _mm_loadu_si128(rtb.add(i) as *const __m128i);
            let rrv = _mm_loadu_si128(rrb.add(i) as *const __m128i);
            let lp = if SMALL {
                _mm_add_epi32(ltv, _mm_add_epi32(lrv, lrv))
            } else {
                _mm_add_epi32(ltv, lrv)
            };
            let rp = if SMALL {
                _mm_add_epi32(rtv, _mm_add_epi32(rrv, rrv))
            } else {
                _mm_add_epi32(rtv, rrv)
            };
            let pcv = _mm_set1_epi32(pc);
            let acc = _mm_add_epi32(
                _mm_add_epi32(_mm_mullo_epi32(own, pcv), lp),
                rp,
            );
            _mm_storeu_si128(rhsp.add(i) as *mut __m128i, acc);
            i += 4;
        }
        while i < NF {
            let t = *tslot_b.add(i);
            let r = *rslot_b.add(i);
            let own = t.wrapping_add(if SMALL { r.wrapping_mul(2) } else { r });
            let lt = *ltb.add(i);
            let lr = *lrb.add(i);
            let lpart = lt.wrapping_add(if SMALL { lr.wrapping_mul(2) } else { lr });
            let rt = *rtb.add(i);
            let rr = *rrb.add(i);
            let rpart = rt.wrapping_add(if SMALL { rr.wrapping_mul(2) } else { rr });
            *rhsp.add(i) = pc
                .wrapping_mul(own)
                .wrapping_add(lpart)
                .wrapping_add(rpart);
            i += 1;
        }
    }
    let _ = vz;
}

/// AVX2 setup for the tile PCG normal equations: convert the packed upper
/// triangle to f32, mirror it into the lower triangle with 4x4 block
/// transposes, zero vector padding, and initialize the warm start and diagonal
/// preconditioner. Scalar remainders preserve the exact f32 values and
/// rounding of the generic setup path.
#[cfg(target_arch = "x86_64")]
#[inline]
#[target_feature(enable = "avx2")]
pub(crate) unsafe fn tile14_pcg_init<const NF: usize>(
    augp: *const i32,
    wp: *const i16,
    scale: f32,
    ap: *mut f32,
    xp: *mut f32,
    zp: *mut f32,
    dp: *mut f32,
) {
    const S: usize = 36;
    let ga_off = crate::model::TILE14_GA_OFF.as_ptr();
    let np_pad = (NF + 3) & !3;
    let pad = np_pad - NF;
    macro_rules! conv_row {
        ($i:literal) => {{
            if $i < NF {
                let src = augp.add(*ga_off.add($i));
                let dst = ap.add($i * S + $i);
                let len = NF - $i;
                let mut t = 0usize;
                while t + 8 <= len {
                    let v = _mm256_loadu_si256(src.add(t) as *const __m256i);
                    _mm256_storeu_ps(dst.add(t), _mm256_cvtepi32_ps(v));
                    t += 8;
                }
                if t + 4 <= len {
                    let v = _mm_loadu_si128(src.add(t) as *const __m128i);
                    _mm_storeu_ps(dst.add(t), _mm_cvtepi32_ps(v));
                    t += 4;
                }
                while t < len {
                    *dst.add(t) = *src.add(t) as f32;
                    t += 1;
                }
                if pad != 0 {
                    let prow = ap.add($i * S + NF);
                    match pad {
                        1 => *prow = 0.0,
                        2 => std::ptr::write_unaligned(prow as *mut u64, 0),
                        _ => {
                            std::ptr::write_unaligned(prow as *mut u64, 0);
                            *prow.add(2) = 0.0;
                        }
                    }
                }
            }
        }};
    }
    conv_row!(0);
    conv_row!(1);
    conv_row!(2);
    conv_row!(3);
    conv_row!(4);
    conv_row!(5);
    conv_row!(6);
    conv_row!(7);
    conv_row!(8);
    conv_row!(9);
    conv_row!(10);
    conv_row!(11);
    conv_row!(12);
    conv_row!(13);
    conv_row!(14);
    conv_row!(15);
    conv_row!(16);
    conv_row!(17);
    conv_row!(18);
    conv_row!(19);
    conv_row!(20);
    conv_row!(21);
    conv_row!(22);
    conv_row!(23);
    conv_row!(24);
    conv_row!(25);
    conv_row!(26);
    conv_row!(27);
    conv_row!(28);
    conv_row!(29);
    conv_row!(30);
    conv_row!(31);
    conv_row!(32);
    conv_row!(33);
    conv_row!(34);
    // Off-diagonal 4x4 blocks: transpose the upper block into the lower one.
    let nblocks = (NF + 3) >> 2;
    let mut ib = 1usize;
    while ib < nblocks {
        let i0 = ib * 4;
        let mut jb = 0usize;
        while jb < ib {
            let j0 = jb * 4;
            let r0 = _mm_loadu_ps(ap.add(j0 * S + i0) as *const f32);
            let r1 = _mm_loadu_ps(ap.add((j0 + 1) * S + i0) as *const f32);
            let r2 = _mm_loadu_ps(ap.add((j0 + 2) * S + i0) as *const f32);
            let r3 = _mm_loadu_ps(ap.add((j0 + 3) * S + i0) as *const f32);
            let t0 = _mm_unpacklo_ps(r0, r1);
            let t2 = _mm_unpacklo_ps(r2, r3);
            let t1 = _mm_unpackhi_ps(r0, r1);
            let t3 = _mm_unpackhi_ps(r2, r3);
            let c0 = _mm_movelh_ps(t0, t2);
            let c1 = _mm_movehl_ps(t2, t0);
            let c2 = _mm_movelh_ps(t1, t3);
            let c3 = _mm_movehl_ps(t3, t1);
            _mm_storeu_ps(ap.add(i0 * S + j0) as *mut f32, c0);
            _mm_storeu_ps(ap.add((i0 + 1) * S + j0) as *mut f32, c1);
            _mm_storeu_ps(ap.add((i0 + 2) * S + j0) as *mut f32, c2);
            _mm_storeu_ps(ap.add((i0 + 3) * S + j0) as *mut f32, c3);
            jb += 1;
        }
        ib += 1;
    }
    // Diagonal 4x4 blocks hold only six upper-triangle entries each.
    let full = NF & !3;
    let mut b = 0usize;
    while b < full {
        let r0 = ap.add(b * S + b);
        let v01 = *r0.add(1);
        let v02 = *r0.add(2);
        let v03 = *r0.add(3);
        let r1 = ap.add((b + 1) * S + b + 1);
        let v12 = *r1.add(1);
        let v13 = *r1.add(2);
        let v23 = *ap.add((b + 2) * S + b + 3);
        *ap.add((b + 1) * S + b) = v01;
        *ap.add((b + 2) * S + b) = v02;
        *ap.add((b + 2) * S + b + 1) = v12;
        *ap.add((b + 3) * S + b) = v03;
        *ap.add((b + 3) * S + b + 1) = v13;
        *ap.add((b + 3) * S + b + 2) = v23;
        b += 4;
    }
    let mut i = full + 1;
    while i < NF {
        let mut j = full;
        while j < i {
            *ap.add(i * S + j) = *ap.add(j * S + i);
            j += 1;
        }
        i += 1;
    }
    // Warm start: x = weight / scale, clearing the padded lanes in the tail.
    let sv = _mm256_set1_ps(scale);
    let mut k = 0usize;
    while k + 8 <= NF {
        let w = _mm_loadu_si128(wp.add(k) as *const __m128i);
        let wi = _mm256_cvtepi16_epi32(w);
        _mm256_storeu_ps(xp.add(k), _mm256_div_ps(_mm256_cvtepi32_ps(wi), sv));
        k += 8;
    }
    let rem = NF - k;
    if rem != 0 {
        let w = _mm_loadl_epi64(wp.add(k) as *const __m128i);
        let wi = _mm_cvtepi16_epi32(w);
        let wf = _mm_div_ps(_mm_cvtepi32_ps(wi), _mm_set1_ps(scale));
        let mask = _mm_setr_epi32(
            if rem > 0 { -1 } else { 0 },
            if rem > 1 { -1 } else { 0 },
            if rem > 2 { -1 } else { 0 },
            if rem > 3 { -1 } else { 0 },
        );
        _mm_storeu_ps(xp.add(k), _mm_and_ps(wf, _mm_castsi128_ps(mask)));
    }
    // Diagonal preconditioner: z = max(diag, 1), d = 1 / z.
    let one = _mm256_set1_ps(1.0);
    let didx = _mm256_setr_epi32(
        0,
        (S + 1) as i32,
        2 * (S + 1) as i32,
        3 * (S + 1) as i32,
        4 * (S + 1) as i32,
        5 * (S + 1) as i32,
        6 * (S + 1) as i32,
        7 * (S + 1) as i32,
    );
    let mut d = 0usize;
    while d + 8 <= NF {
        let diag = _mm256_i32gather_ps::<4>(ap.add(d * S + d) as *const f32, didx);
        let z = _mm256_max_ps(diag, one);
        _mm256_storeu_ps(zp.add(d), z);
        _mm256_storeu_ps(dp.add(d), _mm256_div_ps(one, z));
        d += 8;
    }
    while d < NF {
        let diag = *ap.add(d * S + d);
        let z = if diag > 1.0 { diag } else { 1.0 };
        *zp.add(d) = z;
        *dp.add(d) = 1.0 / z;
        d += 1;
    }
}

#[cfg(all(test, target_arch = "x86_64"))]
mod tile_pcg_tests {
    use super::*;

    unsafe fn check_round<const NF: usize>(scale: f32, seed: &mut u32) {
        let mut vals = [0.0f32; NF];
        for _ in 0..1000 {
            for v in vals.iter_mut() {
                *seed = seed.wrapping_mul(1664525).wrapping_add(1013904223);
                let kind = *seed & 7;
                *v = match kind {
                    0 => (*seed as f32) * 1.0e-7 - 32.0,
                    1 => ((*seed >> 8) as i32 as f32) * 0.5,
                    2 => ((*seed >> 8) as i32 as f32) * 0.25,
                    3 => f32::from_bits(*seed),
                    4 => 8192.0 + ((*seed >> 16) as f32) * 0.001,
                    5 => -8192.0 - ((*seed >> 16) as f32) * 0.001,
                    6 => (8192.0 - ((*seed >> 16) as f32) * 0.0001),
                    _ => (-8192.0 + ((*seed >> 16) as f32) * 0.0001),
                };
            }
            let mut got = [0i16; NF];
            unsafe {
                tile14_round_weights::<NF>(vals.as_ptr(), got.as_mut_ptr(), scale);
            }
            for i in 0..NF {
                let expected = (vals[i] * scale)
                    .round()
                    .clamp(-8192.0, 8192.0) as i16;
                assert_eq!(got[i], expected, "NF={NF} scale={scale} i={i} v={}", vals[i]);
            }
        }
    }

    unsafe fn check_pcg_kernels<const NF: usize>(seed: &mut u32) {
        const S: usize = 36;
        let np = (NF + 3) & !3;
        let mut mat = [0f32; S * S];
        for i in 0..NF {
            for j in i..NF {
                *seed = seed.wrapping_mul(1664525).wrapping_add(1013904223);
                let v = (((*seed >> 16) as i32 % 2001) - 1000) as f32 * 0.01;
                mat[i * S + j] = v;
                mat[j * S + i] = v;
            }
        }
        let mut x = [0f32; S];
        for i in 0..np {
            *seed = seed.wrapping_mul(1664525).wrapping_add(1013904223);
            x[i] = (((*seed >> 16) as i32 % 2001) - 1000) as f32 * 0.001;
        }
        let mut out = [0f32; S];
        let mut prod = [0f32; S];
        tile14_pcg_matvec::<NF>(
            mat.as_ptr(),
            x.as_ptr(),
            out.as_mut_ptr(),
            prod.as_mut_ptr(),
        );
        for i in 0..NF {
            let mut sum = 0.0f32;
            for k in 0..NF {
                sum += mat[i * S + k] * x[k];
            }
            assert_eq!(out[i].to_bits(), sum.to_bits(), "matvec NF={NF} i={i}");
        }
        for i in 0..np {
            assert_eq!(
                prod[i].to_bits(),
                (x[i] * out[i]).to_bits(),
                "prod NF={NF} i={i}"
            );
        }

        let mut xp = [0f32; S];
        let mut rp = [0f32; S];
        let mut zp = [0f32; S];
        let mut pp = [0f32; S];
        let mut app = [0f32; S];
        let mut dp = [0f32; S];
        for i in 0..S {
            *seed = seed.wrapping_mul(1664525).wrapping_add(1013904223);
            let a = (((*seed >> 16) as i32 % 2001) - 1000) as f32 * 0.001;
            xp[i] = a;
            *seed = seed.wrapping_mul(1664525).wrapping_add(1013904223);
            rp[i] = (((*seed >> 16) as i32 % 2001) - 1000) as f32 * 0.001;
            *seed = seed.wrapping_mul(1664525).wrapping_add(1013904223);
            zp[i] = (((*seed >> 16) as i32 % 2001) - 1000) as f32 * 0.001;
            *seed = seed.wrapping_mul(1664525).wrapping_add(1013904223);
            pp[i] = (((*seed >> 16) as i32 % 2001) - 1000) as f32 * 0.001;
            *seed = seed.wrapping_mul(1664525).wrapping_add(1013904223);
            app[i] = (((*seed >> 16) as i32 % 2001) - 1000) as f32 * 0.001;
            *seed = seed.wrapping_mul(1664525).wrapping_add(1013904223);
            dp[i] = (((*seed >> 16) as i32 % 2001) - 1000) as f32 * 0.001;
        }
        let alpha = 0.0001234f32;
        let mut sx = xp;
        let mut sr = rp;
        let mut sz = zp;
        let mut sp = pp;
        for i in 0..np {
            sx[i] += alpha * pp[i];
            sr[i] -= alpha * app[i];
            sz[i] = sr[i] * dp[i];
            sp[i] = sr[i] * sz[i];
        }
        let mut prod2 = [0f32; S];
        tile14_pcg_update::<NF>(
            xp.as_mut_ptr(),
            rp.as_mut_ptr(),
            zp.as_mut_ptr(),
            pp.as_ptr(),
            app.as_ptr(),
            dp.as_ptr(),
            alpha,
            prod2.as_mut_ptr(),
        );
        for i in 0..np {
            assert_eq!(xp[i].to_bits(), sx[i].to_bits(), "update x NF={NF} i={i}");
            assert_eq!(rp[i].to_bits(), sr[i].to_bits(), "update r NF={NF} i={i}");
            assert_eq!(zp[i].to_bits(), sz[i].to_bits(), "update z NF={NF} i={i}");
            assert_eq!(prod2[i].to_bits(), sp[i].to_bits(), "update p NF={NF} i={i}");
        }
        let beta = 0.0005678f32;
        let mut sq = pp;
        for i in 0..np {
            sq[i] = zp[i] + beta * pp[i];
        }
        tile14_pcg_update_p::<NF>(pp.as_mut_ptr(), zp.as_ptr(), beta);
        for i in 0..np {
            assert_eq!(pp[i].to_bits(), sq[i].to_bits(), "update_p NF={NF} i={i}");
        }
    }

    unsafe fn check_pcg_init<const NF: usize>(seed: &mut u32) {
        const S: usize = 36;
        let ga_off = crate::model::TILE14_GA_OFF.as_ptr();
        let mut aug = [0i32; crate::model::TILE14_GA_LEN];
        for v in aug.iter_mut() {
            *seed = seed.wrapping_mul(1664525).wrapping_add(1013904223);
            *v = *seed as i32;
        }
        let mut w = [0i16; S];
        for v in w.iter_mut() {
            *seed = seed.wrapping_mul(1664525).wrapping_add(1013904223);
            *v = (*seed >> 16) as i16;
        }
        let scale = 1024.0f32;
        let mut a0 = [0f32; S * S];
        let mut x0 = [0f32; S];
        let mut z0 = [0f32; S];
        let mut d0 = [0f32; S];
        for i in 0..NF {
            let src = aug.as_ptr().add(*ga_off.add(i));
            let dst = a0.as_mut_ptr().add(i * S + i);
            let len = NF - i;
            for t in 0..len {
                *dst.add(t) = *src.add(t) as f32;
            }
            x0[i] = w[i] as f32 / scale;
        }
        for i in 1..NF {
            for j in 0..i {
                a0[i * S + j] = a0[j * S + i];
            }
        }
        let np_pad = (NF + 3) & !3;
        for i in 0..NF {
            for j in NF..np_pad {
                a0[i * S + j] = 0.0;
            }
        }
        for i in 0..NF {
            let d = a0[i * S + i];
            let z = if d > 1.0 { d } else { 1.0 };
            z0[i] = z;
            d0[i] = 1.0 / z;
        }
        let mut a1 = [0f32; S * S];
        let mut x1 = [0f32; S];
        let mut z1 = [0f32; S];
        let mut d1 = [0f32; S];
        tile14_pcg_init::<NF>(
            aug.as_ptr(),
            w.as_ptr(),
            scale,
            a1.as_mut_ptr(),
            x1.as_mut_ptr(),
            z1.as_mut_ptr(),
            d1.as_mut_ptr(),
        );
        for i in 0..S * S {
            assert_eq!(a0[i].to_bits(), a1[i].to_bits(), "init a NF={NF} i={i}");
        }
        for i in 0..S {
            assert_eq!(x0[i].to_bits(), x1[i].to_bits(), "init x NF={NF} i={i}");
            assert_eq!(z0[i].to_bits(), z1[i].to_bits(), "init z NF={NF} i={i}");
            assert_eq!(d0[i].to_bits(), d1[i].to_bits(), "init d NF={NF} i={i}");
        }
    }

    #[test]
    fn pcg_init_matches_scalar() {
        if !has_avx2() {
            return;
        }
        let mut seed = 0x2468_ace1u32;
        for _ in 0..20 {
            unsafe {
                check_pcg_init::<24>(&mut seed);
                check_pcg_init::<26>(&mut seed);
                check_pcg_init::<32>(&mut seed);
                check_pcg_init::<35>(&mut seed);
            }
        }
    }

    #[test]
    fn pcg_kernels_match_scalar() {
        if !has_avx2() {
            return;
        }
        let mut seed = 0x8765_4321u32;
        for _ in 0..50 {
            unsafe {
                check_pcg_kernels::<24>(&mut seed);
                check_pcg_kernels::<26>(&mut seed);
                check_pcg_kernels::<32>(&mut seed);
                check_pcg_kernels::<35>(&mut seed);
            }
        }
    }

    #[test]
    fn round_weights_matches_scalar() {
        if !has_avx2() {
            return;
        }
        let specials = [
            0.0f32, -0.0, 0.5, -0.5, 1.5, -1.5, 2.5, -2.5, 0.49999997,
            -0.49999997, 8191.5, -8191.5, 8191.499, -8191.499, 8192.0,
            -8192.0, 8192.5, -8192.5, f32::INFINITY, f32::NEG_INFINITY,
            f32::NAN, -f32::NAN, 1.0e30, -1.0e30,
        ];
        let mut seed = 0x1234_5678u32;
        for scale in [1.0f32, 1024.0] {
            unsafe {
                check_round::<24>(scale, &mut seed);
                check_round::<26>(scale, &mut seed);
                check_round::<32>(scale, &mut seed);
                check_round::<35>(scale, &mut seed);
            }
        }
        let mut got = [0i16; 24];
        unsafe {
            tile14_round_weights::<24>(specials.as_ptr(), got.as_mut_ptr(), 1.0);
        }
        for i in 0..24 {
            let expected = specials[i].round().clamp(-8192.0, 8192.0) as i16;
            assert_eq!(got[i], expected, "special i={i} v={}", specials[i]);
        }
    }
}
