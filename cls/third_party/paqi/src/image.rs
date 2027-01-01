//! Image container types and the reversible colour transform.



#[derive(Clone, Debug, PartialEq, Eq)]
pub struct ImageData {
    pub width: u32,
    pub height: u32,
    pub channels: u8,
    pub bits: u8,
    pub samples: Vec<u16>,
}

impl ImageData {
    pub fn expected_samples(&self) -> usize {
        self.width as usize * self.height as usize * self.channels as usize
    }
}

/// Reversible colour transforms for multi-channel images.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum ColorMode {
    /// Pick a reversible difference transform for colour images and None for
    /// one/two-channel images.
    Auto,
    /// No transform.
    None,
    /// Store R-G, G, B-G as wrapping differences.
    Diff,
    /// Store B-R, G-R, R as wrapping differences.
    DiffAlt,
    /// Store B, G, R without channel differencing.
    RawBGR,
    /// Store R-B, G-B, B as wrapping differences around blue.
    DiffRB,
    /// Store B, R, G without channel differencing.
    RawBRG,
    /// Store B-G, G, R.
    MixBGR,
    /// Store B-R, R, G-R.
    DiffBR,
    /// Store G-B, B, R-B.
    DiffRBAlt,
    /// Store G, R-G, B-G with the raw green lane first.
    DiffGFirst,
    /// Store R-B, G-R, R.
    DiffRHybrid,
    /// Store R-B, B-G, B.
    DiffRBFlipG,
    /// Store B-R, G-B, B.
    DiffRBFlipR,
    /// Store G, R, B-G.
    MixGR,
    /// Store G-R, R, B-R.
    DiffRCenter,
    /// Store G, R-G, G-B.
    DiffGFlipB,
    /// Store B-R, R-G, R.
    DiffAltFlipG,
}

impl ColorMode {
    pub fn to_u8(self) -> u8 {
        match self {
            ColorMode::Auto => 0,
            ColorMode::None => 1,
            ColorMode::Diff => 2,
            ColorMode::DiffAlt => 3,
            ColorMode::RawBGR => 4,
            ColorMode::DiffRB => 5,
            ColorMode::RawBRG => 6,
            ColorMode::MixBGR => 7,
            ColorMode::DiffBR => 8,
            ColorMode::DiffRBAlt => 9,
            ColorMode::DiffGFirst => 10,
            ColorMode::DiffRHybrid => 11,
            ColorMode::DiffRBFlipG => 12,
            ColorMode::DiffRBFlipR => 13,
            ColorMode::MixGR => 14,
            ColorMode::DiffRCenter => 15,
            ColorMode::DiffGFlipB => 16,
            ColorMode::DiffAltFlipG => 17,
        }
    }

    pub fn from_u8(v: u8) -> Result<Self, String> {
        Ok(match v {
            1 => ColorMode::None,
            2 => ColorMode::Diff,
            3 => ColorMode::DiffAlt,
            4 => ColorMode::RawBGR,
            5 => ColorMode::DiffRB,
            6 => ColorMode::RawBRG,
            7 => ColorMode::MixBGR,
            8 => ColorMode::DiffBR,
            9 => ColorMode::DiffRBAlt,
            10 => ColorMode::DiffGFirst,
            11 => ColorMode::DiffRHybrid,
            12 => ColorMode::DiffRBFlipG,
            13 => ColorMode::DiffRBFlipR,
            14 => ColorMode::MixGR,
            15 => ColorMode::DiffRCenter,
            16 => ColorMode::DiffGFlipB,
            17 => ColorMode::DiffAltFlipG,
            _ => return Err(format!("invalid colour transform {v}")),
        })
    }

    /// Resolve `Auto` for the given pixel format.
    pub fn resolved(self, channels: u8, _bits: u8) -> ColorMode {
        match self {
            ColorMode::Auto => {
                if channels >= 3 {
                    ColorMode::Diff
                } else {
                    ColorMode::None
                }
            }
            other => other,
        }
    }
}

