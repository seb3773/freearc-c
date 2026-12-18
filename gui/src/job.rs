//! Command building, binary discovery, progress parsing, and child-process streaming for arc/unarc.

use std::io::Read;
use std::path::{Path, PathBuf};
use std::process::{Child, Command, Stdio};
use std::sync::atomic::{AtomicBool, Ordering};
use std::sync::mpsc::{Receiver, Sender, channel};
use std::sync::{Arc, Mutex};
use std::thread;
use std::time::{Duration, Instant};

// ---------------------------------------------------------------------------
// Compression profiles / codecs / options
// ---------------------------------------------------------------------------

#[derive(Clone, Copy, PartialEq, Eq, Debug)]
pub enum Level {
    Store,
    M1,
    M2,
    M3,
    M4,
    M5,
    M6,
    M7,
    M8,
    Mx,
}

impl Level {
    pub const ALL: [Level; 10] = [
        Level::Store,
        Level::M1,
        Level::M2,
        Level::M3,
        Level::M4,
        Level::M5,
        Level::M6,
        Level::M7,
        Level::M8,
        Level::Mx,
    ];

    pub fn label(self) -> &'static str {
        match self {
            Level::Store => "Store (-m0, uncompressed)",
            Level::M1 => "Fastest (-m1, Tornado)",
            Level::M2 => "Fast (-m2, Tornado / GRZip)",
            Level::M3 => "Normal (-m3, fast 4x4 LZMA)",
            Level::M4 => "Strong (-m4, 4x4 LZMA)",
            Level::M5 => "Balanced (-m5, recommended sweet spot)",
            Level::M6 => "High (-m6, deep REP + LZMA/PPMd)",
            Level::M7 => "Higher (-m7)",
            Level::M8 => "Very High (-m8)",
            Level::Mx => "Maximum (-mx / -m9)",
        }
    }

    pub fn flag(self, fast_decomp: bool) -> &'static str {
        if fast_decomp {
            match self {
                Level::Store => "-m0",
                Level::M1 => "-m1x",
                Level::M2 => "-m2x",
                Level::M3 => "-m3x",
                Level::M4 => "-m4x",
                Level::M5 => "-m5x",
                Level::M6 => "-m6x",
                Level::M7 => "-m7x",
                Level::M8 => "-m8x",
                Level::Mx => "-m9x",
            }
        } else {
            match self {
                Level::Store => "-m0",
                Level::M1 => "-m1",
                Level::M2 => "-m2",
                Level::M3 => "-m3",
                Level::M4 => "-m4",
                Level::M5 => "-m5",
                Level::M6 => "-m6",
                Level::M7 => "-m7",
                Level::M8 => "-m8",
                Level::Mx => "-mx",
            }
        }
    }
}

#[derive(Clone, Copy, PartialEq, Eq, Debug)]
pub enum Codec {
    Auto,
    Lzma,
    Tornado,
    Ppmd,
    Grzip,
    Tta,
}

impl Codec {
    pub const ALL: [Codec; 6] = [
        Codec::Auto,
        Codec::Lzma,
        Codec::Tornado,
        Codec::Ppmd,
        Codec::Grzip,
        Codec::Tta,
    ];

    pub fn label(self) -> &'static str {
        match self {
            Codec::Auto => "Auto (by file type)",
            Codec::Lzma => "LZMA (general-purpose)",
            Codec::Tornado => "Tornado (fast LZ77)",
            Codec::Ppmd => "PPMd (text)",
            Codec::Grzip => "GRZip (BWT data)",
            Codec::Tta => "TTA (lossless audio)",
        }
    }

    pub fn method(self) -> Option<&'static str> {
        match self {
            Codec::Auto => None,
            Codec::Lzma => Some("lzma"),
            Codec::Tornado => Some("tor"),
            Codec::Ppmd => Some("ppmd"),
            Codec::Grzip => Some("grzip"),
            Codec::Tta => Some("tta"),
        }
    }
}

#[derive(Clone, Copy, PartialEq, Eq, Debug)]
pub enum Solid {
    On,
    Continuous,
    Off,
    BlockSize,
    FileCount,
    ByExtension,
    Custom,
}

impl Solid {
    pub const ALL: [Solid; 7] = [
        Solid::On,
        Solid::Continuous,
        Solid::Off,
        Solid::BlockSize,
        Solid::FileCount,
        Solid::ByExtension,
        Solid::Custom,
    ];

    pub fn label(self) -> &'static str {
        match self {
            Solid::On => "Solid (-s, default; allows 4x4)",
            Solid::Continuous => "Continuous solid (--solid, disables 4x4)",
            Solid::Off => "Non-solid (-s-, 1 file per block)",
            Solid::BlockSize => "Fixed block size (-s<SIZE>)",
            Solid::FileCount => "Fixed file count (-s<N>f)",
            Solid::ByExtension => "Split on extension change (-se)",
            Solid::Custom => "Custom criteria (-s<SPEC>)",
        }
    }
}

#[derive(Clone, Copy, PartialEq, Eq, Debug)]
pub enum SortMode {
    Auto,
    Disabled,
    Custom,
}

impl SortMode {
    pub const ALL: [SortMode; 3] = [SortMode::Auto, SortMode::Disabled, SortMode::Custom];

    pub fn label(self) -> &'static str {
        match self {
            SortMode::Auto => "Auto (smart / gerpn)",
            SortMode::Disabled => "Disabled (-ds-, traversal order)",
            SortMode::Custom => "Custom spec (-ds<SPEC>)",
        }
    }
}

#[derive(Clone, Copy, PartialEq, Eq, Debug)]
pub enum AutodetectMode {
    Auto,
    ExtensionOnly,
    Custom,
}

impl AutodetectMode {
    pub const ALL: [AutodetectMode; 3] = [
        AutodetectMode::Auto,
        AutodetectMode::ExtensionOnly,
        AutodetectMode::Custom,
    ];

    pub fn label(self) -> &'static str {
        match self {
            AutodetectMode::Auto => "Auto (content + extension)",
            AutodetectMode::ExtensionOnly => "Extension only (-ma0, no disk sniff)",
            AutodetectMode::Custom => "Custom level (-ma1..9)",
        }
    }
}

#[derive(Clone, Copy, PartialEq, Eq, Debug)]
pub enum GroupsMode {
    BuiltIn,
    Disabled,
    CustomFile,
}

impl GroupsMode {
    pub const ALL: [GroupsMode; 3] = [
        GroupsMode::BuiltIn,
        GroupsMode::Disabled,
        GroupsMode::CustomFile,
    ];

    pub fn label(self) -> &'static str {
        match self {
            GroupsMode::BuiltIn => "Built-in rules",
            GroupsMode::Disabled => "Disable external arc.groups (--groups-)",
            GroupsMode::CustomFile => "Custom groups file (--groups)",
        }
    }
}

#[derive(Clone, Copy, PartialEq, Eq, Debug)]
pub enum PathMode {
    Relative,
    StripFirst,
    BasenamesOnly,
}

impl PathMode {
    pub const ALL: [PathMode; 3] = [
        PathMode::Relative,
        PathMode::StripFirst,
        PathMode::BasenamesOnly,
    ];

    pub fn label(self) -> &'static str {
        match self {
            PathMode::Relative => "Keep relative paths (default)",
            PathMode::StripFirst => "Strip top directory (-ep1)",
            PathMode::BasenamesOnly => "Store basenames only (-ep)",
        }
    }
}

#[derive(Clone, Copy, PartialEq, Eq, Debug)]
pub enum RecurseMode {
    Default,
    Recursive,
    TopLevelOnly,
}

impl RecurseMode {
    pub const ALL: [RecurseMode; 3] = [
        RecurseMode::Default,
        RecurseMode::Recursive,
        RecurseMode::TopLevelOnly,
    ];

    pub fn label(self) -> &'static str {
        match self {
            RecurseMode::Default => "Default (recursive)",
            RecurseMode::Recursive => "Force recursive (-r)",
            RecurseMode::TopLevelOnly => "Top-level only (-r-)",
        }
    }
}

#[derive(Clone, Copy, PartialEq, Eq, Debug)]
pub enum ArchiveAction {
    Add,
    Update,
    Freshen,
    Move,
    Delete,
}

impl ArchiveAction {
    pub const ALL: [ArchiveAction; 5] = [
        ArchiveAction::Add,
        ArchiveAction::Update,
        ArchiveAction::Freshen,
        ArchiveAction::Move,
        ArchiveAction::Delete,
    ];

    pub fn cmd(self) -> &'static str {
        match self {
            ArchiveAction::Add => "a",
            ArchiveAction::Update => "u",
            ArchiveAction::Freshen => "f",
            ArchiveAction::Move => "m",
            ArchiveAction::Delete => "d",
        }
    }

    pub fn label(self) -> &'static str {
        match self {
            ArchiveAction::Add => "Add / Create (a)",
            ArchiveAction::Update => "Update & Add (u)",
            ArchiveAction::Freshen => "Freshen existing (f)",
            ArchiveAction::Move => "Move to archive (m)",
            ArchiveAction::Delete => "Delete from archive (d)",
        }
    }
}

#[derive(Clone, Debug, Default)]
pub struct Filters {
    pub bcj: bool,
    pub dict: bool,
    pub srep: bool,
    pub rep: bool,
    pub delta: bool,
    pub lzp: bool,
    pub mm: bool,
    pub tta: bool,
}

#[derive(Clone, Copy, PartialEq, Eq, Debug, Default)]
pub enum SfxVariant {
    #[default]
    Standard,
    Mini,
    Gui,
    Installer,
}

impl SfxVariant {
    pub const ALL: [SfxVariant; 4] = [
        SfxVariant::Standard,
        SfxVariant::Mini,
        SfxVariant::Gui,
        SfxVariant::Installer,
    ];

