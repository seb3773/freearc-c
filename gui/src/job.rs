//! Command building, binary discovery, progress parsing, and child-process streaming for arc/unarc.

use std::io::Read;
use std::path::{Path, PathBuf};
use std::process::{Child, Command, Stdio};
use std::sync::atomic::{AtomicBool, Ordering};
use std::sync::mpsc::{channel, Receiver, Sender};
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
    pub rep: bool,
    pub delta: bool,
    pub lzp: bool,
    pub mm: bool,
    pub tta: bool,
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
    pub password: String,
    pub encrypt_headers: bool,
    pub encryption_algo: String,
    pub sfx: bool,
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
            password: String::new(),
            encrypt_headers: false,
            encryption_algo: String::new(),
            sfx: false,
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
            }
            if self.sfx {
                let stub = self.sfx_stub.trim();
                if stub.is_empty() {
                    a.push("-sfx".into());
                } else {
                    a.push(format!("-sfx={stub}"));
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

        a.push(archive.to_string());
        a.extend(items.iter().cloned());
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
        if self.no_config {
            a.push("-cfg-".into());
        } else {
            attach(&mut a, "-cfg", self.config.trim());
        }
        a.push(archive.to_string());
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
        let mut a: Vec<String> = vec![if self.restore_paths { "x" } else { "e" }.to_string()];
        attach(&mut a, "-dp", self.dest.trim());
        attach(&mut a, "-w", self.workdir.trim());
        a.push(match self.overwrite {
            Overwrite::Always => "-o+",
            Overwrite::Never => "-o-",
        }
        .to_string());
        self.common(&mut a, true);
        a.push(archive.to_string());
        a
    }

    pub fn list_args(&self, archive: &str) -> Vec<String> {
        let cmd = if self.verbose_list { "v" } else { "l" };
        let mut a: Vec<String> = vec![cmd.into()];
        self.common(&mut a, true);
        a.push(archive.to_string());
        a
    }

    pub fn test_args(&self, archive: &str) -> Vec<String> {
        let mut a: Vec<String> = vec!["t".into()];
        self.common(&mut a, true);
        a.push(archive.to_string());
        a
    }

    pub fn pipe_args(&self, archive: &str) -> Vec<String> {
        let mut a: Vec<String> = vec!["p".into()];
        self.common(&mut a, false);
        a.push(archive.to_string());
        for pat in split_args(&self.pipe_filter) {
            a.push(pat);
        }
        a
    }
}

