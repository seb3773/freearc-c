//! Catalog and live discovery of 64-bit FreeArc-c CLS v0.10 plugins (`cls-*`).

use std::collections::{BTreeMap, HashSet};
use std::path::{Path, PathBuf};

#[derive(Clone, Copy, PartialEq, Eq, Debug)]
pub enum ClsCategory {
    All,
    General,
    TextLogs,
    Images,
    Audio,
    GameRepacks,
    Special,
}

impl ClsCategory {
    pub const ALL: [ClsCategory; 7] = [
        ClsCategory::All,
        ClsCategory::General,
        ClsCategory::TextLogs,
        ClsCategory::Images,
        ClsCategory::Audio,
        ClsCategory::GameRepacks,
        ClsCategory::Special,
    ];

    pub fn label(self) -> &'static str {
        match self {
            ClsCategory::All => "All (29)",
            ClsCategory::General => "General",
            ClsCategory::TextLogs => "Text & Logs",
            ClsCategory::Images => "Images & Textures",
            ClsCategory::Audio => "Audio",
            ClsCategory::GameRepacks => "Game Repacks",
            ClsCategory::Special => "Special / Pre-filters",
        }
    }
}

#[derive(Clone, Copy, Debug)]
pub struct ClsPluginSpec {
    pub method: &'static str,
    pub binary: &'static str,
    pub category: ClsCategory,
    pub is_filter: bool,
    pub thread_safe: bool,
    pub typical_use: &'static str,
    pub params_hint: &'static str,
    pub example_method: &'static str,
}