    pub fn label(self) -> &'static str {
        match self {
            SfxVariant::Standard => "Standard CLI (arc.sfx — full codecs, crypto, checksums)",
            SfxVariant::Mini => "Mini CLI (arc-mini.sfx — ~50% smaller: LZMA/SREP/REP/4x4/CLS)",
            SfxVariant::Gui => "GUI (arc-gui.sfx — Win32 / X11 Zip-SFX dialog)",
            SfxVariant::Installer => "Installer (arc-inst.sfx — temp extract + Run= + cleanup)",
        }
    }

    pub fn short_label(self) -> &'static str {
        match self {
            SfxVariant::Standard => "Standard CLI",
            SfxVariant::Mini => "Mini (~50% smaller)",
            SfxVariant::Gui => "GUI (Win32 / X11)",
            SfxVariant::Installer => "Installer (-z Run=)",
        }
    }

    pub fn alias(self) -> &'static str {
        match self {
            SfxVariant::Standard => "std",
            SfxVariant::Mini => "mini",
            SfxVariant::Gui => "gui",
            SfxVariant::Installer => "inst",
        }
    }

    pub fn stub_stem(self) -> &'static str {
        match self {
            SfxVariant::Standard => "arc",
            SfxVariant::Mini => "arc-mini",
            SfxVariant::Gui => "arc-gui",
            SfxVariant::Installer => "arc-inst",
        }
    }
}

#[derive(Clone, Copy, PartialEq, Eq, Debug, Default)]
pub enum SfxTarget {
    #[default]
    Host,
    Win64,
    LinuxX64,
    LinuxArm64,
    LinuxRiscv64,
}

impl SfxTarget {
    pub const ALL: [SfxTarget; 5] = [
        SfxTarget::Host,
        SfxTarget::Win64,
        SfxTarget::LinuxX64,
        SfxTarget::LinuxArm64,
        SfxTarget::LinuxRiscv64,
    ];

    pub fn label(self) -> &'static str {
        match self {
            SfxTarget::Host => "Host OS (default)",
            SfxTarget::Win64 => "Windows x64 (.exe)",
            SfxTarget::LinuxX64 => "Linux x86_64 (.sfx)",
            SfxTarget::LinuxArm64 => "Linux ARM64 (.sfx)",
            SfxTarget::LinuxRiscv64 => "Linux RISC-V 64 (.sfx)",
        }
    }

    pub fn alias(self) -> Option<&'static str> {
        match self {
            SfxTarget::Host => None,
            SfxTarget::Win64 => Some("win64"),
            SfxTarget::LinuxX64 => Some("linux"),
            SfxTarget::LinuxArm64 => Some("arm64"),
            SfxTarget::LinuxRiscv64 => Some("riscv64"),
        }
    }

    pub fn is_exe(self) -> bool {
        match self {
            SfxTarget::Host => cfg!(windows),
            SfxTarget::Win64 => true,
            SfxTarget::LinuxX64 | SfxTarget::LinuxArm64 | SfxTarget::LinuxRiscv64 => false,
        }
    }

    pub fn build_sub(self) -> &'static str {
        match self {
            SfxTarget::Host => {
                if cfg!(windows) {
                    "build/win64"
                } else if cfg!(target_arch = "aarch64") {
                    "build/linux-arm64"
                } else if cfg!(target_arch = "riscv64") {
                    "build/linux-riscv64"
                } else {
                    "build/linux"
                }
            }
            SfxTarget::Win64 => "build/win64",
            SfxTarget::LinuxX64 => "build/linux",
            SfxTarget::LinuxArm64 => "build/linux-arm64",
            SfxTarget::LinuxRiscv64 => "build/linux-riscv64",
        }
    }

    pub fn stub_filename(self, variant: SfxVariant) -> String {
        let stem = variant.stub_stem();
        if self.is_exe() {
            format!("{stem}.sfx.exe")
        } else {
            format!("{stem}.sfx")
        }
    }
}

#[derive(Clone, Debug)]
pub struct SfxInstallerDraft {
    pub title: String,
    pub run_win: String,
    pub run_unix: String,
    pub temp: bool,
    pub keep_temp: bool,
    pub silent: bool,
}

impl Default for SfxInstallerDraft {
    fn default() -> Self {
        Self {
            title: String::new(),
            run_win: String::new(),
            run_unix: String::new(),
            temp: true,
            keep_temp: false,
            silent: false,
        }
    }
}

impl SfxInstallerDraft {
    pub fn build_comment(&self) -> Option<String> {
        let has_any = !self.title.trim().is_empty()
            || !self.run_win.trim().is_empty()
            || !self.run_unix.trim().is_empty()
            || !self.temp
            || self.keep_temp
            || self.silent;
        if !has_any {
            return None;
        }
        let mut lines = vec![";!@FreeArc-Installer@!".to_string()];
        if !self.title.trim().is_empty() {
            lines.push(format!("Title={}", self.title.trim()));
        }
        if !self.run_win.trim().is_empty() {
            lines.push(format!("RunWin={}", self.run_win.trim()));
        }
        if !self.run_unix.trim().is_empty() {
            lines.push(format!("RunUnix={}", self.run_unix.trim()));
        }
        lines.push(format!("Temp={}", if self.temp { 1 } else { 0 }));
        if self.keep_temp {
            lines.push("KeepTemp=1".to_string());
        }
        if self.silent {
            lines.push("Silent=1".to_string());
        }
        Some(lines.join("\n"))
    }
}

pub fn effective_sfx_spec(
    variant: SfxVariant,
    target: SfxTarget,
    custom_stub: &str,
) -> Option<String> {
    let custom = custom_stub.trim();
    if !custom.is_empty() {
        return Some(custom.to_string());
    }
    match (target.alias(), variant) {
        (None, SfxVariant::Standard) => None,
        (None, v) => Some(v.alias().to_string()),
        (Some(p), SfxVariant::Standard) => Some(p.to_string()),
        (Some(p), v) => Some(format!("{p}-{}", v.alias())),
    }
}

#[derive(Clone, Debug)]
pub struct CompressOptions {
    pub action: ArchiveAction,
    pub level: Level,
    pub fast_decomp: bool,
    pub codec: Codec,
    /// Free-form `-m` expression, overrides level/codec when non-empty.
    pub method_expr: String,
    pub filters: Filters,
    /// Built-in SREP mode token when `filters.srep` is enabled (e.g. `""` = m3 default, `"m3f"`, `"m5"`).
    pub srep_mode: String,
    /// Extra colon-separated SREP parameters when `filters.srep` is enabled (e.g. `"l512:a4"`).
    pub srep_opts: String,
    /// `-lc<mem>` compression memory limit.
    pub comp_mem: String,
    /// `-ld<mem>` decompression memory limit.
    pub decomp_mem: String,
    /// `-mt<n>` worker threads (empty = auto).
    pub threads: String,
    /// `-mc<n>` LZMA match-finder cycles (only active with `-nobitexact`).
    pub lzma_mc: String,
    /// `-fb<n>` LZMA fast-bytes (only active with `-nobitexact`).
    pub lzma_fb: String,
    pub solid: Solid,
    pub solid_value: String,
    pub sort_mode: SortMode,
    pub sort_spec: String,
    pub autodetect: AutodetectMode,
    pub autodetect_level: String,
    pub groups_mode: GroupsMode,
    pub groups_file: String,
    pub recurse: RecurseMode,
    pub path_mode: PathMode,
    pub archive_prefix: String,
    pub noarcext: bool,
    pub gen_sha256: bool,
    pub gen_md5: bool,
    pub checksum_stem: bool,
    pub password: String,
    pub encrypt_headers: bool,
    pub encryption_algo: String,
    pub sfx: bool,
    pub sfx_variant: SfxVariant,
    pub sfx_target: SfxTarget,
    pub sfx_installer: SfxInstallerDraft,
    pub sfx_stub: String,
    pub nobitexact: bool,
    pub volumes: String,
    pub comment: String,
    pub excludes: String,
    pub includes: String,
    pub logfile: String,
    pub config: String,
    pub no_config: bool,
    pub quiet: bool,
    pub extra: String,
}

impl Default for CompressOptions {
    fn default() -> Self {
        Self {
            action: ArchiveAction::Add,
            level: Level::M5,
            fast_decomp: false,
            codec: Codec::Auto,
            method_expr: String::new(),
            filters: Filters::default(),
            srep_mode: String::new(),
            srep_opts: String::new(),
            comp_mem: String::new(),
            decomp_mem: String::new(),
            threads: String::new(),
            lzma_mc: String::new(),
            lzma_fb: String::new(),
            solid: Solid::On,
            solid_value: String::new(),
            sort_mode: SortMode::Auto,
            sort_spec: String::new(),
            autodetect: AutodetectMode::Auto,
            autodetect_level: String::new(),
            groups_mode: GroupsMode::BuiltIn,
            groups_file: String::new(),
            recurse: RecurseMode::Default,
            path_mode: PathMode::Relative,
            archive_prefix: String::new(),
            noarcext: false,
            gen_sha256: false,
            gen_md5: false,
            checksum_stem: false,
            password: String::new(),
            encrypt_headers: false,
            encryption_algo: String::new(),
            sfx: false,
            sfx_variant: SfxVariant::Standard,
            sfx_target: SfxTarget::Host,
            sfx_installer: SfxInstallerDraft::default(),
            sfx_stub: String::new(),
            nobitexact: true,
            volumes: String::new(),
            comment: String::new(),
            excludes: String::new(),
            includes: String::new(),
            logfile: String::new(),
            config: String::new(),
            no_config: false,
            quiet: false,
            extra: String::new(),
        }
    }
}

