//! Adaptive probability counters.
//!
//! Each slot stores a 16 bit probability and an 8 bit observation count. The
//! adaptation rate starts fast (so new contexts learn quickly) and slows down
//! as the count grows, capped at a fixed rate so local statistics can still
//! shift. This is the same idea as the StateMap in lpaq, without the state
//! machine: a context slot *is* the predictor.
//!
//! Slot layout: low 16 bits = p (probability of a 1, scaled to 65536),
//! bits 16..24 = count (capped at `limit`).

pub const DEFAULT_LIMIT: u32 = 127;

const fn shift_for(n: u32) -> u32 {
    let mut v = n + 1;
    let mut bits = 0u32;
    while v > 1 {
        v >>= 1;
        bits += 1;
    }
    if 1 + bits > 7 {
        7
    } else {
        1 + bits
    }
}

/// R49: one immutable row per counter limit. Each entry packs the adaptation
/// shift in the low byte and the count-increment flag in bit 16.
static UPDATE_ROWS: std::sync::LazyLock<Box<[[u32; 256]; 256]>> =
    std::sync::LazyLock::new(|| {
        let mut rows = Box::new([[0u32; 256]; 256]);
        for (limit, row) in rows.iter_mut().enumerate() {
            let lim = (limit as u32).clamp(4, 255);
            for (n, word) in row.iter_mut().enumerate() {
                let carry = ((n as u32) < lim) as u32;
                *word = shift_for(n as u32) | (carry << 16);
            }
        }
        rows
    });

pub struct CounterTable {
    slots: Vec<u32>,
    mask: usize,
    update_row: &'static [u32; 256],
}

impl CounterTable {
    pub fn new(bits: u32) -> Self {
        Self::with_limit(bits, DEFAULT_LIMIT)
    }

    pub fn with_limit(bits: u32, limit: u32) -> Self {
        let bits = bits.clamp(4, 26);
        let size = 1usize << bits;
        let limit = limit.clamp(4, 255);
        let rows = std::sync::LazyLock::force(&UPDATE_ROWS);
        Self {
            slots: vec![0x8000u32; size],
            mask: size - 1,
            update_row: &rows[limit as usize],
        }
    }

    #[inline]
    pub fn mask(&self) -> usize {
        self.mask
    }

    #[inline(always)]
    pub fn slots_ptr(&self) -> *const u32 {
        self.slots.as_ptr()
    }

    #[inline(always)]
    pub fn slots_ptr_mut(&mut self) -> *mut u32 {
        self.slots.as_mut_ptr()
    }

    #[inline(always)]
    pub fn update_row_ptr(&self) -> *const u32 {
        self.update_row.as_ptr()
    }