pub const BUNDLED_CLS_PLUGINS: &[ClsPluginSpec] = &[
    ClsPluginSpec {
        method: "zstd",
        binary: "cls-zstd",
        category: ClsCategory::General,
        is_filter: false,
        thread_safe: true,
        typical_use: "General data, builds, fast-to-high ratio",
        params_hint: "l=1..22, ldm, b=<size>, t=<n>",
        example_method: "zstd:l=15:ldm",
    },
    ClsPluginSpec {
        method: "lz4",
        binary: "cls-lz4",
        category: ClsCategory::General,
        is_filter: false,
        thread_safe: true,
        typical_use: "Scratch backups & multi-GB/s unpacking",
        params_hint: "hc, l=1..12, b=64k..4m",
        example_method: "lz4:hc:l=9",
    },
    ClsPluginSpec {
        method: "lzma2",
        binary: "cls-lzma2",
        category: ClsCategory::General,
        is_filter: false,
        thread_safe: true,
        typical_use: "Parallel radix-MF LZMA2 general/game archives",
        params_hint: "l=1..10, high, ultra, d=<size>, t=<n>",
        example_method: "lzma2:l=8",
    },
    ClsPluginSpec {
        method: "lizard",
        binary: "cls-lizard",
        category: ClsCategory::General,
        is_filter: false,
        thread_safe: true,
        typical_use: "Fast decompression stronger than LZ4",
        params_hint: "10..49, b=<size>, indep",
        example_method: "lizard:27",
    },
    ClsPluginSpec {
        method: "lzav",
        binary: "cls-lzav",
        category: ClsCategory::General,
        is_filter: false,
        thread_safe: true,
        typical_use: "Lightweight general LZ streams",
        params_hint: "hi, b=<size>",
        example_method: "lzav:hi",
    },
    ClsPluginSpec {
        method: "zlib",
        binary: "cls-zlib",
        category: ClsCategory::General,
        is_filter: false,
        thread_safe: true,
        typical_use: "Classic RFC 1950 zlib-compatible streams",
        params_hint: "l=0..9, m=1..9, w=8..15",
        example_method: "zlib:l=9",
    },
    ClsPluginSpec {
        method: "lzham",
        binary: "cls-lzham",
        category: ClsCategory::General,
        is_filter: false,
        thread_safe: true,
        typical_use: "Legacy fast-decode game archives (zstd preferred)",
        params_hint: "l=0..4, d=15..29, u=, t=, x",
        example_method: "lzham:l=4",
    },
    ClsPluginSpec {
        method: "lzo",
        binary: "cls-lzo",
        category: ClsCategory::General,
        is_filter: false,
        thread_safe: true,
        typical_use: "Real-time LZ & legacy LZO1..2A compatibility",
        params_hint: "b=<size>, a=lzo1..lzo2a, l=<level>",
        example_method: "lzo:b16mb:a=lzo1c:l=9",
    },
    ClsPluginSpec {
        method: "zpaq",
        binary: "cls-zpaq",
        category: ClsCategory::General,
        is_filter: false,
        thread_safe: true,
        typical_use: "Maximum-ratio archival on compact datasets",
        params_hint: "0..5, x, s=<n>",
        example_method: "zpaq:4",
    },
    ClsPluginSpec {
        method: "uharc",
        binary: "cls-uharc",
        category: ClsCategory::General,
        is_filter: false,
        thread_safe: false,
        typical_use: "Legacy UHARC ALZ / PPM-II / LZP packs",
        params_hint: "m1..m3, mx, mz, b=<size>",
        example_method: "uharc:m3",
    },
    ClsPluginSpec {
        method: "nanozip",
        binary: "cls-nanozip",
        category: ClsCategory::General,
        is_filter: false,
        thread_safe: false,
        typical_use: "Legacy NanoZip profiles (lzpf/lzhd/optimum/CM)",
        params_hint: "f|F|d|D|o|O|c, mem=<size>, b=<size>",
        example_method: "nanozip:o",
    },
    ClsPluginSpec {
        method: "brotli",
        binary: "cls-brotli",
        category: ClsCategory::TextLogs,
        is_filter: false,
        thread_safe: true,
        typical_use: "Web assets, JSON/HTML/JS/CSS & text",
        params_hint: "0..11, q=, t (text mode), w=10..30",
        example_method: "brotli:11:t",
    },
    ClsPluginSpec {
        method: "bsc",
        binary: "cls-bsc",
        category: ClsCategory::TextLogs,
        is_filter: false,
        thread_safe: true,
        typical_use: "Structured logs, JSON, CSV, text DBs (Sort Transform)",
        params_hint: "m=0..8, e=1..2, b=<size>, c=0|1",
        example_method: "bsc:m=6:e=2",
    },
    ClsPluginSpec {
        method: "bzip3",
        binary: "cls-bzip3",
        category: ClsCategory::TextLogs,
        is_filter: false,
        thread_safe: true,
        typical_use: "Text corpora, source trees, BWT+LZP+CM",
        params_hint: "b=65k..511m",
        example_method: "bzip3:b=16m",
    },
    ClsPluginSpec {
        method: "bcm",
        binary: "cls-bcm",
        category: ClsCategory::TextLogs,
        is_filter: false,
        thread_safe: true,
        typical_use: "Compact thread-safe BWT+CM text/binary",
        params_hint: "b=<size>",
        example_method: "bcm:b=16m",
    },
    ClsPluginSpec {
        method: "kanzi",
        binary: "cls-kanzi",
        category: ClsCategory::TextLogs,
        is_filter: false,
        thread_safe: true,
        typical_use: "Multi-stage transforms (logs, text, binary, DNA)",
        params_hint: "l=0..9, t=, e=, b=<size>",
        example_method: "kanzi:l=6",
    },
    ClsPluginSpec {
        method: "brunsli",
        binary: "cls-brunsli",
        category: ClsCategory::Images,
        is_filter: true,
        thread_safe: true,
        typical_use: "Lossless $jpg photo recompression (~20-22% savings)",
        params_hint: "brotli=0|1, verify=0|1, nobrotli, min=<bytes>",
        example_method: "brunsli",
    },
    ClsPluginSpec {
        method: "dds",
        binary: "cls-dds",
        category: ClsCategory::Images,
        is_filter: true,
        thread_safe: true,
        typical_use: "Uncompressed .dds BC1-BC5 game textures & mipmaps",
        params_hint: "delta, nodelta, bytesplit, raw=<fmt>",
        example_method: "dds:delta+lzma2",
    },
    ClsPluginSpec {
        method: "webp",
        binary: "cls-webp",
        category: ClsCategory::Images,
        is_filter: true,
        thread_safe: true,
        typical_use: "Natural/photo-like 24/32-bit BMP/TGA & RGBA textures",
        params_hint: "raw=<w>x<h>[:rgba|bgra|rgb|bgr], l=0..9, q=0..100",
        example_method: "webp:l=6",
    },
    ClsPluginSpec {
        method: "wavpack",
        binary: "cls-wavpack",
        category: ClsCategory::Audio,
        is_filter: false,
        thread_safe: true,
        typical_use: "Float32 WAV, AIFF/AIFF-C, RF64/BW64, raw PCM stems",
        params_hint: "f|n|h|hh, x=0..6, raw=<rate>x<ch>x<bits>[f]",
        example_method: "wavpack:f",
    },
    ClsPluginSpec {
        method: "balrogg",
        binary: "cls-balrogg",
        category: ClsCategory::Audio,
        is_filter: false,
        thread_safe: false,
        typical_use: "Lossless .ogg ($ogg/Opus), .mp3, .mod/.it/.s3m/.xm",
        params_hint: "l=1..20, vorbis, opus, ogg, mp3, mod, it, only=<fmt>",
        example_method: "balrogg:l=8",
    },
    ClsPluginSpec {
        method: "unpackmp2",
        binary: "cls-unpackmp2",
        category: ClsCategory::Audio,
        is_filter: true,
        thread_safe: true,
        typical_use: "MP2 Layer II broadcast/game audio streams",
        params_hint: "fpb=1..65535",
        example_method: "unpackmp2+lzma",
    },
    ClsPluginSpec {
        method: "xtool",
        binary: "cls-xtool",
        category: ClsCategory::GameRepacks,
        is_filter: true,
        thread_safe: true,
        typical_use: "Game stream precompressor (zlib/lz4/zstd/lzo/oodle/.ini)",
        params_hint: "m=<codec>, c=<chunk>, t=<n>, db=1, oodle",
        example_method: "xtool:m=preflate+srep+lzma",
    },
    ClsPluginSpec {
        method: "precomp",
        binary: "cls-precomp",
        category: ClsCategory::GameRepacks,
        is_filter: true,
        thread_safe: false,
        typical_use: "In-process precomp (PDF/SWF/ZIP/PNG/JPG/MP3/GIF)",
        params_hint: "cn, slow, intense, brute, zl<n>",
        example_method: "precomp+srep+lzma",
    },
    ClsPluginSpec {
        method: "reflate",
        binary: "cls-reflate",
        category: ClsCategory::Special,
        is_filter: true,
        thread_safe: true,
        typical_use: "Lossless ZIP/GZIP/ZLIB/PNG-IDAT deflate pre-filter",
        params_hint: "b=<size>, l=0..9",
        example_method: "reflate+zstd:l=15",
    },
    ClsPluginSpec {
        method: "base64",
        binary: "cls-base64",
        category: ClsCategory::Special,
        is_filter: true,
        thread_safe: true,
        typical_use: "XML/JSON/MIME/SQL with embedded Base64 blobs",
        params_hint: "min=<bytes>, b=<size>",
        example_method: "base64+reflate+zstd:l=15",
    },
    ClsPluginSpec {
        method: "bitshuffle",
        binary: "cls-bitshuffle",
        category: ClsCategory::Special,
        is_filter: true,
        thread_safe: true,
        typical_use: "32/64-bit float tensors, NumPy .npy, scientific arrays",
        params_hint: "e=4|8|..., b=<size>",
        example_method: "bitshuffle:e=4+zstd:l=9",
    },
    ClsPluginSpec {
        method: "pcap",
        binary: "cls-pcap",
        category: ClsCategory::Special,
        is_filter: true,
        thread_safe: true,
        typical_use: "Network packet captures (.pcap / .pcapng / CAN logs)",
        params_hint: "b=<size>",
        example_method: "pcap+zstd:l=15",
    },
    ClsPluginSpec {
        method: "ecm",
        binary: "cls-ecm",
        category: ClsCategory::Special,
        is_filter: true,
        thread_safe: true,
        typical_use: "Raw CD-ROM .bin / .img Mode 1 & Mode 2 XA images",
        params_hint: "ver=0|1",
        example_method: "ecm+srep+lzma",
    },
];