impl CompressOptions {
    pub fn apply_profile(&mut self, profile: QuickProfile) {
        self.codec = Codec::Auto;
        self.method_expr.clear();
        self.solid = Solid::On;
        self.lzma_mc.clear();
        self.lzma_fb.clear();
        self.filters = Filters::default();
        self.srep_mode.clear();
        self.srep_opts.clear();
        self.level = match profile {
            QuickProfile::Fast => Level::M2,
            QuickProfile::Balanced => Level::M5,
            QuickProfile::MaxRatio => Level::Mx,
        };
    }

    pub fn active_profile(&self) -> Option<QuickProfile> {
        if self.codec != Codec::Auto
            || !self.method_expr.trim().is_empty()
            || self.solid != Solid::On
            || !self.lzma_mc.trim().is_empty()
            || !self.lzma_fb.trim().is_empty()
            || self.filters.bcj
            || self.filters.dict
            || self.filters.srep
            || self.filters.rep
            || self.filters.delta
            || self.filters.lzp
            || self.filters.mm
            || self.filters.tta
        {
            return None;
        }
        match self.level {
            Level::M2 => Some(QuickProfile::Fast),
            Level::M5 => Some(QuickProfile::Balanced),
            Level::Mx => Some(QuickProfile::MaxRatio),
            _ => None,
        }
    }

    pub fn srep_flag(&self) -> String {
        let mode = self.srep_mode.trim().trim_start_matches(':');
        let raw_opts = self.srep_opts.trim();
        let lower = raw_opts.to_ascii_lowercase();
        let opts = ["--srep:", "--srep=", "-srep:", "-srep=", "srep:", "srep="]
            .iter()
            .find_map(|pfx| lower.starts_with(pfx).then(|| &raw_opts[pfx.len()..]))
            .or_else(|| {
                (lower == "--srep" || lower == "-srep" || lower == "srep").then_some("")
            })
            .unwrap_or(raw_opts)
            .trim_start_matches(|c| c == ':' || c == '=');
        match (mode.is_empty(), opts.is_empty()) {
            (true, true) => "-srep".to_string(),
            (false, true) => format!("-srep:{mode}"),
            (true, false) => format!("-srep:{opts}"),
            (false, false) => format!("-srep:{mode}:{opts}"),
        }
    }

    pub fn arc_args(&self, archive: &str, items: &[String]) -> Vec<String> {
        let mut a: Vec<String> = vec![self.action.cmd().to_string()];

        if self.action != ArchiveAction::Delete {
            // Method selection: free expression > codec > level profile.
            if !self.method_expr.trim().is_empty() {
                a.push("-m".into());
                a.push(self.method_expr.trim().to_string());
            } else if let Some(m) = self.codec.method() {
                a.push("-m".into());
                a.push(m.to_string());
            } else {
                a.push(self.level.flag(self.fast_decomp).to_string());
            }

            for (on, flag) in [
                (self.filters.bcj, "-bcj"),
                (self.filters.dict, "-dict"),
                (self.filters.rep, "-rep"),
                (self.filters.delta, "-delta"),
                (self.filters.lzp, "-lzp"),
                (self.filters.mm, "-mm"),
                (self.filters.tta, "-tta"),
            ] {
                if on {
                    a.push(flag.to_string());
                }
            }
            if self.filters.srep {
                a.push(self.srep_flag());
            }

            attach(&mut a, "-lc", self.comp_mem.trim());
            attach(&mut a, "-ld", self.decomp_mem.trim());
            attach(&mut a, "-mt", self.threads.trim());

            if self.nobitexact {
                a.push("-nobitexact".into());
                attach(&mut a, "-mc", self.lzma_mc.trim());
                attach(&mut a, "-fb", self.lzma_fb.trim());
            }

            match self.solid {
                Solid::On => a.push("-s".into()),
                Solid::Continuous => a.push("--solid".into()),
                Solid::Off => a.push("-s-".into()),
                Solid::BlockSize | Solid::FileCount | Solid::Custom => {
                    attach(&mut a, "-s", self.solid_value.trim());
                }
                Solid::ByExtension => a.push("-se".into()),
            }

            match self.sort_mode {
                SortMode::Auto => {}
                SortMode::Disabled => a.push("-ds-".into()),
                SortMode::Custom => attach(&mut a, "-ds", self.sort_spec.trim()),
            }

            match self.autodetect {
                AutodetectMode::Auto => {}
                AutodetectMode::ExtensionOnly => a.push("-ma0".into()),
                AutodetectMode::Custom => attach(&mut a, "-ma", self.autodetect_level.trim()),
            }

            match self.groups_mode {
                GroupsMode::BuiltIn => {}
                GroupsMode::Disabled => a.push("--groups-".into()),
                GroupsMode::CustomFile => {
                    let gf = self.groups_file.trim();
                    if !gf.is_empty() {
                        a.push("--groups".into());
                        a.push(gf.to_string());
                    }
                }
            }

            match self.recurse {
                RecurseMode::Default => {}
                RecurseMode::Recursive => a.push("-r".into()),
                RecurseMode::TopLevelOnly => a.push("-r-".into()),
            }

            match self.path_mode {
                PathMode::Relative => {}
                PathMode::StripFirst => a.push("-ep1".into()),
                PathMode::BasenamesOnly => a.push("-ep".into()),
            }

            attach(&mut a, "-ap", self.archive_prefix.trim());
            attach(&mut a, "-v", self.volumes.trim());
            if !self.comment.trim().is_empty() {
                attach(&mut a, "-z", self.comment.trim());
            } else if self.sfx
                && self.sfx_variant == SfxVariant::Installer
                && let Some(inst_cmt) = self.sfx_installer.build_comment()
            {
                a.push("-z".into());
                a.push(inst_cmt);
            }
            if self.sfx {
                match effective_sfx_spec(self.sfx_variant, self.sfx_target, &self.sfx_stub) {
                    None => a.push("-sfx".into()),
                    Some(spec) => a.push(format!("-sfx={spec}")),
                }
            }
        }

        if !self.password.is_empty() {
            let flag = if self.encrypt_headers && self.action != ArchiveAction::Delete {
                "-hp"
            } else {
                "-p"
            };
            attach(&mut a, flag, &self.password);
            if self.action != ArchiveAction::Delete {
                attach(&mut a, "-ae", self.encryption_algo.trim());
            }
        }

        for pat in split_patterns(&self.excludes) {
            attach(&mut a, "-x", &pat);
        }
        for pat in split_patterns(&self.includes) {
            attach(&mut a, "-i", &pat);
        }

        if self.noarcext {
            a.push("--noarcext".into());
        }
        if self.gen_sha256 {
            a.push("--sha256".into());
        }
        if self.gen_md5 {
            a.push("--md5".into());
        }
        if (self.gen_sha256 || self.gen_md5) && self.checksum_stem {
            a.push("--checksum-stem".into());
        }
        attach(&mut a, "-lo", self.logfile.trim());
        if self.no_config {
            a.push("-cfg-".into());
        } else {
            attach(&mut a, "-cfg", self.config.trim());
        }
        if self.quiet {
            a.push("-q".into());
        }

        a.extend(split_args(&self.extra));

        push_operands(&mut a, archive, items);
        a
    }

    pub fn test_args(&self, archive: &str) -> Vec<String> {
        let mut a: Vec<String> = vec!["t".into()];
        if !self.password.is_empty() {
            attach(&mut a, "-p", &self.password);
        }
        if self.noarcext {
            a.push("--noarcext".into());
        }
        if self.gen_sha256 || self.gen_md5 {
            a.push("--verify-checksum".into());
        }
        if self.no_config {
            a.push("-cfg-".into());
        } else {
            attach(&mut a, "-cfg", self.config.trim());
        }
        push_operands(&mut a, archive, &[]);
        a
    }
}

#[derive(Clone, Copy, PartialEq, Eq, Debug)]
pub enum QuickProfile {
    Fast,
    Balanced,
    MaxRatio,
}

#[derive(Clone, Copy, PartialEq, Eq, Debug)]
pub enum Overwrite {
    Always,
    Never,
}

#[derive(Clone, Debug)]
pub struct ExtractOptions {
    pub restore_paths: bool,
    pub overwrite: Overwrite,
    pub password: String,
    pub dest: String,
    pub archive_prefix: String,
    pub workdir: String,
    pub threads: String,
    pub decomp_mem: String,
    pub excludes: String,
    pub includes: String,
    pub logfile: String,
    pub config: String,
    pub no_config: bool,
    pub noarcext: bool,
    pub verify_checksum: bool,
    pub quiet: bool,
    pub verbose_list: bool,
    pub pipe_filter: String,
    pub extra: String,
}

impl Default for ExtractOptions {
    fn default() -> Self {
        Self {
            restore_paths: true,
            overwrite: Overwrite::Always,
            password: String::new(),
            dest: String::new(),
            archive_prefix: String::new(),
            workdir: String::new(),
            threads: String::new(),
            decomp_mem: String::new(),
            excludes: String::new(),
            includes: String::new(),
            logfile: String::new(),
            config: String::new(),
            no_config: false,
            noarcext: false,
            verify_checksum: false,
            quiet: false,
            verbose_list: false,
            pipe_filter: String::new(),
            extra: String::new(),
        }
    }
}