    /// Shared update row for all tables created with `limit`.
    #[inline]
    pub fn row_for_limit(limit: u32) -> &'static [u32; 256] {
        let rows = std::sync::LazyLock::force(&UPDATE_ROWS);
        &rows[limit.clamp(4, 255) as usize]
    }

    #[inline(always)]
    pub fn prefetch_premasked(&self, idx: usize) {
        debug_assert!(idx < self.slots.len());
        let ptr = unsafe { self.slots.as_ptr().add(idx) };
        crate::tables::prefetch_l1_ptr(ptr);
    }

    /// 12 bit probability for slot `idx`.
    #[inline(always)]
    pub fn p(&self, idx: usize) -> i32 {
        self.p_premasked(idx & self.mask)
    }

    /// 12 bit probability for an `idx` already masked to table size.
    #[inline(always)]
    pub fn p_premasked(&self, idx: usize) -> i32 {
        debug_assert!(idx < self.slots.len());
        // SAFETY: `mask == slots.len() - 1` and callers mask the index.
        let s = unsafe { *self.slots.get_unchecked(idx) };
        let p16 = (s & 0xffff) as i32;
        let p = (p16 + 8) >> 4;
        if (p.wrapping_sub(1) as u32) < 4095 {
            p
        } else if p == 0 {
            1
        } else {
            4095
        }
    }

    /// Unclamped 0..=4096 quantised probability for flat-top5 padded stretch
    /// lookups.
    #[inline(always)]
    pub fn raw_premasked(&self, idx: usize) -> usize {
        debug_assert!(idx < self.slots.len());
        // SAFETY: callers mask the index.
        let s = unsafe { *self.slots.get_unchecked(idx) };
        let p16 = (s & 0xffff) as i32;
        ((p16 + 8) >> 4) as usize
    }

    #[inline]
    pub fn update(&mut self, idx: usize, bit: u32) {
        self.update_premasked(idx & self.mask, bit);
    }

    #[inline(always)]
    pub fn update_premasked(&mut self, idx: usize, bit: u32) {
        debug_assert!(idx < self.slots.len());
        // SAFETY: see `p_premasked`.
        let s = unsafe { *self.slots.get_unchecked(idx) };
        let p = (s & 0xffff) as i32;
        let n = s >> 16;
        let target = (bit as i32) * 65535;
        debug_assert!(n < 256);
        // SAFETY: `n` starts at zero and is capped at the row's limit, so `n`
        // is always in 0..=255.
        let word = unsafe { *self.update_row.get_unchecked(n as usize) };
        let shift = (word & 0xff) as i32;
        let d = (target - p) >> shift;
        let carry = word & 0x0001_0000;
        unsafe {
            *self.slots.get_unchecked_mut(idx) =
                s.wrapping_add(d as u32).wrapping_add(carry);
        }
    }

    /// R46: precomputed `target = 65535 * bit` variant for batched updates.
    #[inline(always)]
    pub fn update_premasked_target(&mut self, idx: usize, target: i32) {
        let row = self.update_row;
        self.update_premasked_target_row(idx, target, row);
    }

    /// Batched update with the update-row pointer hoisted by the caller.
    #[inline(always)]
    pub fn update_premasked_target_row(
        &mut self,
        idx: usize,
        target: i32,
        update_row: &[u32; 256],
    ) {
        debug_assert!(idx < self.slots.len());
        // SAFETY: see `p_premasked`.
        let s = unsafe { *self.slots.get_unchecked(idx) };
        let p = (s & 0xffff) as i32;
        let n = s >> 16;
        debug_assert!(n < 256);
        // SAFETY: `n` starts at zero and is capped at the row's limit, so `n`
        // is always in 0..=255.
        let word = unsafe { *update_row.get_unchecked(n as usize) };
        let shift = (word & 0xff) as i32;
        let d = (target - p) >> shift;
        let carry = word & 0x0001_0000;
        unsafe {
            *self.slots.get_unchecked_mut(idx) =
                s.wrapping_add(d as u32).wrapping_add(carry);
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn premasked_target_update_matches_update_for_all_bits() {
        let mut a = CounterTable::with_limit(12, 15);
        let mut b = CounterTable::with_limit(12, 15);
        for step in 0..512usize {
            let idx = (step * 37 + 11) & 4095;
            let bit = ((step * 13 + 5) & 1) as u32;
            a.update(idx, bit);
            b.update_premasked_target(idx, bit as i32 * 65535);
            assert_eq!(a.slots, b.slots, "step {step}");
        }
        // Premasked update works for an unmasked-equivalent index already
        // reduced to the table mask.
        for idx in [0usize, 1, 2047, 4095] {
            let mut c = CounterTable::with_limit(12, 15);
            let mut d = CounterTable::with_limit(12, 15);
            for bit in [0u32, 1, 1, 0, 1] {
                c.update(idx, bit);
                d.update_premasked_target(idx & d.mask(), bit as i32 * 65535);
                assert_eq!(c.slots, d.slots);
            }
        }
    }

    #[test]
    fn learns_ones() {
        let mut c = CounterTable::new(4);
        for _ in 0..200 {
            c.update(3, 1);
        }
        assert!(c.p(3) > 3900);
    }

    #[test]
    fn learns_zeros() {
        let mut c = CounterTable::new(4);
        for _ in 0..200 {
            c.update(3, 0);
        }
        assert!(c.p(3) < 200);
    }

    #[test]
    fn adapts_to_change() {
        let mut c = CounterTable::new(4);
        for _ in 0..400 {
            c.update(1, 1);
        }
        assert!(c.p(1) > 3800);
        for _ in 0..400 {
            c.update(1, 0);
        }
        assert!(c.p(1) < 300);
    }

    #[test]
    fn probability_stays_in_range() {
        let mut c = CounterTable::new(4);
        for i in 0..10_000 {
            c.update(0, (i % 3 == 0) as u32);
            let p = c.p(0);
            assert!((1..4096).contains(&p));
        }
    }

    #[test]
    fn different_limits_work() {
        for limit in [4u32, 15, 63, 255] {
            let mut c = CounterTable::with_limit(4, limit);
            for _ in 0..1000 {
                c.update(0, 1);
            }
            assert!(c.p(0) > 3900);
        }
    }

    #[test]
    fn padded_stretch_matches_clamped_all_states_both_directions() {
        let padded = std::sync::LazyLock::force(&crate::tables::STRETCH_PADDED);
        let stretch = std::sync::LazyLock::force(&crate::tables::STRETCH);
        let mut c = CounterTable::with_limit(4, 127);
        for p16 in 0..=65535u32 {
            c.slots[0] = p16;
            let p = c.p_premasked(0) as usize;
            let raw = c.raw_premasked(0);
            assert_eq!(padded[raw], stretch[p], "p16={p16}");
            assert_eq!(padded[4096 - raw], stretch[4096 - p], "inv p16={p16}");
        }
    }

    #[test]
    fn additive_update_matches_reference() {
        for limit in [4u32, 15, 31, 63, 255] {
            let mut c = CounterTable::with_limit(4, limit);
            for p in [0u32, 1, 8, 32767, 32768, 65534, 65535] {
                for bit in 0..=1u32 {
                    for n in 0..=limit {
                        c.slots[0] = (n << 16) | p;
                        c.update_premasked(0, bit);
                        let target = (bit as i32) * 65535;
                        let shift = shift_for(n) as i32;
                        let np = (p as i32) + ((target - p as i32) >> shift);
                        let nn = (n + 1).min(limit);
                        let want = (np as u32 & 0xffff) | (nn << 16);
                        assert_eq!(c.slots[0], want, "limit={limit} p={p} bit={bit} n={n}");
                    }
                }
            }
        }
        // Exhaust every packed row entry up to each limit for both bits.
        for limit in 4u32..=255 {
            let mut c = CounterTable::with_limit(4, limit);
            for n in 0..=limit {
                for bit in 0..=1u32 {
                    c.slots[0] = (n << 16) | 12345;
                    c.update_premasked(0, bit);
                    let shift = shift_for(n) as i32;
                    let np = 12345 + (((bit as i32) * 65535 - 12345) >> shift);
                    let nn = (n + 1).min(limit);
                    let want = (np as u32 & 0xffff) | (nn << 16);
                    assert_eq!(c.slots[0], want, "limit={limit} bit={bit} n={n}");
                }
            }
        }
    }
}