/// Apply the reversible G / R-G / B-G transform in place.
#[cfg(feature = "encoder")]
pub fn color_forward(img: &mut ImageData, mode: ColorMode) {
    if img.channels < 3 {
        return;
    }
    let mask = if img.bits == 16 { 0xffffi32 } else { 0xffi32 };
    let ch = img.channels as usize;
    match mode {
        ColorMode::Diff => {
            for px in img.samples.chunks_exact_mut(ch) {
                let g = px[1] as i32;
                for i in [0usize, 2] {
                    let d = (px[i] as i32 - g) & mask;
                    px[i] = d as u16;
                }
            }
        }
        ColorMode::DiffAlt => {
            for px in img.samples.chunks_exact_mut(ch) {
                let r = px[0] as i32;
                let g = px[1] as i32;
                let b = px[2] as i32;
                px[0] = ((b - r) & mask) as u16;
                px[1] = ((g - r) & mask) as u16;
                px[2] = r as u16;
            }
        }
        ColorMode::RawBGR => {
            for px in img.samples.chunks_exact_mut(ch) {
                px.swap(0, 2);
            }
        }
        ColorMode::DiffRB => {
            for px in img.samples.chunks_exact_mut(ch) {
                let r = px[0] as i32;
                let g = px[1] as i32;
                let b = px[2] as i32;
                px[0] = ((r - b) & mask) as u16;
                px[1] = ((g - b) & mask) as u16;
                px[2] = b as u16;
            }
        }
        ColorMode::RawBRG => {
            for px in img.samples.chunks_exact_mut(ch) {
                let r = px[0];
                let g = px[1];
                let b = px[2];
                px[0] = b;
                px[1] = r;
                px[2] = g;
            }
        }
        ColorMode::MixBGR => {
            for px in img.samples.chunks_exact_mut(ch) {
                let g = px[1] as i32;
                let b = px[2] as i32;
                let r = px[0];
                px[0] = ((b - g) & mask) as u16;
                px[2] = r;
            }
        }
        ColorMode::DiffBR => {
            for px in img.samples.chunks_exact_mut(ch) {
                let r = px[0] as i32;
                let g = px[1] as i32;
                let b = px[2] as i32;
                px[0] = ((b - r) & mask) as u16;
                px[1] = r as u16;
                px[2] = ((g - r) & mask) as u16;
            }
        }
        ColorMode::DiffRBAlt => {
            for px in img.samples.chunks_exact_mut(ch) {
                let r = px[0] as i32;
                let g = px[1] as i32;
                let b = px[2] as i32;
                px[0] = ((g - b) & mask) as u16;
                px[1] = b as u16;
                px[2] = ((r - b) & mask) as u16;
            }
        }
        ColorMode::DiffGFirst => {
            for px in img.samples.chunks_exact_mut(ch) {
                let g = px[1] as i32;
                let r = px[0] as i32;
                let b = px[2] as i32;
                px[0] = g as u16;
                px[1] = ((r - g) & mask) as u16;
                px[2] = ((b - g) & mask) as u16;
            }
        }
        ColorMode::DiffRHybrid => {
            for px in img.samples.chunks_exact_mut(ch) {
                let r = px[0] as i32;
                let g = px[1] as i32;
                let b = px[2] as i32;
                px[0] = ((r - b) & mask) as u16;
                px[1] = ((g - r) & mask) as u16;
                px[2] = r as u16;
            }
        }
        ColorMode::DiffRBFlipG => {
            for px in img.samples.chunks_exact_mut(ch) {
                let r = px[0] as i32;
                let g = px[1] as i32;
                let b = px[2] as i32;
                px[0] = ((r - b) & mask) as u16;
                px[1] = ((b - g) & mask) as u16;
                px[2] = b as u16;
            }
        }
        ColorMode::DiffRBFlipR => {
            for px in img.samples.chunks_exact_mut(ch) {
                let r = px[0] as i32;
                let g = px[1] as i32;
                let b = px[2] as i32;
                px[0] = ((b - r) & mask) as u16;
                px[1] = ((g - b) & mask) as u16;
                px[2] = b as u16;
            }
        }
        ColorMode::MixGR => {
            for px in img.samples.chunks_exact_mut(ch) {
                let g = px[1] as i32;
                let r = px[0];
                let b = px[2] as i32;
                px[0] = g as u16;
                px[1] = r;
                px[2] = ((b - g) & mask) as u16;
            }
        }
        ColorMode::DiffRCenter => {
            for px in img.samples.chunks_exact_mut(ch) {
                let r = px[0] as i32;
                let g = px[1] as i32;
                let b = px[2] as i32;
                px[0] = ((g - r) & mask) as u16;
                px[1] = r as u16;
                px[2] = ((b - r) & mask) as u16;
            }
        }
        ColorMode::DiffGFlipB => {
            for px in img.samples.chunks_exact_mut(ch) {
                let g = px[1] as i32;
                let r = px[0] as i32;
                let b = px[2] as i32;
                px[0] = g as u16;
                px[1] = ((r - g) & mask) as u16;
                px[2] = ((g - b) & mask) as u16;
            }
        }
        ColorMode::DiffAltFlipG => {
            for px in img.samples.chunks_exact_mut(ch) {
                let r = px[0] as i32;
                let g = px[1] as i32;
                let b = px[2] as i32;
                px[0] = ((b - r) & mask) as u16;
                px[1] = ((r - g) & mask) as u16;
                px[2] = r as u16;
            }
        }
        _ => {}
    }
}