impl ExtractOptions {
    fn common(&self, a: &mut Vec<String>, include_output_opts: bool) {
        if !self.password.is_empty() {
            attach(a, "-p", &self.password);
        }
        attach(a, "-mt", self.threads.trim());
        attach(a, "-ld", self.decomp_mem.trim());
        attach(a, "-ap", self.archive_prefix.trim());
        for pat in split_patterns(&self.excludes) {
            attach(a, "-x", &pat);
        }
        for pat in split_patterns(&self.includes) {
            attach(a, "-i", &pat);
        }
        if self.noarcext {
            a.push("--noarcext".into());
        }
        if self.verify_checksum {
            a.push("--verify-checksum".into());
        }
        if include_output_opts {
            attach(a, "-lo", self.logfile.trim());
            if self.quiet {
                a.push("-q".into());
            }
        }
        if self.no_config {
            a.push("-cfg-".into());
        } else {
            attach(a, "-cfg", self.config.trim());
        }
        a.extend(split_args(&self.extra));
    }

    pub fn extract_args(&self, archive: &str) -> Vec<String> {
        self.extract_args_files(archive, &[])
    }

    pub fn extract_args_files(&self, archive: &str, files: &[String]) -> Vec<String> {
        let mut a: Vec<String> = vec![if self.restore_paths { "x" } else { "e" }.to_string()];
        attach(&mut a, "-dp", self.dest.trim());
        attach(&mut a, "-w", self.workdir.trim());
        a.push(
            match self.overwrite {
                Overwrite::Always => "-o+",
                Overwrite::Never => "-o-",
            }
            .to_string(),
        );
        self.common(&mut a, true);
        push_operands(&mut a, archive, files);
        a
    }

    pub fn list_args(&self, archive: &str) -> Vec<String> {
        let cmd = if self.verbose_list { "v" } else { "l" };
        let mut a: Vec<String> = vec![cmd.into()];
        self.common(&mut a, true);
        push_operands(&mut a, archive, &[]);
        a
    }

    pub fn test_args(&self, archive: &str) -> Vec<String> {
        let mut a: Vec<String> = vec!["t".into()];
        self.common(&mut a, true);
        push_operands(&mut a, archive, &[]);
        a
    }

    pub fn pipe_args(&self, archive: &str) -> Vec<String> {
        let files = split_args(&self.pipe_filter);
        self.pipe_args_files(archive, &files)
    }

    /// `unarc p` of an explicit name list (selected archive entries).
    pub fn pipe_args_files(&self, archive: &str, files: &[String]) -> Vec<String> {
        let mut a: Vec<String> = vec!["p".into()];
        self.common(&mut a, false);
        push_operands(&mut a, archive, files);
        a
    }
}

/// `arc d` of internal archive names (not local disk paths).
pub fn delete_entry_args(opt: &ExtractOptions, archive: &str, names: &[String]) -> Vec<String> {
    let mut a = vec!["d".to_string()];
    if !opt.password.is_empty() {
        attach(&mut a, "-p", &opt.password);
    }
    if opt.noarcext {
        a.push("--noarcext".into());
    }
    if opt.no_config {
        a.push("-cfg-".into());
    } else {
        attach(&mut a, "-cfg", opt.config.trim());
    }
    push_operands(&mut a, archive, names);
    a
}

pub fn sfx_convert_args(
    archive_in: &str,
    sfx_out: &str,
    variant: SfxVariant,
    target: SfxTarget,
    sfx_stub: &str,
) -> Vec<String> {
    let mut a = vec!["s".to_string()];
    if let Some(spec) = effective_sfx_spec(variant, target, sfx_stub) {
        a.push(format!("-sfx={spec}"));
    }
    let outs: Vec<String> = if sfx_out.trim().is_empty() {
        Vec::new()
    } else {
        vec![sfx_out.trim().to_string()]
    };
    push_operands(&mut a, archive_in.trim(), &outs);
    a
}

// ---------------------------------------------------------------------------
// Helpers
// ---------------------------------------------------------------------------

/// Append `flag`+`value` as a single argv entry, or as two entries when the
/// value contains whitespace (safer for path/password arguments).
fn attach(args: &mut Vec<String>, flag: &str, value: &str) {
    if value.is_empty() {
        return;
    }
    if value.chars().any(char::is_whitespace) {
        args.push(flag.to_string());
        args.push(value.to_string());
    } else {
        args.push(format!("{flag}{value}"));
    }
}

/// End of options. Archive paths and entry names may start with `-`.
fn push_operands(args: &mut Vec<String>, archive: &str, files: &[String]) {
    if !args.iter().any(|a| a == "--") {
        args.push("--".into());
    }
    args.push(archive.to_string());
    args.extend(files.iter().cloned());
}

fn split_patterns(s: &str) -> Vec<String> {
    s.split([';', ','])
        .map(str::trim)
        .filter(|p| !p.is_empty())
        .map(str::to_string)
        .collect()
}

/// Split a raw command-line fragment, honouring single and double quotes.
pub fn split_args(s: &str) -> Vec<String> {
    let mut out = Vec::new();
    let mut cur = String::new();
    let mut quote: Option<char> = None;
    let mut started = false;

    for c in s.chars() {
        match c {
            '"' | '\'' if quote == Some(c) => {
                quote = None;
                started = true;
            }
            '"' | '\'' if quote.is_none() => {
                quote = Some(c);
                started = true;
            }
            c if c.is_whitespace() && quote.is_none() => {
                if started || !cur.is_empty() {
                    out.push(std::mem::take(&mut cur));
                    started = false;
                }
            }
            c => {
                cur.push(c);
                started = true;
            }
        }
    }
    if started || !cur.is_empty() {
        out.push(cur);
    }
    out
}

fn quote(s: &str) -> String {
    if s.is_empty() {
        return "\"\"".into();
    }
    if s.chars().any(|c| c.is_whitespace() || c == '"') {
        format!("\"{}\"", s.replace('"', "\\\""))
    } else {
        s.to_string()
    }
}

#[cfg(test)]
pub fn preview(program: &Path, args: &[String]) -> String {
    let mut out = quote(&program.to_string_lossy());
    for a in args {
        out.push(' ');
        out.push_str(&quote(a));
    }
    out
}

/// Same as [`preview`], but password values after `-p` / `-hp` are replaced with `***`.
pub fn preview_redacted(program: &Path, args: &[String]) -> String {
    let mut out = quote(&program.to_string_lossy());
    let mut i = 0;
    while i < args.len() {
        let arg = &args[i];
        out.push(' ');
        if arg == "-p" || arg == "-hp" {
            out.push_str(arg);
            if i + 1 < args.len() {
                out.push_str(" ***");
                i += 2;
                continue;
            }
            i += 1;
            continue;
        }
        if let Some(shown) = redact_glued_password(arg) {
            out.push_str(&shown);
            i += 1;
            continue;
        }
        out.push_str(&quote(arg));
        i += 1;
    }
    out
}

fn redact_glued_password(arg: &str) -> Option<String> {
    if let Some(rest) = arg.strip_prefix("-hp")
        && !rest.is_empty()
    {
        return Some("-hp***".into());
    }
    if let Some(rest) = arg.strip_prefix("-p")
        && !rest.is_empty()
    {
        return Some("-p***".into());
    }
    None
}

// ---------------------------------------------------------------------------
// Item planning (paths stored in the archive)
// ---------------------------------------------------------------------------

fn components_of(p: &Path) -> Vec<std::path::Component<'_>> {
    p.components().collect()
}

/// Deepest directory shared by every parent of `items`.
pub fn common_base(items: &[PathBuf]) -> Option<PathBuf> {
    let parents: Vec<PathBuf> = items
        .iter()
        .map(|p| {
            p.parent()
                .map(Path::to_path_buf)
                .unwrap_or_else(|| p.clone())
        })
        .collect();
    let first = parents.first()?;
    let mut base: Vec<std::path::Component> = components_of(first);
    for p in &parents[1..] {
        let comps = components_of(p);
        let mut n = 0;
        while n < base.len() && n < comps.len() && base[n] == comps[n] {
            n += 1;
        }
        base.truncate(n);
    }
    let mut out = PathBuf::new();
    for c in base {
        out.push(c.as_os_str());
    }
    if out.as_os_str().is_empty() {
        None
    } else {
        Some(out)
    }
}

/// Returns the working directory to run `arc` from plus the item paths to pass,
/// relative to that directory so archives do not contain temporary/absolute paths.
pub fn plan_items(items: &[PathBuf]) -> (Option<PathBuf>, Vec<String>) {
    match common_base(items) {
        Some(base) if base.is_dir() => {
            let rel: Vec<String> = items
                .iter()
                .map(|p| match p.strip_prefix(&base) {
                    Ok(r) => r.to_string_lossy().to_string(),
                    Err(_) => p.to_string_lossy().to_string(),
                })
                .collect();
            (Some(base), rel)
        }
        _ => (
            None,
            items
                .iter()
                .map(|p| p.to_string_lossy().to_string())
                .collect(),
        ),
    }
}

// ---------------------------------------------------------------------------
// Binary discovery
// ---------------------------------------------------------------------------

pub fn find_binary(name: &str) -> Option<PathBuf> {
    let file = if cfg!(windows) {
        format!("{name}.exe")
    } else {
        name.to_string()
    };
    find_named(&file)
}

/// Locate the platform SFX stub (`arc.sfx.exe` on Windows, falling back to `arc.sfx`).
pub fn find_sfx_stub() -> Option<PathBuf> {
    find_sfx_stub_for(SfxVariant::Standard, SfxTarget::Host)
}

pub fn find_sfx_stub_for(variant: SfxVariant, target: SfxTarget) -> Option<PathBuf> {
    let file = target.stub_filename(variant);
    let sub = target.build_sub();
    for root in search_roots_for(sub) {
        let cand = root.join(&file);
        if cand.is_file() {
            return Some(cand.canonicalize().unwrap_or(cand));
        }
    }
    if target == SfxTarget::Host {
        return find_named(&file);
    }
    None
}