#[derive(Clone, Debug)]
pub struct DiscoveredCls {
    pub method: String,
    pub binary_name: String,
    pub found_path: Option<PathBuf>,
    pub spec_index: Option<usize>,
}

pub fn cls_plugin_extension() -> &'static str {
    if cfg!(windows) { ".dll" } else { ".so" }
}

pub fn cls_search_dirs(arc_bin: Option<&Path>, ini_path: Option<&Path>) -> Vec<PathBuf> {
    let mut dirs: Vec<PathBuf> = Vec::new();
    let mut seen: HashSet<PathBuf> = HashSet::new();
    let mut push_dir = |p: PathBuf| {
        let key = p.canonicalize().unwrap_or_else(|_| p.clone());
        if seen.insert(key) {
            dirs.push(p);
        }
    };

    if let Some(arc) = arc_bin
        && let Some(dir) = arc.parent()
    {
        push_dir(dir.to_path_buf());
    }
    if let Some(ini) = ini_path
        && let Some(dir) = ini.parent()
    {
        push_dir(dir.to_path_buf());
    }

    let cls_sub = if cfg!(windows) {
        "cls/build/win64"
    } else if cfg!(target_arch = "aarch64") {
        "cls/build/linux-arm64"
    } else if cfg!(target_arch = "riscv64") {
        "cls/build/linux-riscv64"
    } else {
        "cls/build/linux"
    };

    if let Some(arc) = arc_bin {
        let mut cur = arc.parent();
        for _ in 0..4 {
            let Some(p) = cur else { break };
            let c = p.join(cls_sub);
            if c.is_dir() {
                push_dir(c);
            }
            cur = p.parent();
        }
    }
    if let Ok(exe) = std::env::current_exe() {
        let mut cur = exe.parent();
        for _ in 0..5 {
            let Some(p) = cur else { break };
            let c = p.join(cls_sub);
            if c.is_dir() {
                push_dir(c);
            }
            cur = p.parent();
        }
    }

    #[cfg(unix)]
    {
        push_dir(PathBuf::from("/usr/local/lib/freearc"));
        push_dir(PathBuf::from("/usr/lib/freearc"));
    }

    dirs
}

