//! Carryless binary arithmetic coder (the one used by lpaq/paq8, 12 bit probabilities).
//!
//! `p` is the probability that the next bit is a 1, scaled to 0..4096.
//! Encoder and decoder must call `encode`/`decode` with identical `p` values.

pub struct Encoder {
    x1: u32,
    x2: u32,
    out: Vec<u8>,
}

impl Encoder {
    pub fn new() -> Self {
        Self::with_capacity(0)
    }

    pub fn with_capacity(capacity: usize) -> Self {
        Self {
            x1: 0,
            x2: 0xffff_ffff,
            out: Vec::with_capacity(capacity),
        }
    }

    #[inline(always)]
    pub fn encode(&mut self, bit: u32, p: u32) {
        debug_assert!((1..4096).contains(&p));
        let range = (self.x2 - self.x1) as u64;
        let xmid = self.x1 + ((range * p as u64) >> 12) as u32;
        if bit != 0 {
            self.x2 = xmid;
        } else {
            self.x1 = xmid + 1;
        }
        while (self.x1 ^ self.x2) < (1 << 24) {
            self.out.push((self.x2 >> 24) as u8);
            self.x1 <<= 8;
            self.x2 = (self.x2 << 8) | 255;
        }
    }

    #[inline(always)]
    pub fn encode_byte_probs(&mut self, byte: u8, probs: &[u16; 8]) {
        let mut x1 = self.x1;
        let mut x2 = self.x2;
        for k in 0..8usize {
            let bit = ((byte >> (7 - k)) & 1) as u32;
            let p = probs[k] as u32;
            let range = (x2 - x1) as u64;
            let xmid = x1 + ((range * p as u64) >> 12) as u32;
            if bit != 0 {
                x2 = xmid;
            } else {
                x1 = xmid + 1;
            }
            if (x1 ^ x2) < (1 << 24) {
                loop {
                    self.out.push((x2 >> 24) as u8);
                    x1 <<= 8;
                    x2 = (x2 << 8) | 255;
                    if (x1 ^ x2) >= (1 << 24) {
                        break;
                    }
                }
            }
        }
        self.x1 = x1;
        self.x2 = x2;
    }

    /// Flush the coder. Four bytes are written though only the first two are
    /// strictly needed; the decoder simply ignores the surplus.
    pub fn finish(mut self) -> Vec<u8> {
        for _ in 0..4 {
            self.out.push((self.x1 >> 24) as u8);
            self.x1 <<= 8;
        }
        self.out
    }
}

impl Default for Encoder {
    fn default() -> Self {
        Self::new()
    }
}

pub struct Decoder<'a> {
    x1: u32,
    x2: u32,
    x: u32,
    cur: usize,
    end: usize,
    _marker: core::marker::PhantomData<&'a [u8]>,
}

impl<'a> Decoder<'a> {
    pub fn new(data: &'a [u8]) -> Self {
        let start = data.as_ptr() as usize;
        let mut d = Self {
            x1: 0,
            x2: 0xffff_ffff,
            x: 0,
            cur: start,
            end: start + data.len(),
            _marker: core::marker::PhantomData,
        };
        for _ in 0..4 {
            d.x = (d.x << 8) | d.next_byte() as u32;
        }
        d
    }

    #[inline(always)]
    fn next_byte(&mut self) -> u8 {
        if self.cur < self.end {
            let b = unsafe { *(self.cur as *const u8) };
            self.cur += 1;
            b
        } else {
            self.cur += 1;
            0
        }
    }

    #[inline(always)]
    pub fn decode_raw(&mut self, p: u32) -> u32 {
        debug_assert!((1..4096).contains(&p));
        let range = (self.x2 - self.x1) as u64;
        let xmid = self.x1 + ((range * p as u64) >> 12) as u32;
        if self.x <= xmid {
            self.x2 = xmid;
            1
        } else {
            self.x1 = xmid + 1;
            0
        }
    }

    #[inline(always)]
    pub fn renorm(&mut self) {
        while (self.x1 ^ self.x2) < (1 << 24) {
            self.x1 <<= 8;
            self.x2 = (self.x2 << 8) | 255;
            self.x = (self.x << 8) | self.next_byte() as u32;
        }
    }

    #[inline(always)]
    pub fn decode(&mut self, p: u32) -> u32 {
        let bit = self.decode_raw(p);
        self.renorm();
        bit
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    fn pseudo_bits(n: usize) -> Vec<u32> {
        let mut s = 0x1234_5678u32;
        (0..n)
            .map(|_| {
                s ^= s << 13;
                s ^= s >> 17;
                s ^= s << 5;
                s & 1
            })
            .collect()
    }

    #[test]
    fn roundtrip_random_bits() {
        let bits = pseudo_bits(100_000);
        let mut e = Encoder::new();
        let mut s = 0xdead_beefu32;
        for &b in &bits {
            s ^= s << 13;
            s ^= s >> 17;
            s ^= s << 5;
            let p = 100 + (s % 3800);
            e.encode(b, p);
        }
        let coded = e.finish();
        let mut d = Decoder::new(&coded);
        let mut s = 0xdead_beefu32;
        for (i, &b) in bits.iter().enumerate() {
            s ^= s << 13;
            s ^= s >> 17;
            s ^= s << 5;
            let p = 100 + (s % 3800);
            assert_eq!(d.decode(p), b, "bit {i}");
        }
    }

    #[test]
    fn skewed_bits_compress() {
        let bits = vec![1u32; 100_000];
        let mut e = Encoder::new();
        for &b in &bits {
            e.encode(b, 4000);
        }
        let coded = e.finish();
        assert!(coded.len() < 100_000 / 40, "got {} bytes", coded.len());
        let mut d = Decoder::new(&coded);
        for &b in &bits {
            assert_eq!(d.decode(4000), b);
        }
    }

    #[test]
    fn extreme_probabilities() {
        for p in [1u32, 2, 4094, 4095] {
            let bits: Vec<u32> = (0..20_000).map(|i| (i % 97 == 0) as u32).collect();
            let mut e = Encoder::new();
            for &b in &bits {
                e.encode(b, p);
            }
            let coded = e.finish();
            let mut d = Decoder::new(&coded);
            for &b in &bits {
                assert_eq!(d.decode(p), b);
            }
        }
    }
}