fn find_named(file: &str) -> Option<PathBuf> {
    for root in search_roots() {
        let cand = root.join(file);
        if cand.is_file() {
            return Some(cand.canonicalize().unwrap_or(cand));
        }
    }
    if let Some(paths) = std::env::var_os("PATH") {
        for dir in std::env::split_paths(&paths) {
            let cand = dir.join(file);
            if cand.is_file() {
                return Some(cand);
            }
        }
    }
    None
}

fn search_roots() -> Vec<PathBuf> {
    let build_sub = SfxTarget::Host.build_sub();
    search_roots_for(build_sub)
}

fn search_roots_for(build_sub: &str) -> Vec<PathBuf> {
    let mut roots: Vec<PathBuf> = Vec::new();
    if let Ok(exe) = std::env::current_exe()
        && let Some(dir) = exe.parent()
    {
        roots.push(dir.to_path_buf());
        // dev layout: <repo>/gui/target/{debug,release}
        for rel in ["..", "../..", "../../..", "../../../.."] {
            let base = dir.join(rel);
            roots.push(base.join(build_sub));
            roots.push(base.join("build/linux"));
            roots.push(base.join("src"));
            roots.push(base);
        }
    }
    if let Ok(cwd) = std::env::current_dir() {
        roots.push(cwd.join(build_sub));
        roots.push(cwd.join("build/linux"));
        roots.push(cwd.join("src"));
        roots.push(cwd.join("..").join(build_sub));
        roots.push(cwd.join("../build/linux"));
        roots.push(cwd.join("../src"));
        roots.push(cwd);
    }

    #[cfg(unix)]
    {
        roots.push(PathBuf::from("/usr/local/lib/freearc"));
        roots.push(PathBuf::from("/usr/lib/freearc"));
        roots.push(PathBuf::from("/usr/local/lib/arc"));
        roots.push(PathBuf::from("/usr/lib/arc"));
        roots.push(PathBuf::from("/usr/local/bin"));
        roots.push(PathBuf::from("/usr/bin"));
    }
    roots
}

// ---------------------------------------------------------------------------
// Pre-scan & Progress parsing
// ---------------------------------------------------------------------------

#[derive(Clone, Debug, Default)]
pub struct ProgressState {
    pub total_bytes: u64,
    pub total_files: u64,
    pub processed_bytes: u64,
    pub processed_files: u64,
    pub current_file: String,
    pub started_at: Option<Instant>,
    /// Short label for the bar: solid block, sorting, CRC, quiet mode, …
    pub phase: String,
    /// 0..=1 from a `\r` percentage tick, when the tool emits one.
    pub percent: Option<f32>,
}

impl ProgressState {
    pub fn reset(&mut self, total_bytes: u64, total_files: u64) {
        self.total_bytes = total_bytes;
        self.total_files = total_files;
        self.processed_bytes = 0;
        self.processed_files = 0;
        self.current_file.clear();
        self.started_at = Some(Instant::now());
        self.phase.clear();
        self.percent = None;
    }

    pub fn fraction(&self) -> Option<f32> {
        // Percentage ticks describe the solid block itself. File announcements
        // (`Compressing …`) are printed before that block runs, so they must
        // not compete with a live percent.
        if self.processed_bytes == 0
            && let Some(p) = self.percent
        {
            return Some(p.clamp(0.0, 1.0));
        }
        if self.total_bytes > 0 && self.processed_bytes > 0 {
            Some((self.processed_bytes as f64 / self.total_bytes as f64).clamp(0.0, 1.0) as f32)
        } else if self.total_files > 0 && self.processed_files > 0 {
            Some((self.processed_files as f64 / self.total_files as f64).clamp(0.0, 1.0) as f32)
        } else {
            None
        }
    }

    fn accounted_bytes(&self) -> u64 {
        if self.processed_bytes > 0 {
            self.processed_bytes
        } else if let Some(p) = self.percent
            && self.total_bytes > 0
        {
            (p.clamp(0.0, 1.0) as f64 * self.total_bytes as f64) as u64
        } else {
            0
        }
    }

    pub fn throughput_bps(&self) -> Option<f64> {
        let elapsed = self.started_at?.elapsed().as_secs_f64();
        let bytes = self.accounted_bytes();
        if elapsed > 0.25 && bytes > 0 {
            Some(bytes as f64 / elapsed)
        } else {
            None
        }
    }

    pub fn eta(&self) -> Option<Duration> {
        let frac = self.fraction()?;
        if frac <= 0.01 || frac >= 1.0 {
            return None;
        }
        let elapsed = self.started_at?.elapsed().as_secs_f64();
        if elapsed < 0.5 {
            return None;
        }
        let remaining = elapsed * ((1.0 - frac as f64) / frac as f64);
        if remaining.is_finite() && remaining >= 0.0 {
            Some(Duration::from_secs_f64(remaining))
        } else {
            None
        }
    }

    /// Parse a single stdout/stderr line from `arc` or `unarc`.
    ///
    /// `Compressing <file>` is an announcement printed before the solid block
    /// runs, so it updates the phase and current name without moving the byte
    /// counter. `Extracting` / `Testing` / `Skipping` are counted as they happen.
    pub fn observe_line(&mut self, line: &str) {
        let trimmed = line.trim();
        if is_status_tick(trimmed) {
            self.observe_tick(trimmed);
            return;
        }
        if let Some(rest) = trimmed.strip_prefix("Compressing ") {
            self.phase = "Solid block".into();
            if let Some((name, _)) = parse_file_bytes(rest) {
                self.current_file = name.to_string();
            } else {
                self.current_file = rest.to_string();
            }
            return;
        }
        if trimmed.starts_with("Adding ") {
            self.phase = "Preparing".into();
            return;
        }
        for (prefix, phase) in [
            ("Extracting ", "Extracting"),
            ("Testing ", "Testing"),
            ("Skipping ", "Skipping"),
        ] {
            if let Some(rest) = trimmed.strip_prefix(prefix) {
                self.phase = phase.into();
                self.percent = None;
                if let Some((name, bytes)) = parse_file_bytes(rest) {
                    self.current_file = name.to_string();
                    self.processed_bytes = self.processed_bytes.saturating_add(bytes);
                    self.processed_files = self.processed_files.saturating_add(1);
                } else {
                    self.current_file = rest.to_string();
                    self.processed_files = self.processed_files.saturating_add(1);
                }
                return;
            }
        }
        if trimmed.starts_with("Creating volume") {
            self.phase = "Writing volume".into();
            return;
        }
        if let Some(phase) = phase_hint(trimmed) {
            self.phase = phase.into();
        }
    }

    /// A carriage-return status chunk (`45%`, `srep: 12.5%`, …).
    pub fn observe_tick(&mut self, chunk: &str) {
        if let Some(p) = parse_percent(chunk)
            && self.processed_bytes == 0
        {
            self.percent = Some(p);
        }
        if let Some(phase) = phase_hint(chunk) {
            self.phase = phase.into();
        }
    }
}

/// Short `\r` / status lines that should move the bar and stay out of the log.
pub fn is_status_tick(line: &str) -> bool {
    let t = line.trim();
    !t.is_empty() && t.len() <= 48 && !t.contains("bytes)") && parse_percent(t).is_some()
}

fn parse_percent(s: &str) -> Option<f32> {
    let b = s.as_bytes();
    let mut i = 0;
    let mut last = None;
    while i < b.len() {
        if b[i].is_ascii_digit() {
            let start = i;
            i += 1;
            while i < b.len() && (b[i].is_ascii_digit() || b[i] == b'.') {
                i += 1;
            }
            let mut j = i;
            while j < b.len() && b[j] == b' ' {
                j += 1;
            }
            if j < b.len()
                && b[j] == b'%'
                && let Ok(v) = s[start..i].parse::<f32>()
                && (0.0..=100.0).contains(&v)
            {
                last = Some(v / 100.0);
                i = j + 1;
                continue;
            }
        } else {
            i += 1;
        }
    }
    last
}

fn phase_hint(line: &str) -> Option<&'static str> {
    let l = line.to_ascii_lowercase();
    if l.contains("crc") && (l.contains("check") || l.contains("verif") || l.contains("error")) {
        return Some("CRC check");
    }
    if l.contains("sorting") || l.starts_with("sort ") {
        return Some("Sorting");
    }
    if l.contains("solid") && l.len() <= 80 {
        return Some("Solid block");
    }
    None
}

fn parse_file_bytes(rest: &str) -> Option<(&str, u64)> {
    let rest = rest.trim();
    let suffix = rest.strip_suffix(" bytes)")?;
    let open = suffix.rfind(" (")?;
    let name = &rest[..open];
    let num_str = &suffix[open + 2..];
    let bytes = num_str.parse::<u64>().ok()?;
    Some((name, bytes))
}

/// Recursively sum bytes and file count for `items` before compression.
pub fn scan_input_totals(items: &[PathBuf]) -> (u64, u64) {
    let mut bytes = 0u64;
    let mut files = 0u64;
    let mut stack: Vec<PathBuf> = items.to_vec();
    while let Some(p) = stack.pop() {
        if let Ok(meta) = std::fs::symlink_metadata(&p) {
            if meta.is_dir() {
                if let Ok(rd) = std::fs::read_dir(&p) {
                    for entry in rd.flatten() {
                        stack.push(entry.path());
                    }
                }
            } else if meta.is_file() {
                bytes = bytes.saturating_add(meta.len());
                files = files.saturating_add(1);
            }
        }
    }
    (bytes, files)
}

/// Parse `unarc l` footer line: `<N> files, <B> bytes, <C> compressed`.
pub fn parse_list_footer(line: &str) -> Option<(u64, u64)> {
    let parts: Vec<&str> = line.split(',').collect();
    if parts.len() < 2 {
        return None;
    }
    let files = parts[0]
        .trim()
        .strip_suffix(" files")?
        .trim()
        .parse::<u64>()
        .ok()?;
    let bytes = parts[1]
        .trim()
        .strip_suffix(" bytes")?
        .trim()
        .parse::<u64>()
        .ok()?;
    Some((bytes, files))
}