pub fn discover_cls_plugins(arc_bin: Option<&Path>, ini_path: Option<&Path>) -> Vec<DiscoveredCls> {
    let ext = cls_plugin_extension();
    let dirs = cls_search_dirs(arc_bin, ini_path);

    let mut found_map: BTreeMap<String, PathBuf> = BTreeMap::new();
    for dir in &dirs {
        let Ok(entries) = std::fs::read_dir(dir) else {
            continue;
        };
        for ent in entries.flatten() {
            let p = ent.path();
            if !p.is_file() {
                continue;
            }
            let Some(name) = p.file_name().and_then(|s| s.to_str()) else {
                continue;
            };
            let lower = name.to_ascii_lowercase();
            if let Some(rest) = lower.strip_prefix("cls-")
                && let Some(method) = rest.strip_suffix(ext)
                && !method.is_empty()
                && !method.contains(' ')
            {
                found_map.entry(method.to_string()).or_insert(p);
            }
        }
    }

    let mut out = Vec::new();
    for (idx, sp) in BUNDLED_CLS_PLUGINS.iter().enumerate() {
        let path = found_map.remove(sp.method);
        out.push(DiscoveredCls {
            method: sp.method.to_string(),
            binary_name: format!("{}{}", sp.binary, ext),
            found_path: path,
            spec_index: Some(idx),
        });
    }

    for (custom_method, path) in found_map {
        out.push(DiscoveredCls {
            binary_name: format!("cls-{custom_method}{ext}"),
            method: custom_method,
            found_path: Some(path),
            spec_index: None,
        });
    }

    out
}

pub fn apply_cls_method(current_expr: &str, expr: &str, append: bool) -> String {
    let expr = expr.trim();
    if expr.is_empty() {
        return current_expr.to_string();
    }
    let cur = current_expr.trim();
    if !append || cur.is_empty() {
        expr.to_string()
    } else {
        format!("{cur}+{expr}")
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn bundled_catalog_has_all_29_unique_methods() {
        assert_eq!(BUNDLED_CLS_PLUGINS.len(), 29);
        let mut seen = HashSet::new();
        for p in BUNDLED_CLS_PLUGINS {
            assert!(seen.insert(p.method), "duplicate method {}", p.method);
            assert!(p.binary.starts_with("cls-"));
        }
    }

    #[test]
    fn apply_cls_method_sets_or_appends() {
        assert_eq!(apply_cls_method("", "dds+lzma2", false), "dds+lzma2");
        assert_eq!(apply_cls_method("srep", "lzma2:l=8", true), "srep+lzma2:l=8");
        assert_eq!(apply_cls_method("srep", "brunsli", false), "brunsli");
    }
}