pub fn sfx_convert_args(archive_in: &str, sfx_out: &str, sfx_stub: &str) -> Vec<String> {
    let mut a = vec!["s".to_string()];
    let stub = sfx_stub.trim();
    if !stub.is_empty() {
        a.push(format!("-sfx={stub}"));
    }
    a.push(archive_in.trim().to_string());
    if !sfx_out.trim().is_empty() {
        a.push(sfx_out.trim().to_string());
    }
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

pub fn preview(program: &Path, args: &[String]) -> String {
    let mut out = quote(&program.to_string_lossy());
    for a in args {
        out.push(' ');
        out.push_str(&quote(a));
    }
    out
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
        .map(|p| p.parent().map(Path::to_path_buf).unwrap_or_else(|| p.clone()))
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

    let build_sub = if cfg!(windows) {
        "build/win64"
    } else if cfg!(target_arch = "aarch64") {
        "build/linux-arm64"
    } else if cfg!(target_arch = "riscv64") {
        "build/linux-riscv64"
    } else {
        "build/linux"
    };

    let mut roots: Vec<PathBuf> = Vec::new();
    if let Ok(exe) = std::env::current_exe()
        && let Some(dir) = exe.parent() {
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
        roots.push(PathBuf::from("/usr/local/bin"));
        roots.push(PathBuf::from("/usr/bin"));
    }

    for root in roots {
        let cand = root.join(&file);
        if cand.is_file() {
            return Some(cand.canonicalize().unwrap_or(cand));
        }
    }

    if let Some(paths) = std::env::var_os("PATH") {
        for dir in std::env::split_paths(&paths) {
            let cand = dir.join(&file);
            if cand.is_file() {
                return Some(cand);
            }
        }
    }
    None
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
}

impl ProgressState {
    pub fn reset(&mut self, total_bytes: u64, total_files: u64) {
        self.total_bytes = total_bytes;
        self.total_files = total_files;
        self.processed_bytes = 0;
        self.processed_files = 0;
        self.current_file.clear();
        self.started_at = Some(Instant::now());
    }

    pub fn fraction(&self) -> Option<f32> {
        if self.total_bytes > 0 {
            Some((self.processed_bytes as f64 / self.total_bytes as f64).clamp(0.0, 1.0) as f32)
        } else if self.total_files > 0 {
            Some((self.processed_files as f64 / self.total_files as f64).clamp(0.0, 1.0) as f32)
        } else {
            None
        }
    }

    pub fn throughput_bps(&self) -> Option<f64> {
        let elapsed = self.started_at?.elapsed().as_secs_f64();
        if elapsed > 0.25 && self.processed_bytes > 0 {
            Some(self.processed_bytes as f64 / elapsed)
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

    /// Parse a single stdout/stderr line from `arc` or `unarc`:
    /// - `Compressing <file> (<N> bytes)`
    /// - `Extracting <file> (<N> bytes)`
    /// - `Testing <file> (<N> bytes)`
    /// - `Skipping <file> (<N> bytes)`
    pub fn observe_line(&mut self, line: &str) {
        let trimmed = line.trim();
        for prefix in ["Compressing ", "Extracting ", "Testing ", "Skipping "] {
            if let Some(rest) = trimmed.strip_prefix(prefix) {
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
    }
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
    let files = parts[0].trim().strip_suffix(" files")?.trim().parse::<u64>().ok()?;
    let bytes = parts[1].trim().strip_suffix(" bytes")?.trim().parse::<u64>().ok()?;
    Some((bytes, files))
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
    args.push(archive.to_string());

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
    Done { code: i32, duration: Duration },
}

pub struct Job {
    pub rx: Receiver<Event>,
    pub finished: Arc<AtomicBool>,
    child: Arc<Mutex<Option<Child>>>,
}

impl Job {
    pub fn cancel(&self) {
        if let Ok(mut guard) = self.child.lock()
            && let Some(child) = guard.as_mut() {
                let _ = child.kill();
            }
    }
}

fn pump<R: Read + Send + 'static>(mut reader: R, tx: Sender<Event>) {
    thread::spawn(move || {
        let mut buf = [0u8; 8192];
        let mut acc = String::new();
        loop {
            match reader.read(&mut buf) {
                Ok(0) => break,
                Ok(n) => {
                    acc.push_str(&String::from_utf8_lossy(&buf[..n]));
                    while let Some(pos) = acc.find(['\n', '\r']) {
                        let line: String = acc.drain(..=pos).collect();
                        let line = line.trim_end_matches(['\n', '\r']).trim();
                        if !line.is_empty()
                            && tx.send(Event::Line(line.to_string())).is_err() {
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
    #[cfg(windows)]
    {
        use std::os::windows::process::CommandExt;
        const CREATE_NO_WINDOW: u32 = 0x0800_0000;
        cmd.creation_flags(CREATE_NO_WINDOW);
    }

    let mut child = cmd.spawn()?;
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
            vec!["a", "-m5", "-nobitexact", "-s", "/tmp/out.arc", "dir"]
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
        assert_eq!(opt.list_args("a.arc"), vec!["l", "a.arc"]);
        opt.verbose_list = true;
        assert_eq!(opt.list_args("a.arc"), vec!["v", "a.arc"]);
        assert_eq!(opt.test_args("a.arc"), vec!["t", "a.arc"]);
        opt.pipe_filter = "README.md".into();
        assert_eq!(opt.pipe_args("a.arc"), vec!["p", "a.arc", "README.md"]);
        assert_eq!(
            sfx_convert_args("a.arc", "a.run", ""),
            vec!["s", "a.arc", "a.run"]
        );
    }

    #[test]
    fn progress_parses_cli_lines_and_footer() {
        let mut prog = ProgressState::default();
        prog.reset(1000, 2);
        prog.observe_line("Compressing dir/a.txt (400 bytes)");
        assert_eq!(prog.processed_bytes, 400);
        assert_eq!(prog.processed_files, 1);
        assert_eq!(prog.current_file, "dir/a.txt");
        assert_eq!(prog.fraction(), Some(0.4));

        prog.observe_line("Extracting dir/b.txt (600 bytes)");
        assert_eq!(prog.processed_bytes, 1000);
        assert_eq!(prog.processed_files, 2);
        assert_eq!(prog.fraction(), Some(1.0));

        assert_eq!(
            parse_list_footer("42 files, 123456 bytes, 65432 compressed"),
            Some((123456, 42))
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
}