/// Filename from one `unarc l` / `unarc v` row, if the line is a file entry.
///
/// Short list rows are `YYYY-MM-DD HH:MM:SS` + a 12-column size/`-dir-` field +
/// a one-character encrypted marker + the name. Verbose rows add mode, packed
/// size and CRC before that marker (72-byte prefix).
pub fn parse_list_filename(line: &str) -> Option<String> {
    let line = line.trim_end();
    let b = line.as_bytes();
    if b.len() < 34 || !is_list_datetime(line) {
        return None;
    }
    let verbose = matches!(b[20], b'-' | b'd' | b'l' | b'c' | b'b' | b'p' | b's');
    let start = if verbose { 72 } else { 32 };
    if line.len() <= start {
        return None;
    }
    let mut name = line[start..].trim();
    if let Some((left, _)) = name.split_once(" -> ") {
        name = left.trim();
    }
    if name.is_empty() {
        None
    } else {
        Some(name.to_string())
    }
}

fn is_list_datetime(line: &str) -> bool {
    let b = line.as_bytes();
    b.len() >= 19
        && b[4] == b'-'
        && b[7] == b'-'
        && b[10] == b' '
        && b[13] == b':'
        && b[16] == b':'
        && b[..4].iter().all(u8::is_ascii_digit)
        && b[5..7].iter().all(u8::is_ascii_digit)
        && b[8..10].iter().all(u8::is_ascii_digit)
}

pub fn probe_archive_totals(
    unarc_bin: &Path,
    archive: &str,
    password: &str,
    noarcext: bool,
    config: &str,
    no_config: bool,
) -> (u64, u64) {
    let mut args = vec!["l".to_string()];
    if !password.is_empty() {
        attach(&mut args, "-p", password);
    }
    if noarcext {
        args.push("--noarcext".into());
    }
    if no_config {
        args.push("-cfg-".into());
    } else {
        attach(&mut args, "-cfg", config.trim());
    }
    push_operands(&mut args, archive, &[]);

    let mut cmd = Command::new(unarc_bin);
    cmd.args(&args).stdin(Stdio::null());
    #[cfg(windows)]
    {
        use std::os::windows::process::CommandExt;
        const CREATE_NO_WINDOW: u32 = 0x0800_0000;
        cmd.creation_flags(CREATE_NO_WINDOW);
    }
    let Ok(out) = cmd.output() else {
        return (0, 0);
    };
    let text = String::from_utf8_lossy(&out.stdout);
    for line in text.lines().rev() {
        if let Some((b, f)) = parse_list_footer(line.trim()) {
            return (b, f);
        }
    }
    (0, 0)
}

pub fn probe_binary_version(bin: &Path) -> Option<String> {
    let mut cmd = Command::new(bin);
    cmd.arg("--help").stdin(Stdio::null());
    #[cfg(windows)]
    {
        use std::os::windows::process::CommandExt;
        const CREATE_NO_WINDOW: u32 = 0x0800_0000;
        cmd.creation_flags(CREATE_NO_WINDOW);
    }
    let out = cmd.output().ok()?;
    let combined = format!(
        "{}\n{}",
        String::from_utf8_lossy(&out.stdout),
        String::from_utf8_lossy(&out.stderr)
    );
    combined
        .lines()
        .map(str::trim)
        .find(|l| !l.is_empty())
        .map(|l| l.chars().take(100).collect())
}

// ---------------------------------------------------------------------------
// Process execution with streamed output
// ---------------------------------------------------------------------------

#[derive(Debug)]
pub enum Event {
    Line(String),
    /// Carriage-return progress update. Not written to the log.
    Tick(String),
    Done {
        code: i32,
        duration: Duration,
    },
}

pub struct Job {
    pub rx: Receiver<Event>,
    pub finished: Arc<AtomicBool>,
    child: Arc<Mutex<Option<Child>>>,
    #[cfg(windows)]
    win_job: Arc<Mutex<Option<WinJob>>>,
}

impl Job {
    /// Ask the whole process tree to stop, then force it.
    ///
    /// On Unix the child is a new process-group leader, so `SIGINT` then
    /// `SIGTERM` reach `arc`/`unarc` and external compressors (srep, lolz, …)
    /// before `SIGKILL`. On Windows the tree is a Job Object.
    pub fn cancel(&self) {
        #[cfg(unix)]
        {
            let pid = self
                .child
                .lock()
                .ok()
                .and_then(|g| g.as_ref().map(|c| c.id()));
            let child = Arc::clone(&self.child);
            let finished = Arc::clone(&self.finished);
            if let Some(pid) = pid {
                thread::spawn(move || {
                    signal_group(pid, 2);
                    if wait_finished(&finished, Duration::from_millis(400)) {
                        return;
                    }
                    signal_group(pid, 15);
                    if wait_finished(&finished, Duration::from_millis(800)) {
                        return;
                    }
                    signal_group(pid, 9);
                    if let Ok(mut guard) = child.lock()
                        && let Some(ch) = guard.as_mut()
                    {
                        let _ = ch.kill();
                    }
                });
                return;
            }
        }
        #[cfg(windows)]
        {
            let killed = self
                .win_job
                .lock()
                .ok()
                .and_then(|g| g.as_ref().map(terminate_win_job))
                .unwrap_or(false);
            if killed {
                return;
            }
        }
        if let Ok(mut guard) = self.child.lock()
            && let Some(child) = guard.as_mut()
        {
            let _ = child.kill();
        }
    }
}

impl Drop for Job {
    fn drop(&mut self) {
        #[cfg(windows)]
        if let Ok(mut guard) = self.win_job.lock()
            && let Some(job) = guard.take()
        {
            close_win_job(job);
        }
    }
}

#[cfg(unix)]
fn wait_finished(finished: &AtomicBool, timeout: Duration) -> bool {
    let deadline = Instant::now() + timeout;
    loop {
        if finished.load(Ordering::SeqCst) {
            return true;
        }
        let now = Instant::now();
        if now >= deadline {
            return false;
        }
        thread::sleep((deadline - now).min(Duration::from_millis(50)));
    }
}

#[cfg(unix)]
fn signal_group(pid: u32, sig: i32) {
    unsafe extern "C" {
        fn kill(pid: i32, sig: i32) -> i32;
    }
    let pid = pid as i32;
    unsafe {
        kill(-pid, sig);
        kill(pid, sig);
    }
}

#[cfg(windows)]
struct WinJob(*mut std::ffi::c_void);
#[cfg(windows)]
unsafe impl Send for WinJob {}

#[cfg(windows)]
fn assign_kill_job(child: &Child) -> Option<WinJob> {
    use std::os::windows::io::AsRawHandle;
    unsafe extern "system" {
        fn CreateJobObjectW(
            attrs: *mut std::ffi::c_void,
            name: *const u16,
        ) -> *mut std::ffi::c_void;
        fn AssignProcessToJobObject(
            job: *mut std::ffi::c_void,
            process: *mut std::ffi::c_void,
        ) -> i32;
        fn CloseHandle(handle: *mut std::ffi::c_void) -> i32;
    }
    unsafe {
        let job = CreateJobObjectW(std::ptr::null_mut(), std::ptr::null());
        if job.is_null() {
            return None;
        }
        let process = child.as_raw_handle() as *mut std::ffi::c_void;
        if AssignProcessToJobObject(job, process) == 0 {
            CloseHandle(job);
            return None;
        }
        Some(WinJob(job))
    }
}

#[cfg(windows)]
fn terminate_win_job(job: &WinJob) -> bool {
    unsafe extern "system" {
        fn TerminateJobObject(job: *mut std::ffi::c_void, code: u32) -> i32;
    }
    unsafe { TerminateJobObject(job.0, 1) != 0 }
}

#[cfg(windows)]
fn close_win_job(job: WinJob) {
    unsafe extern "system" {
        fn CloseHandle(handle: *mut std::ffi::c_void) -> i32;
    }
    unsafe {
        CloseHandle(job.0);
    }
}

/// Split a growing stdout buffer into newline lines and `\r` progress ticks.
fn drain_chunks(acc: &mut String) -> Vec<Event> {
    let mut out = Vec::new();
    while let Some(pos) = acc.find(['\n', '\r']) {
        let text: String = acc.drain(..pos).collect();
        let delim = match acc.chars().next() {
            Some(c) => c,
            None => break,
        };
        acc.drain(..delim.len_utf8());
        let mut as_line = true;
        if delim == '\r' && acc.starts_with('\n') {
            acc.drain(..'\n'.len_utf8());
        } else if delim == '\r' {
            as_line = false;
        }
        let text = text.trim();
        if text.is_empty() {
            continue;
        }
        if as_line {
            out.push(Event::Line(text.to_string()));
        } else {
            out.push(Event::Tick(text.to_string()));
        }
    }
    out
}

fn pump<R: Read + Send + 'static>(mut reader: R, tx: Sender<Event>) {
    thread::spawn(move || {
        let mut buf = [0u8; 8192];
        let mut acc = String::new();
        let mut dumped_oversize = false;
        loop {
            match reader.read(&mut buf) {
                Ok(0) => break,
                Ok(n) => {
                    acc.push_str(&String::from_utf8_lossy(&buf[..n]));
                    if acc.len() > 256 * 1024 {
                        acc.clear();
                        if !dumped_oversize {
                            dumped_oversize = true;
                            if tx
                                .send(Event::Line("… truncated oversized output chunk …".into()))
                                .is_err()
                            {
                                return;
                            }
                        }
                        continue;
                    }
                    for ev in drain_chunks(&mut acc) {
                        if tx.send(ev).is_err() {
                            return;
                        }
                    }
                }
                Err(_) => break,
            }
        }
        let rest = acc.trim();
        if !rest.is_empty() {
            let _ = tx.send(Event::Line(rest.to_string()));
        }
    });
}