/// Undo [`color_forward`].
#[cfg(feature = "decoder")]
pub fn color_inverse(img: &mut ImageData, mode: ColorMode) {
    if img.channels < 3 {
        return;
    }
    let mask = if img.bits == 16 { 0xffffi32 } else { 0xffi32 };
    let ch = img.channels as usize;
    match mode {
        ColorMode::Diff => {
            for px in img.samples.chunks_exact_mut(ch) {
                let g = px[1] as i32;
                for i in [0usize, 2] {
                    px[i] = ((g + px[i] as i32) & mask) as u16;
                }
            }
        }
        ColorMode::DiffAlt => {
            for px in img.samples.chunks_exact_mut(ch) {
                let br = px[0] as i32;
                let gr = px[1] as i32;
                let r = px[2] as i32;
                px[0] = r as u16;
                px[1] = ((gr + r) & mask) as u16;
                px[2] = ((br + r) & mask) as u16;
            }
        }
        ColorMode::RawBGR => {
            for px in img.samples.chunks_exact_mut(ch) {
                px.swap(0, 2);
            }
        }
        ColorMode::DiffRB => {
            for px in img.samples.chunks_exact_mut(ch) {
                let rb = px[0] as i32;
                let gb = px[1] as i32;
                let b = px[2] as i32;
                px[0] = ((rb + b) & mask) as u16;
                px[1] = ((gb + b) & mask) as u16;
                px[2] = b as u16;
            }
        }
        ColorMode::RawBRG => {
            for px in img.samples.chunks_exact_mut(ch) {
                let b = px[0];
                let r = px[1];
                let g = px[2];
                px[0] = r;
                px[1] = g;
                px[2] = b;
            }
        }
        ColorMode::MixBGR => {
            for px in img.samples.chunks_exact_mut(ch) {
                let bg = px[0] as i32;
                let g = px[1] as i32;
                let r = px[2];
                px[0] = r;
                px[1] = g as u16;
                px[2] = ((bg + g) & mask) as u16;
            }
        }
        ColorMode::DiffBR => {
            for px in img.samples.chunks_exact_mut(ch) {
                let br = px[0] as i32;
                let r = px[1] as i32;
                let gr = px[2] as i32;
                px[0] = r as u16;
                px[1] = ((gr + r) & mask) as u16;
                px[2] = ((br + r) & mask) as u16;
            }
        }
        ColorMode::DiffRBAlt => {
            for px in img.samples.chunks_exact_mut(ch) {
                let gb = px[0] as i32;
                let b = px[1] as i32;
                let rb = px[2] as i32;
                px[0] = ((rb + b) & mask) as u16;
                px[1] = ((gb + b) & mask) as u16;
                px[2] = b as u16;
            }
        }
        ColorMode::DiffGFirst => {
            for px in img.samples.chunks_exact_mut(ch) {
                let g = px[0] as i32;
                let r = px[1] as i32;
                let b = px[2] as i32;
                px[0] = ((r + g) & mask) as u16;
                px[1] = g as u16;
                px[2] = ((b + g) & mask) as u16;
            }
        }
        ColorMode::DiffRHybrid => {
            for px in img.samples.chunks_exact_mut(ch) {
                let rb = px[0] as i32;
                let gr = px[1] as i32;
                let r = px[2] as i32;
                let g = (r + gr) & mask;
                let b = (r - rb) & mask;
                px[0] = r as u16;
                px[1] = g as u16;
                px[2] = b as u16;
            }
        }
        ColorMode::DiffRBFlipG => {
            for px in img.samples.chunks_exact_mut(ch) {
                let rb = px[0] as i32;
                let bg = px[1] as i32;
                let b = px[2] as i32;
                let r = (rb + b) & mask;
                let g = (b - bg) & mask;
                px[0] = r as u16;
                px[1] = g as u16;
                px[2] = b as u16;
            }
        }
        ColorMode::DiffRBFlipR => {
            for px in img.samples.chunks_exact_mut(ch) {
                let br = px[0] as i32;
                let gb = px[1] as i32;
                let b = px[2] as i32;
                let r = (b - br) & mask;
                let g = (gb + b) & mask;
                px[0] = r as u16;
                px[1] = g as u16;
                px[2] = b as u16;
            }
        }
        ColorMode::MixGR => {
            for px in img.samples.chunks_exact_mut(ch) {
                let g = px[0] as i32;
                let r = px[1];
                let bg = px[2] as i32;
                px[0] = r;
                px[1] = g as u16;
                px[2] = ((bg + g) & mask) as u16;
            }
        }
        ColorMode::DiffRCenter => {
            for px in img.samples.chunks_exact_mut(ch) {
                let gr = px[0] as i32;
                let r = px[1] as i32;
                let br = px[2] as i32;
                px[0] = r as u16;
                px[1] = ((gr + r) & mask) as u16;
                px[2] = ((br + r) & mask) as u16;
            }
        }
        ColorMode::DiffGFlipB => {
            for px in img.samples.chunks_exact_mut(ch) {
                let g = px[0] as i32;
                let rg = px[1] as i32;
                let gb = px[2] as i32;
                px[0] = ((rg + g) & mask) as u16;
                px[1] = g as u16;
                px[2] = ((g - gb) & mask) as u16;
            }
        }
        ColorMode::DiffAltFlipG => {
            for px in img.samples.chunks_exact_mut(ch) {
                let br = px[0] as i32;
                let rg = px[1] as i32;
                let r = px[2] as i32;
                px[0] = r as u16;
                px[1] = ((r - rg) & mask) as u16;
                px[2] = ((br + r) & mask) as u16;
            }
        }
        _ => {}
    }
}