pub fn spawn(program: &Path, args: &[String], cwd: Option<&Path>) -> std::io::Result<Job> {
    let mut cmd = Command::new(program);
    cmd.args(args)
        .stdin(Stdio::null())
        .stdout(Stdio::piped())
        .stderr(Stdio::piped());
    if let Some(dir) = cwd {
        cmd.current_dir(dir);
    }
    #[cfg(unix)]
    {
        use std::os::unix::process::CommandExt;
        cmd.process_group(0);
    }
    #[cfg(windows)]
    {
        use std::os::windows::process::CommandExt;
        const CREATE_NO_WINDOW: u32 = 0x0800_0000;
        const CREATE_NEW_PROCESS_GROUP: u32 = 0x0000_0200;
        cmd.creation_flags(CREATE_NO_WINDOW | CREATE_NEW_PROCESS_GROUP);
    }

    let mut child = cmd.spawn()?;
    #[cfg(windows)]
    let win_job = Arc::new(Mutex::new(assign_kill_job(&child)));
    let stdout = child.stdout.take();
    let stderr = child.stderr.take();

    let (tx, rx) = channel();
    if let Some(out) = stdout {
        pump(out, tx.clone());
    }
    if let Some(err) = stderr {
        pump(err, tx.clone());
    }

    let child = Arc::new(Mutex::new(Some(child)));
    let finished = Arc::new(AtomicBool::new(false));
    let start = Instant::now();

    {
        let child = Arc::clone(&child);
        let finished = Arc::clone(&finished);
        thread::spawn(move || {
            let mut code = -1;
            loop {
                let mut guard = match child.lock() {
                    Ok(g) => g,
                    Err(_) => break,
                };
                let running = match guard.as_mut() {
                    Some(c) => match c.try_wait() {
                        Ok(Some(status)) => {
                            code = status.code().unwrap_or(-1);
                            false
                        }
                        Ok(None) => true,
                        Err(_) => false,
                    },
                    None => false,
                };
                drop(guard);
                if !running {
                    break;
                }
                thread::sleep(Duration::from_millis(80));
            }
            finished.store(true, Ordering::SeqCst);
            let _ = tx.send(Event::Done {
                code,
                duration: start.elapsed(),
            });
        });
    }

    Ok(Job {
        rx,
        finished,
        child,
        #[cfg(windows)]
        win_job,
    })
}

// ---------------------------------------------------------------------------
// Tests
// ---------------------------------------------------------------------------

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn splits_quoted_arguments() {
        assert_eq!(
            split_args("-a \"b c\" 'd e' f"),
            vec!["-a", "b c", "d e", "f"]
        );
        assert!(split_args("   ").is_empty());
    }

    #[test]
    fn level_and_codec_flags() {
        assert_eq!(Level::Store.flag(false), "-m0");
        assert_eq!(Level::M5.flag(false), "-m5");
        assert_eq!(Level::M5.flag(true), "-m5x");
        assert_eq!(Level::Mx.flag(false), "-mx");
        assert_eq!(Level::Mx.flag(true), "-m9x");
        assert_eq!(Codec::Ppmd.method(), Some("ppmd"));
        assert_eq!(Codec::Auto.method(), None);
    }

    #[test]
    fn default_compression_arguments() {
        let opt = CompressOptions::default();
        assert_eq!(opt.active_profile(), Some(QuickProfile::Balanced));
        let args = opt.arc_args("/tmp/out.arc", &["dir".to_string()]);
        assert_eq!(
            args,
            vec!["a", "-m5", "-nobitexact", "-s", "--", "/tmp/out.arc", "dir"]
        );
    }

    #[test]
    fn active_profile_tracks_preset_changes() {
        let mut opt = CompressOptions::default();
        assert_eq!(opt.active_profile(), Some(QuickProfile::Balanced));
        opt.apply_profile(QuickProfile::Fast);
        assert_eq!(opt.active_profile(), Some(QuickProfile::Fast));
        opt.apply_profile(QuickProfile::MaxRatio);
        assert_eq!(opt.active_profile(), Some(QuickProfile::MaxRatio));
        opt.filters.rep = true;
        assert_eq!(opt.active_profile(), None);
    }

    #[test]
    fn codec_wins_over_level_and_expression_wins_over_both() {
        let mut opt = CompressOptions {
            codec: Codec::Tornado,
            ..Default::default()
        };
        let args = opt.arc_args("a.arc", &[]);
        assert_eq!(args[0], "a");
        assert_eq!(&args[1..3], &["-m", "tor"]);

        opt.method_expr = "exe+lzma:64m".into();
        let args = opt.arc_args("a.arc", &[]);
        assert_eq!(&args[1..3], &["-m", "exe+lzma:64m"]);
    }

    #[test]
    fn full_option_set_is_rendered() {
        let opt = CompressOptions {
            level: Level::Mx,
            filters: Filters {
                bcj: true,
                dict: true,
                tta: true,
                ..Default::default()
            },
            lzma_mc: "128".into(),
            lzma_fb: "273".into(),
            threads: "4".into(),
            solid: Solid::Continuous,
            sort_mode: SortMode::Disabled,
            autodetect: AutodetectMode::ExtensionOnly,
            groups_mode: GroupsMode::Disabled,
            recurse: RecurseMode::TopLevelOnly,
            path_mode: PathMode::BasenamesOnly,
            password: "s3 cr3t".into(),
            encrypt_headers: true,
            encryption_algo: "aes-192".into(),
            volumes: "10m".into(),
            excludes: "*.tmp; build/*".into(),
            nobitexact: true,
            noarcext: true,
            no_config: true,
            quiet: true,
            extra: "--extra-flag".into(),
            ..Default::default()
        };

        let args = opt.arc_args("out.arc", &["src".into()]);
        assert_eq!(args[0], "a");
        assert!(args.contains(&"-mx".to_string()));
        assert!(args.contains(&"-bcj".to_string()));
        assert!(args.contains(&"-dict".to_string()));
        assert!(args.contains(&"-tta".to_string()));
        assert!(args.contains(&"-mc128".to_string()));
        assert!(args.contains(&"-fb273".to_string()));
        assert!(args.contains(&"-mt4".to_string()));
        assert!(args.contains(&"--solid".to_string()));
        assert!(args.contains(&"-ds-".to_string()));
        assert!(args.contains(&"-ma0".to_string()));
        assert!(args.contains(&"--groups-".to_string()));
        assert!(args.contains(&"-r-".to_string()));
        assert!(args.contains(&"-ep".to_string()));
        assert!(args.contains(&"-hp".to_string()));
        assert!(args.contains(&"s3 cr3t".to_string()));
        assert!(args.contains(&"-aeaes-192".to_string()));
        assert!(args.contains(&"-x*.tmp".to_string()));
        assert!(args.contains(&"-xbuild/*".to_string()));
        assert!(args.contains(&"-v10m".to_string()));
        assert!(args.contains(&"-nobitexact".to_string()));
        assert!(args.contains(&"--noarcext".to_string()));
        assert!(args.contains(&"-cfg-".to_string()));
        assert!(args.contains(&"-q".to_string()));
        assert_eq!(args.last().unwrap(), "src");
    }

    #[test]
    fn srep_filter_flag_formats_mode_and_opts() {
        let mut opt = CompressOptions::default();
        opt.filters.srep = true;
        assert!(opt.arc_args("a.arc", &[]).contains(&"-srep".to_string()));
        assert_eq!(opt.active_profile(), None);

        opt.srep_mode = "m3f".into();
        assert!(opt.arc_args("a.arc", &[]).contains(&"-srep:m3f".to_string()));

        opt.srep_opts = "l512:a4".into();
        assert!(
            opt.arc_args("a.arc", &[])
                .contains(&"-srep:m3f:l512:a4".to_string())
        );

        opt.srep_mode.clear();
        opt.srep_opts = "srep:m5:mem256mb".into();
        assert!(
            opt.arc_args("a.arc", &[])
                .contains(&"-srep:m5:mem256mb".to_string())
        );

        opt.apply_profile(QuickProfile::Balanced);
        assert!(!opt.filters.srep);
        assert!(opt.srep_mode.is_empty());
        assert!(opt.srep_opts.is_empty());
    }

    #[test]
    fn checksum_flags_are_strictly_opt_in() {
        let mut comp = CompressOptions::default();
        let default_args = comp.arc_args("a.arc", &["file.txt".into()]);
        assert!(!default_args.iter().any(|s| s.contains("sha256") || s.contains("md5") || s.contains("checksum")));

        comp.gen_sha256 = true;
        comp.gen_md5 = true;
        comp.checksum_stem = true;
        let cargs = comp.arc_args("a.arc", &["file.txt".into()]);
        assert!(cargs.contains(&"--sha256".to_string()));
        assert!(cargs.contains(&"--md5".to_string()));
        assert!(cargs.contains(&"--checksum-stem".to_string()));
        assert!(comp.test_args("a.arc").contains(&"--verify-checksum".to_string()));

        let mut ext = ExtractOptions::default();
        assert!(!ext.extract_args("a.arc").contains(&"--verify-checksum".to_string()));
        ext.verify_checksum = true;
        assert!(ext.extract_args("a.arc").contains(&"--verify-checksum".to_string()));
        assert!(ext.test_args("a.arc").contains(&"--verify-checksum".to_string()));
    }

    #[test]
    fn mc_fb_omitted_when_bitexact() {
        let opt = CompressOptions {
            nobitexact: false,
            lzma_mc: "128".into(),
            lzma_fb: "273".into(),
            ..Default::default()
        };
        let args = opt.arc_args("out.arc", &["src".into()]);
        assert!(!args.iter().any(|a| a.starts_with("-mc")));
        assert!(!args.iter().any(|a| a.starts_with("-fb")));
        assert!(!args.contains(&"-nobitexact".to_string()));
    }

    #[test]
    fn extraction_arguments() {
        let mut opt = ExtractOptions {
            dest: "/tmp/out dir".into(),
            password: "pw".into(),
            threads: "4".into(),
            decomp_mem: "256m".into(),
            workdir: "/tmp/work".into(),
            quiet: true,
            ..Default::default()
        };
        let args = opt.extract_args("in.arc");
        assert_eq!(args[0], "x");
        assert_eq!(&args[1..3], &["-dp", "/tmp/out dir"]);
        assert!(args.contains(&"-w/tmp/work".to_string()));
        assert!(args.contains(&"-o+".to_string()));
        assert!(args.contains(&"-ppw".to_string()));
        assert!(args.contains(&"-mt4".to_string()));
        assert!(args.contains(&"-ld256m".to_string()));
        assert!(args.contains(&"-q".to_string()));
        assert_eq!(args.last().unwrap(), "in.arc");

        opt.restore_paths = false;
        opt.overwrite = Overwrite::Never;
        let args = opt.extract_args("in.arc");
        assert_eq!(args[0], "e");
        assert!(args.contains(&"-o-".to_string()));
    }

    #[test]
    fn listing_test_pipe_and_sfx_arguments() {
        let mut opt = ExtractOptions::default();
        assert_eq!(opt.list_args("a.arc"), vec!["l", "--", "a.arc"]);
        opt.verbose_list = true;
        assert_eq!(opt.list_args("a.arc"), vec!["v", "--", "a.arc"]);
        assert_eq!(opt.test_args("a.arc"), vec!["t", "--", "a.arc"]);
        opt.pipe_filter = "README.md".into();
        assert_eq!(
            opt.pipe_args("a.arc"),
            vec!["p", "--", "a.arc", "README.md"]
        );
        assert_eq!(
            sfx_convert_args("a.arc", "a.run", SfxVariant::Standard, SfxTarget::Host, ""),
            vec!["s", "--", "a.arc", "a.run"]
        );
        assert_eq!(
            sfx_convert_args(
                "a.arc",
                "setup.exe",
                SfxVariant::Gui,
                SfxTarget::Win64,
                ""
            ),
            vec!["s", "-sfx=win64-gui", "--", "a.arc", "setup.exe"]
        );

        let mut comp = CompressOptions {
            sfx: true,
            sfx_variant: SfxVariant::Installer,
            sfx_target: SfxTarget::LinuxX64,
            sfx_installer: SfxInstallerDraft {
                title: "My App".into(),
                run_win: "setup.exe /S".into(),
                run_unix: "./install.sh".into(),
                temp: true,
                keep_temp: false,
                silent: true,
            },
            ..Default::default()
        };
        let args = comp.arc_args("setup.run", &["dir".into()]);
        assert!(args.contains(&"-sfx=linux-inst".to_string()));
        assert!(args.contains(&"-z".to_string()));
        assert!(args.iter().any(|x| x.contains("RunUnix=./install.sh")));
        comp.sfx_variant = SfxVariant::Mini;
        comp.sfx_target = SfxTarget::Host;
        assert_eq!(
            effective_sfx_spec(comp.sfx_variant, comp.sfx_target, ""),
            Some("mini".to_string())
        );
        let del = ExtractOptions {
            password: "pw".into(),
            ..Default::default()
        };
        assert_eq!(
            delete_entry_args(&del, "-a.arc", &["-readme".into()]),
            vec!["d", "-ppw", "--", "-a.arc", "-readme"]
        );
    }

    #[test]
    fn progress_parses_cli_lines_and_footer() {
        let mut prog = ProgressState::default();
        prog.reset(1000, 2);
        // Announced before the solid block actually runs: phase only, no bytes.
        prog.observe_line("Compressing dir/a.txt (400 bytes)");
        assert_eq!(prog.processed_bytes, 0);
        assert_eq!(prog.phase, "Solid block");
        assert_eq!(prog.current_file, "dir/a.txt");
        assert_eq!(prog.fraction(), None);

        prog.observe_tick("srep: 40%");
        assert_eq!(prog.percent, Some(0.4));
        assert_eq!(prog.fraction(), Some(0.4));

        prog.observe_line("ERROR: file x failed CRC check");
        assert_eq!(prog.phase, "CRC check");

        prog.observe_line("Extracting dir/b.txt (600 bytes)");
        assert_eq!(prog.processed_bytes, 600);
        assert_eq!(prog.processed_files, 1);
        assert!(prog.percent.is_none());
        assert_eq!(prog.fraction(), Some(0.6));

        assert_eq!(
            parse_list_footer("42 files, 123456 bytes, 65432 compressed"),
            Some((123456, 42))
        );
    }

    #[test]
    fn carriage_return_ticks_are_split_from_lines() {
        let mut acc = "Compressing a.txt (4 bytes)\r\n45%\r90%\n".to_string();
        let ev = drain_chunks(&mut acc);
        assert!(matches!(ev[0], Event::Line(ref s) if s == "Compressing a.txt (4 bytes)"));
        assert!(matches!(ev[1], Event::Tick(ref s) if s == "45%"));
        assert!(matches!(ev[2], Event::Line(ref s) if s == "90%"));
        assert!(acc.is_empty());
    }

    #[test]
    fn list_rows_yield_filenames() {
        let timestr = "2024-01-02 03:04:05";
        let size = format!("{:>11.0}", 12.0);
        let file = format!("{timestr} {size} readme.txt");
        assert_eq!(parse_list_filename(&file).as_deref(), Some("readme.txt"));
        let dir = format!("{timestr}       -dir- docs");
        assert_eq!(parse_list_filename(&dir).as_deref(), Some("docs"));
        let link = format!("{timestr} {size} link -> /tmp/x");
        assert_eq!(parse_list_filename(&link).as_deref(), Some("link"));
        let secret = format!("{timestr} {size}*secret.txt");
        assert_eq!(parse_list_filename(&secret).as_deref(), Some("secret.txt"));
        assert!(parse_list_filename("Date/time                  Size Filename").is_none());
        assert!(parse_list_filename("42 files, 10 bytes, 4 compressed").is_none());

        // verbose: mode(10) size(15) packed(15) crc(8), then marker, then name
        let verbose = format!(
            "{timestr} -rw-r--r-- {:>15.0} {:>15.0} aabbccdd my file.txt",
            12.0, 8.0
        );
        assert_eq!(
            parse_list_filename(&verbose).as_deref(),
            Some("my file.txt")
        );
    }

    #[test]
    fn plan_items_uses_common_parent() {
        let base = std::env::temp_dir();
        let items = vec![base.join("in"), base.join("other.txt")];
        let (cwd, rel) = plan_items(&items);
        assert_eq!(cwd, Some(base));
        assert_eq!(rel, vec!["in".to_string(), "other.txt".to_string()]);
    }

    #[test]
    fn plan_items_single_directory_keeps_its_name() {
        let base = std::env::temp_dir();
        let items = vec![base.join("in")];
        let (cwd, rel) = plan_items(&items);
        assert_eq!(cwd, Some(base));
        assert_eq!(rel, vec!["in".to_string()]);
    }

    #[test]
    fn preview_quotes_spaces() {
        let text = preview(
            Path::new("/usr/bin/arc"),
            &["a".into(), "/tmp/my out.arc".into()],
        );
        assert_eq!(text, "/usr/bin/arc a \"/tmp/my out.arc\"");
    }

    #[test]
    fn preview_hides_passwords() {
        let text = preview_redacted(
            Path::new("arc"),
            &[
                "a".into(),
                "-hp".into(),
                "s3 cr3t".into(),
                "-ppw".into(),
                "--".into(),
                "out.arc".into(),
            ],
        );
        assert!(text.contains("-hp ***"), "{text}");
        assert!(text.contains("-p***"), "{text}");
        assert!(!text.contains("s3"), "{text}");
        assert!(!text.contains("pw"), "{text}");
        assert!(text.contains("out.arc"), "{text}");
    }

    #[test]
    fn names_starting_with_dash_are_operands() {
        let mut opt = CompressOptions {
            extra: "--".into(),
            ..Default::default()
        };
        let args_with_extra_dd = opt.arc_args("-out.arc", &["-file.txt".into()]);
        assert_eq!(args_with_extra_dd.iter().filter(|a| *a == "--").count(), 1);

        opt = CompressOptions::default();
        let args = opt.arc_args("-out.arc", &["-file.txt".into()]);
        let dd = args.iter().position(|a| a == "--").unwrap();
        assert_eq!(
            &args[dd + 1..],
            &["-out.arc".to_string(), "-file.txt".to_string()]
        );
    }

    #[test]
    fn srep_flag_strips_prefixes_case_insensitively() {
        let mut opt = CompressOptions::default();
        opt.filters.srep = true;
        for (mode, raw, exp) in [
            ("m3f", "--srep:m5", "-srep:m3f:m5"),
            ("m3f", "-SREP:m5", "-srep:m3f:m5"),
            ("", "--srep=m3:l512", "-srep:m3:l512"),
            ("m3f", "--srep", "-srep:m3f"),
            ("", "srep=l256", "-srep:l256"),
        ] {
            opt.srep_mode = mode.into();
            opt.srep_opts = raw.into();
            assert_eq!(opt.srep_flag(), exp);
        }
    }
}
