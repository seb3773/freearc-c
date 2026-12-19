//! Cross-platform GUI for the FreeArc-c (`arc` / `unarc`) archiver.
#![cfg_attr(not(debug_assertions), windows_subsystem = "windows")]

mod cls;
mod ini;
mod job;
mod settings;

use cls::{
    BUNDLED_CLS_PLUGINS, ClsCategory, DiscoveredCls, apply_cls_method, cls_search_dirs,
    discover_cls_plugins,
};
use eframe::egui::{self, Align, Color32, Layout, RichText};
use ini::{
    ExtIoMode, ExtPreset, ExternalCompressorDraft, default_arc_ini_target,
    default_arc_ini_template, discover_arc_ini, run_print_config, upsert_external_compressor,
};
use job::{
    ArchiveAction, AutodetectMode, Codec, CompressOptions, Event, ExtractOptions, GroupsMode, Job,
    Level, Overwrite, PathMode, ProgressState, QuickProfile, RecurseMode, SfxTarget, SfxVariant,
    Solid, SortMode, delete_entry_args, effective_sfx_spec, find_binary, find_sfx_stub,
    find_sfx_stub_for, is_status_tick, parse_list_filename, plan_items, preview_redacted,
    probe_archive_totals, probe_binary_version, scan_input_totals, sfx_convert_args,
};
use settings::UserSettings;
use std::collections::{HashSet, VecDeque};
use std::path::{Path, PathBuf};
use std::sync::mpsc::{self, Receiver, Sender};
use std::time::Duration;

const ACCENT: Color32 = Color32::from_rgb(0x2d, 0x7d, 0xd2);
const OK_GREEN: Color32 = Color32::from_rgb(0x4c, 0xaf, 0x50);
const WARN_AMBER: Color32 = Color32::from_rgb(0xf0, 0xad, 0x4e);
const ERR_RED: Color32 = Color32::from_rgb(0xe5, 0x53, 0x53);
const MUTED: Color32 = Color32::from_rgb(0x9e, 0x9e, 0x9e);

fn main() -> eframe::Result<()> {
    let settings = UserSettings::load();
    let launch = Launch::from_env();
    let options = eframe::NativeOptions {
        viewport: egui::ViewportBuilder::default()
            .with_inner_size([settings.width, settings.height])
            .with_min_inner_size([740.0, 540.0])
            .with_title("FreeArc-c GUI"),
        ..Default::default()
    };
    eframe::run_native(
        "FreeArc-c",
        options,
        Box::new(move |cc| {
            if settings.dark {
                cc.egui_ctx.set_visuals(egui::Visuals::dark());
            } else {
                cc.egui_ctx.set_visuals(egui::Visuals::light());
            }
            Ok(Box::new(App::new(cc, &settings, launch)))
        }),
    )
}

#[derive(Clone, Copy, PartialEq, Eq)]
enum Mode {
    Compress,
    Extract,
}

#[derive(Clone, Copy, PartialEq, Eq)]
enum AdvancedTab {
    Options,
    Cls,
    ArcIni,
    Binaries,
}

#[derive(Clone, Copy, PartialEq, Eq)]
enum StatusKind {
    Idle,
    Running,
    Ok,
    Err,
}

enum LogKind {
    Info,
    Output,
    Error,
}

struct LogLine {
    text: String,
    kind: LogKind,
}

impl LogLine {
    fn color(&self, dark_mode: bool) -> Color32 {
        match self.kind {
            LogKind::Info => {
                if dark_mode {
                    ACCENT
                } else {
                    Color32::from_rgb(0x1b, 0x5e, 0xa8)
                }
            }
            LogKind::Output => {
                if dark_mode {
                    Color32::from_gray(205)
                } else {
                    Color32::from_gray(38)
                }
            }
            LogKind::Error => {
                if dark_mode {
                    ERR_RED
                } else {
                    Color32::from_rgb(0xc6, 0x28, 0x28)
                }
            }
        }
    }
}

struct JobSpec {
    program: PathBuf,
    args: Vec<String>,
    cwd: Option<PathBuf>,
    label: String,
    total_bytes: u64,
    total_files: u64,
    /// Stop preview jobs that dump binary or huge stdout into the log.
    cap_output: bool,
}

enum BgEvent {
    Totals {
        op: u64,
        bytes: u64,
        files: u64,
    },
    PrintConfig {
        op: u64,
        result: Result<String, String>,
    },
}

#[derive(Clone)]
enum Pending {
    Pipe,
    Delete(Vec<String>),
}

enum Launch {
    None,
    Extract(PathBuf),
    Compress(Vec<PathBuf>),
}

impl Launch {
    fn from_env() -> Self {
        classify_launch(&paths_from_args(std::env::args_os()))
    }
}

struct App {
    mode: Mode,

    // Compression
    items: Vec<PathBuf>,
    archive: String,
    archive_touched: bool,
    comp: CompressOptions,
    test_after: bool,

    // Extraction / Inspection
    archive_in: String,
    ext: ExtractOptions,
    dest_touched: bool,
    sfx_out: String,
    listing: Vec<String>,
    listing_filter: String,
    selected_entries: HashSet<String>,

    // Advanced & Modals
    show_advanced: bool,
    adv_tab: AdvancedTab,
    show_about: bool,
    arc_path: String,
    unarc_path: String,
    sfx_path: String,
    dark_theme: bool,
    arc_version: Option<String>,
    unarc_version: Option<String>,

    // arc.ini & External Compressor Editor
    ini_path: String,
    ini_content: String,
    ini_status: String,
    print_config_output: String,
    ext_draft: ExternalCompressorDraft,

    // CLS plugins catalog & discovery
    cls_cat: ClsCategory,
    cls_filter: String,
    cls_only_installed: bool,
    cls_discovered: Vec<DiscoveredCls>,
    cls_dirs: Vec<PathBuf>,

    // Runtime & Progress
    log: Vec<LogLine>,
    collect_listing: bool,
    job: Option<Job>,
    queue: VecDeque<JobSpec>,
    progress: ProgressState,
    status: String,
    status_kind: StatusKind,
    busy_label: Option<String>,
    bg_tx: Sender<BgEvent>,
    bg_rx: Receiver<BgEvent>,
    /// Bumped for each user operation so a late scan cannot update the next job.
    job_gen: u64,
    print_gen: u64,
    bg_inflight: u32,
    scanned_bytes: u64,
    scanned_files: u64,
    pending: Option<Pending>,
    cap_output: bool,
    output_bytes: usize,
    discard_output: bool,
    saved_on_close: bool,
}

impl App {
    fn new(cc: &eframe::CreationContext<'_>, settings: &UserSettings, launch: Launch) -> Self {
        cc.egui_ctx.all_styles_mut(|style| {
            style.spacing.item_spacing = egui::vec2(8.0, 6.0);
            style.spacing.button_padding = egui::vec2(9.0, 5.0);
        });
        let mut app = Self::new_headless();
        app.apply_settings(settings);
        app.apply_launch(launch);
        app.refresh_binary_versions();
        app.load_discovered_ini();
        app.refresh_cls_plugins();
        app
    }

    /// Same state as `new`, without an egui backend, saved settings, or subprocess probes.
    fn new_headless() -> Self {
        let arc_path = find_binary("arc")
            .map(|p| p.to_string_lossy().to_string())
            .unwrap_or_default();
        let unarc_path = find_binary("unarc")
            .map(|p| p.to_string_lossy().to_string())
            .unwrap_or_default();
        let sfx_path = find_sfx_stub()
            .map(|p| p.to_string_lossy().to_string())
            .unwrap_or_default();
        let (bg_tx, bg_rx) = mpsc::channel();

        let mut app = Self {
            mode: Mode::Compress,
            items: Vec::new(),
            archive: String::new(),
            archive_touched: false,
            comp: CompressOptions::default(),
            test_after: false,
            archive_in: String::new(),
            ext: ExtractOptions::default(),
            dest_touched: false,
            sfx_out: String::new(),
            listing: Vec::new(),
            listing_filter: String::new(),
            selected_entries: HashSet::new(),
            show_advanced: false,
            adv_tab: AdvancedTab::Options,
            show_about: false,
            arc_path,
            unarc_path,
            sfx_path,
            dark_theme: true,
            arc_version: None,
            unarc_version: None,
            ini_path: String::new(),
            ini_content: default_arc_ini_template(),
            ini_status: String::new(),
            print_config_output: String::new(),
            ext_draft: ExternalCompressorDraft::default(),
            cls_cat: ClsCategory::All,
            cls_filter: String::new(),
            cls_only_installed: false,
            cls_discovered: Vec::new(),
            cls_dirs: Vec::new(),
            log: Vec::new(),
            collect_listing: false,
            job: None,
            queue: VecDeque::new(),
            progress: ProgressState::default(),
            status: String::new(),
            status_kind: StatusKind::Idle,
            busy_label: None,
            bg_tx,
            bg_rx,
            job_gen: 0,
            print_gen: 0,
            bg_inflight: 0,
            scanned_bytes: 0,
            scanned_files: 0,
            pending: None,
            cap_output: false,
            output_bytes: 0,
            discard_output: false,
            saved_on_close: false,
        };
        app.info("Ready. Drop files or folders here, or use the buttons above.");
        app
    }

    fn apply_settings(&mut self, s: &UserSettings) {
        if !s.arc.is_empty() && Path::new(&s.arc).is_file() {
            self.arc_path = s.arc.clone();
        }
        if !s.unarc.is_empty() && Path::new(&s.unarc).is_file() {
            self.unarc_path = s.unarc.clone();
        }
        if !s.sfx.is_empty() && Path::new(&s.sfx).is_file() {
            self.sfx_path = s.sfx.clone();
        }
        self.dark_theme = s.dark;
        self.comp.nobitexact = s.nobitexact;
        self.comp.fast_decomp = s.fast_decomp;
    }

    fn apply_launch(&mut self, launch: Launch) {
        match launch {
            Launch::None => {}
            Launch::Extract(path) => {
                self.mode = Mode::Extract;
                let text = path.to_string_lossy().to_string();
                self.info(format!("Opened archive {text}"));
                self.set_archive_in(text);
            }
            Launch::Compress(paths) => {
                self.mode = Mode::Compress;
                for p in paths {
                    self.add_item(p);
                }
            }
        }
    }

    fn apply_theme(&self, ctx: &egui::Context) {
        if self.dark_theme {
            ctx.set_visuals(egui::Visuals::dark());
        } else {
            ctx.set_visuals(egui::Visuals::light());
        }
    }

    fn save_settings(&self, ctx: &egui::Context, with_size: bool) {
        let (width, height) = if with_size {
            ctx.input(|i| {
                i.viewport()
                    .inner_rect
                    .map(|r| (r.width(), r.height()))
                    .unwrap_or((920.0, 680.0))
            })
        } else {
            let current = UserSettings::load();
            (current.width, current.height)
        };
        let settings = UserSettings {
            arc: self.arc_path.clone(),
            unarc: self.unarc_path.clone(),
            sfx: self.sfx_path.clone(),
            dark: self.dark_theme,
            nobitexact: self.comp.nobitexact,
            fast_decomp: self.comp.fast_decomp,
            width,
            height,
        };
        let _ = settings.save();
    }

    fn effective_comp(&self) -> CompressOptions {
        let mut c = self.comp.clone();
        if c.sfx_stub.trim().is_empty()
            && c.sfx_variant == SfxVariant::Standard
            && c.sfx_target == SfxTarget::Host
            && !self.sfx_path.trim().is_empty()
        {
            c.sfx_stub = self.sfx_path.trim().to_string();
        }
        c
    }

    fn sfx_is_present(&self) -> bool {
        let custom = self.comp.sfx_stub.trim();
        if !custom.is_empty() {
            if Path::new(custom).is_file() {
                return true;
            }
            return self
                .arc_bin()
                .and_then(|arc| {
                    arc.parent().map(|d| {
                        d.join(custom).is_file()
                            || d.join("..").join("win64").join(custom).is_file()
                    })
                })
                .unwrap_or(false);
        }
        if self.comp.sfx_variant == SfxVariant::Standard
            && self.comp.sfx_target == SfxTarget::Host
            && !self.sfx_path.trim().is_empty()
            && Path::new(self.sfx_path.trim()).is_file()
        {
            return true;
        }
        find_sfx_stub_for(self.comp.sfx_variant, self.comp.sfx_target).is_some()
    }

    // -- logging ----------------------------------------------------------

    fn push(&mut self, kind: LogKind, text: impl Into<String>) {
        self.log.push(LogLine {
            text: text.into(),
            kind,
        });
        if self.log.len() > 3000 {
            self.log.drain(..500);
        }
    }

    fn info(&mut self, text: impl Into<String>) {
        self.push(LogKind::Info, text);
    }

    fn error(&mut self, text: impl Into<String>) {
        self.push(LogKind::Error, text);
        self.status_kind = StatusKind::Err;
        self.status = "Error".into();
    }

    // -- binaries ---------------------------------------------------------

    fn arc_bin(&self) -> Option<PathBuf> {
        let typed = self.arc_path.trim();
        if !typed.is_empty() {
            return Some(PathBuf::from(typed));
        }
        find_binary("arc")
    }

    fn unarc_bin(&self) -> Option<PathBuf> {
        let typed = self.unarc_path.trim();
        if !typed.is_empty() {
            return Some(PathBuf::from(typed));
        }
        find_binary("unarc")
    }

    fn refresh_binary_versions(&mut self) {
        self.arc_version = self.arc_bin().and_then(|p| probe_binary_version(&p));
        self.unarc_version = self.unarc_bin().and_then(|p| probe_binary_version(&p));
    }

    fn redetect_binaries(&mut self) {
        self.arc_path = find_binary("arc")
            .map(|p| p.to_string_lossy().to_string())
            .unwrap_or_default();
        self.unarc_path = find_binary("unarc")
            .map(|p| p.to_string_lossy().to_string())
            .unwrap_or_default();
        self.sfx_path = find_sfx_stub()
            .map(|p| p.to_string_lossy().to_string())
            .unwrap_or_default();
        self.refresh_binary_versions();
        self.refresh_cls_plugins();
    }

    fn refresh_cls_plugins(&mut self) {
        let arc_b = self.arc_bin();
        let ini_p = (!self.ini_path.trim().is_empty()).then(|| Path::new(self.ini_path.trim()));
        self.cls_dirs = cls_search_dirs(arc_b.as_deref(), ini_p);
        self.cls_discovered = discover_cls_plugins(arc_b.as_deref(), ini_p);
    }

    // -- arc.ini helpers --------------------------------------------------

    fn load_discovered_ini(&mut self) {
        let arc_b = self.arc_bin();
        if let Some(found) = discover_arc_ini(arc_b.as_deref(), &self.comp.config) {
            self.ini_path = found.to_string_lossy().to_string();
            match std::fs::read_to_string(&found) {
                Ok(text) => {
                    self.ini_content = text;
                    self.ini_status = format!("Loaded {}", found.display());
                }
                Err(e) => {
                    self.ini_status = format!("Read error: {e}");
                }
            }
        } else {
            let target = default_arc_ini_target(arc_b.as_deref(), &self.comp.config);
            self.ini_path = target.to_string_lossy().to_string();
            self.ini_status = "No existing arc.ini found (unsaved template)".into();
        }
    }

    fn save_ini(&mut self) {
        let path_str = self.ini_path.trim().to_string();
        let target = if path_str.is_empty() {
            default_arc_ini_target(self.arc_bin().as_deref(), &self.comp.config)
        } else {
            PathBuf::from(&path_str)
        };
        if let Some(parent) = target.parent()
            && !parent.as_os_str().is_empty()
        {
            let _ = std::fs::create_dir_all(parent);
        }
        match std::fs::write(&target, &self.ini_content) {
            Ok(()) => {
                self.ini_path = target.to_string_lossy().to_string();
                self.ini_status = format!("Saved to {}", target.display());
            }
            Err(e) => {
                self.ini_status = format!("Save failed: {e}");
            }
        }
    }

    // -- job runner -------------------------------------------------------

    fn run(&mut self, mut spec: JobSpec) {
        if !spec.program.is_file() {
            let name = spec.program.display().to_string();
            self.error(format!(
                "Binary not found: {name} — configure its path in Advanced -> Binaries."
            ));
            return;
        }
        if spec.total_bytes == 0 && self.scanned_bytes > 0 {
            spec.total_bytes = self.scanned_bytes;
            spec.total_files = self.scanned_files;
        }
        self.info(format!("$ {}", preview_redacted(&spec.program, &spec.args)));
        self.progress.reset(spec.total_bytes, spec.total_files);
        if spec.args.iter().any(|a| a == "-q") {
            self.progress.phase = "Quiet mode (-q)".into();
        } else {
            self.progress.phase = spec.label.clone();
        }
        self.cap_output = spec.cap_output;
        self.output_bytes = 0;
        self.discard_output = false;
        match job::spawn(&spec.program, &spec.args, spec.cwd.as_deref()) {
            Ok(job) => {
                self.job = Some(job);
                self.status = spec.label.clone();
                self.busy_label = Some(spec.label);
                self.status_kind = StatusKind::Running;
            }
            Err(e) => {
                self.error(format!("Failed to launch process: {e}"));
            }
        }
    }

    fn poll_background(&mut self, ctx: &egui::Context) {
        let mut any = false;
        while let Ok(ev) = self.bg_rx.try_recv() {
            any = true;
            self.bg_inflight = self.bg_inflight.saturating_sub(1);
            match ev {
                BgEvent::Totals { op, bytes, files } if op == self.job_gen => {
                    self.scanned_bytes = bytes;
                    self.scanned_files = files;
                    if self.job.is_some() && self.progress.total_bytes == 0 {
                        self.progress.total_bytes = bytes;
                        self.progress.total_files = files;
                    }
                }
                BgEvent::PrintConfig { op, result } if op == self.print_gen => {
                    self.print_config_output = match result {
                        Ok(out) => out,
                        Err(e) => format!("Error: {e}"),
                    };
                }
                _ => {}
            }
        }
        if any || self.bg_inflight > 0 {
            ctx.request_repaint_after(Duration::from_millis(150));
        }
    }

    fn spawn_bg(&mut self) -> Sender<BgEvent> {
        self.bg_inflight = self.bg_inflight.saturating_add(1);
        self.bg_tx.clone()
    }

    fn poll_job(&mut self, ctx: &egui::Context) {
        let (events, finished) = {
            let Some(job) = &self.job else { return };
            let mut events = Vec::new();
            while let Ok(ev) = job.rx.try_recv() {
                events.push(ev);
            }
            let finished = job.finished.load(std::sync::atomic::Ordering::SeqCst);
            (events, finished)
        };
        let mut done: Option<(i32, Duration)> = None;
        let mut stop_preview = false;

        for ev in events {
            match ev {
                Event::Tick(chunk) => self.progress.observe_tick(&chunk),
                Event::Line(line) => {
                    if self.discard_output {
                        continue;
                    }
                    if is_status_tick(&line) {
                        self.progress.observe_tick(&line);
                        continue;
                    }
                    self.progress.observe_line(&line);
                    if self.cap_output {
                        self.output_bytes = self.output_bytes.saturating_add(line.len());
                        let garbage =
                            line.chars().filter(|c| *c == '\u{FFFD}').take(5).count() >= 4;
                        if garbage || self.output_bytes > 256 * 1024 || line.len() > 8192 {
                            stop_preview = true;
                            continue;
                        }
                    }
                    if self.collect_listing {
                        self.listing.push(line.clone());
                    }
                    self.push(LogKind::Output, line);
                }
                Event::Done { code, duration } => done = Some((code, duration)),
            }
        }

        if stop_preview {
            self.discard_output = true;
            self.cap_output = false;
            self.queue.clear();
            if let Some(job) = &self.job {
                job.cancel();
            }
            self.info(
                "Preview stopped after 256 KiB (or binary data). Set a pipe filter or select one file.",
            );
        }

        if let Some((code, elapsed)) = done {
            self.job = None;
            self.cap_output = false;
            self.discard_output = false;
            let label = self.busy_label.take().unwrap_or_else(|| "Operation".into());
            if code == 0 {
                if self.progress.total_bytes > 0 {
                    self.progress.processed_bytes = self.progress.total_bytes;
                }
                self.status = format!("{label} — finished in {}", format_duration(elapsed));
                self.status_kind = StatusKind::Ok;
                if let Some(next) = self.queue.pop_front() {
                    self.run(next);
                }
            } else {
                self.status = format!("{label} — failed (exit code {code})");
                self.status_kind = StatusKind::Err;
                self.queue.clear();
            }
        } else if finished && !stop_preview {
            self.job = None;
        } else {
            ctx.request_repaint_after(Duration::from_millis(100));
        }
    }

    fn cancel(&mut self) {
        self.stop_active("Cancellation requested.");
        self.queue.clear();
    }

    fn stop_active(&mut self, message: &str) {
        if let Some(job) = &self.job {
            job.cancel();
        }
        self.cap_output = false;
        self.info(message);
    }

    // -- drag & drop ------------------------------------------------------

    fn handle_dropped(&mut self, ctx: &egui::Context) {
        let dropped: Vec<PathBuf> = ctx.input(|i| {
            i.raw
                .dropped_files
                .iter()
                .map(|f| f.path().to_path_buf())
                .collect()
        });
        if dropped.is_empty() {
            return;
        }
        match self.mode {
            Mode::Compress => {
                for p in dropped {
                    self.add_item(p);
                }
            }
            Mode::Extract => {
                for p in dropped {
                    if p.is_dir() {
                        self.ext.dest = p.to_string_lossy().to_string();
                        self.dest_touched = true;
                    } else {
                        self.set_archive_in(p.to_string_lossy().to_string());
                    }
                }
            }
        }
    }

    // -- path suggestions -------------------------------------------------

    fn add_item(&mut self, path: PathBuf) {
        if self.items.iter().any(|p| p == &path) {
            return;
        }
        self.items.push(path);
        self.refresh_archive_name();
    }

    fn refresh_archive_name(&mut self) {
        if self.archive_touched || self.items.is_empty() {
            return;
        }
        let first = &self.items[0];
        let parent = first.parent().map(Path::to_path_buf).unwrap_or_default();
        let ext = if self.comp.sfx {
            if self.comp.sfx_target.is_exe() {
                "exe"
            } else {
                "run"
            }
        } else {
            "arc"
        };
        let name = if self.items.len() == 1 {
            let stem = first
                .file_name()
                .map(|s| s.to_string_lossy().to_string())
                .unwrap_or_else(|| "archive".into());
            format!("{stem}.{ext}")
        } else {
            let dir = parent
                .file_name()
                .map(|s| s.to_string_lossy().to_string())
                .unwrap_or_else(|| "archive".into());
            format!("{dir}.{ext}")
        };
        self.archive = parent.join(name).to_string_lossy().to_string();
    }

    fn set_archive_in(&mut self, path: String) {
        self.archive_in = path;
        self.note_archive_in_edited();
    }

    /// Archive path changed. A destination the user already chose stays put.
    fn note_archive_in_edited(&mut self) {
        self.listing.clear();
        self.selected_entries.clear();
        self.listing_filter.clear();
        self.suggest_dest();
    }

    fn note_dest_edited(&mut self) {
        self.dest_touched = !self.ext.dest.trim().is_empty();
    }

    fn begin_operation(&mut self) {
        self.job_gen = self.job_gen.wrapping_add(1);
        self.scanned_bytes = 0;
        self.scanned_files = 0;
    }

    /// Suggest "<archive folder>/<archive name>" as extraction target.
    fn suggest_dest(&mut self) {
        if self.dest_touched {
            return;
        }
        let p = PathBuf::from(&self.archive_in);
        if let Some(parent) = p.parent() {
            if parent.as_os_str().is_empty() {
                return;
            }
            let stem = p
                .file_stem()
                .map(|s| s.to_string_lossy().to_string())
                .unwrap_or_else(|| "extracted".into());
            self.ext.dest = parent.join(stem).to_string_lossy().to_string();
        }
    }

    // -- actions ----------------------------------------------------------

    fn start_compress(&mut self) {
        let archive = self.archive.trim().to_string();
        if self.items.is_empty() && self.comp.action != ArchiveAction::Delete {
            self.error("No input files or folders selected.");
            return;
        }
        if archive.is_empty() {
            self.error("Specify the target archive path.");
            return;
        }
        let Some(program) = self.arc_bin() else {
            self.error("`arc` binary not found (see Advanced -> Binaries).");
            return;
        };

        let archive = absolutize(&archive);
        let (cwd, rel) = plan_items(&self.items);
        let comp = self.effective_comp();
        let args = comp.arc_args(&archive.to_string_lossy(), &rel);

        self.begin_operation();
        self.queue.clear();
        self.collect_listing = false;
        if self.comp.action != ArchiveAction::Delete {
            let items = self.items.clone();
            let tx = self.spawn_bg();
            let op = self.job_gen;
            std::thread::spawn(move || {
                let (bytes, files) = scan_input_totals(&items);
                let _ = tx.send(BgEvent::Totals { op, bytes, files });
            });
        }
        if self.test_after
            && self.comp.action != ArchiveAction::Delete
            && let Some(unarc) = self.unarc_bin()
        {
            self.queue.push_back(JobSpec {
                program: unarc,
                args: comp.test_args(&archive.to_string_lossy()),
                cwd: None,
                label: "Testing archive".into(),
                total_bytes: 0,
                total_files: 0,
                cap_output: false,
            });
        }

        let label = match self.comp.action {
            ArchiveAction::Add => "Creating archive",
            ArchiveAction::Update => "Updating archive",
            ArchiveAction::Freshen => "Freshening archive",
            ArchiveAction::Move => "Moving to archive",
            ArchiveAction::Delete => "Deleting from archive",
        };

        self.run(JobSpec {
            program,
            args,
            cwd,
            label: label.into(),
            total_bytes: 0,
            total_files: 0,
            cap_output: false,
        });
    }

    fn start_extract(&mut self, action: ExtractAction) {
        self.start_extract_files(action, Vec::new(), false);
    }

    fn start_extract_files(&mut self, action: ExtractAction, files: Vec<String>, confirmed: bool) {
        let archive = self.archive_in.trim().to_string();
        if archive.is_empty() {
            self.error("Select an archive first.");
            return;
        }
        let unfiltered = files.is_empty() && self.ext.pipe_filter.trim().is_empty();
        if action == ExtractAction::Pipe && unfiltered && !confirmed {
            self.pending = Some(Pending::Pipe);
            return;
        }
        let Some(program) = self.unarc_bin() else {
            self.error("`unarc` binary not found (see Advanced -> Binaries).");
            return;
        };
        let archive = absolutize(&archive).to_string_lossy().to_string();
        let mut opts = self.ext.clone();
        opts.dest = if opts.dest.trim().is_empty() {
            String::new()
        } else {
            absolutize(&opts.dest).to_string_lossy().to_string()
        };

        self.begin_operation();
        if matches!(action, ExtractAction::Extract | ExtractAction::Test) {
            let tx = self.spawn_bg();
            let op = self.job_gen;
            let bin = program.clone();
            let arc = archive.clone();
            let password = opts.password.clone();
            let config = opts.config.clone();
            let noarcext = opts.noarcext;
            let no_config = opts.no_config;
            std::thread::spawn(move || {
                let (bytes, files) =
                    probe_archive_totals(&bin, &arc, &password, noarcext, &config, no_config);
                let _ = tx.send(BgEvent::Totals { op, bytes, files });
            });
        }

        let (args, label, collect) = match action {
            ExtractAction::Extract => (
                opts.extract_args_files(&archive, &files),
                "Extracting archive",
                false,
            ),
            ExtractAction::Test => (opts.test_args(&archive), "Testing archive", false),
            ExtractAction::List => (opts.list_args(&archive), "Listing contents", true),
            ExtractAction::Pipe => {
                let args = if files.is_empty() {
                    opts.pipe_args(&archive)
                } else {
                    opts.pipe_args_files(&archive, &files)
                };
                (args, "Previewing stdout (p)", false)
            }
        };

        self.queue.clear();
        if collect {
            self.listing.clear();
            self.selected_entries.clear();
        }
        self.collect_listing = collect;
        self.run(JobSpec {
            program,
            args,
            cwd: None,
            label: label.into(),
            total_bytes: 0,
            total_files: 0,
            cap_output: action == ExtractAction::Pipe,
        });
    }

    fn start_delete_entries(&mut self, names: Vec<String>) {
        if names.is_empty() {
            return;
        }
        let archive = self.archive_in.trim().to_string();
        if archive.is_empty() {
            self.error("Select an archive first.");
            return;
        }
        let Some(program) = self.arc_bin() else {
            self.error("`arc` binary not found (see Advanced -> Binaries).");
            return;
        };
        let archive = absolutize(&archive).to_string_lossy().to_string();
        let args = delete_entry_args(&self.ext, &archive, &names);
        self.begin_operation();
        self.queue.clear();
        self.collect_listing = false;
        self.listing.clear();
        self.selected_entries.clear();
        self.run(JobSpec {
            program,
            args,
            cwd: None,
            label: "Deleting from archive".into(),
            total_bytes: 0,
            total_files: 0,
            cap_output: false,
        });
    }

    fn start_sfx_convert(&mut self) {
        let archive = self.archive_in.trim().to_string();
        if archive.is_empty() {
            self.error("Select a source .arc archive first.");
            return;
        }
        let Some(program) = self.arc_bin() else {
            self.error("`arc` binary not found (see Advanced -> Binaries).");
            return;
        };
        let archive = absolutize(&archive).to_string_lossy().to_string();
        let out = if self.sfx_out.trim().is_empty() {
            String::new()
        } else {
            absolutize(self.sfx_out.trim())
                .to_string_lossy()
                .to_string()
        };
        let args = sfx_convert_args(
            &archive,
            &out,
            self.comp.sfx_variant,
            self.comp.sfx_target,
            &self.comp.sfx_stub,
        );
        self.begin_operation();
        self.queue.clear();
        self.collect_listing = false;
        self.run(JobSpec {
            program,
            args,
            cwd: None,
            label: "Converting to SFX".into(),
            total_bytes: 0,
            total_files: 0,
            cap_output: false,
        });
    }

    fn selected_names(&self) -> Vec<String> {
        let mut names: Vec<String> = self.selected_entries.iter().cloned().collect();
        names.sort();
        names
    }

    fn open_folder(&mut self, path: &str) {
        let raw = path.trim();
        if raw.is_empty() {
            self.error("Nothing to open yet.");
            return;
        }
        let pb = PathBuf::from(raw);
        let dir = if pb.is_dir() {
            pb
        } else {
            pb.parent()
                .map(Path::to_path_buf)
                .filter(|p| !p.as_os_str().is_empty())
                .unwrap_or(pb)
        };
        let result = open_in_file_manager(&dir);
        if let Err(e) = result {
            self.error(format!("Could not open folder: {e}"));
        }
    }

    // -- UI: top bar ------------------------------------------------------

    fn top_bar(&mut self, ui: &mut egui::Ui) {
        egui::Panel::top("top_bar").show(ui, |ui| {
            ui.add_space(3.0);
            ui.horizontal(|ui| {
                ui.label(RichText::new("FreeArc-c GUI").size(19.0).strong());
                ui.add_space(14.0);

                if ui
                    .selectable_label(
                        self.mode == Mode::Compress,
                        RichText::new("  Compress  ").size(15.0),
                    )
                    .clicked()
                {
                    self.mode = Mode::Compress;
                }
                if ui
                    .selectable_label(
                        self.mode == Mode::Extract,
                        RichText::new("  Extract  ").size(15.0),
                    )
                    .clicked()
                {
                    self.mode = Mode::Extract;
                }

                ui.with_layout(Layout::right_to_left(Align::Center), |ui| {
                    if ui
                        .button(" ? ")
                        .on_hover_text("About FreeArc-c GUI")
                        .clicked()
                    {
                        self.refresh_binary_versions();
                        self.show_about = true;
                    }
                    let theme = if self.dark_theme { "Dark" } else { "Light" };
                    if ui
                        .button(theme)
                        .on_hover_text("Toggle light / dark theme")
                        .clicked()
                    {
                        self.dark_theme = !self.dark_theme;
                        self.apply_theme(ui.ctx());
                        self.save_settings(ui.ctx(), false);
                    }

                    if ui.button("Advanced").clicked() {
                        self.show_advanced = true;
                    }

                    ui.add_space(6.0);

                    // Top-right stacked LEDs: MaxRatio (-nobitexact) & Fast Decompression (-mNx)
                    ui.vertical(|ui| {
                        ui.spacing_mut().item_spacing.y = 2.0;

                        let max_color = if self.comp.nobitexact {
                            OK_GREEN
                        } else {
                            MUTED
                        };
                        let max_tip = if self.comp.nobitexact {
                            "MaxRatio (-nobitexact) is ON: higher compression ratio and multi-core 4x4 speed, compatible with legacy unarc.exe 0.67 (note: non-LAA 32-bit unarc.dll hosts are limited to 2 GiB VA and may fail on -nobitexact -m7..-m9; prefer modern 64-bit unarc.dll or -m5/-m6 there). Click to switch to Bit-Exact."
                        } else {
                            "MaxRatio (-nobitexact) is OFF: legacy FreeArc 0.67 byte-for-byte Bit-Exact parity mode (also compatible with 32-bit unarc.dll up to -m8; -m9 uses un-clamped rep:2040m which requires unarc.exe, LAA, or 64-bit unarc.dll). Click to enable -nobitexact."
                        };
                        if led_toggle(ui, "MaxRatio", max_color, max_tip).clicked() {
                            self.comp.nobitexact = !self.comp.nobitexact;
                            self.save_settings(ui.ctx(), false);
                        }

                        let fast_color = if self.comp.fast_decomp {
                            WARN_AMBER
                        } else {
                            MUTED
                        };
                        let fast_tip = if self.comp.fast_decomp {
                            "Fast Decompression (-m1x..-m9x) is ON: emphasizes faster unpacking by reducing heavy preprocessors (slight ratio trade-off). Click to disable."
                        } else {
                            "Fast Decompression (-m1x..-m9x) is OFF: standard compression/decompression balance. Click to enable."
                        };
                        if led_toggle(ui, "Fast Decompression", fast_color, fast_tip).clicked() {
                            self.comp.fast_decomp = !self.comp.fast_decomp;
                            self.save_settings(ui.ctx(), false);
                        }
                    });
                });
            });
            ui.add_space(3.0);
        });
    }

    // -- UI: compression --------------------------------------------------

    fn ui_compress(&mut self, ui: &mut egui::Ui, hovering_files: bool) {
        ui.horizontal(|ui| {
            ui.heading("Create or Update Archive");
            ui.with_layout(Layout::right_to_left(Align::Center), |ui| {
                let active = self.comp.active_profile();
                for (prof, label, tip) in [
                    (
                        QuickProfile::MaxRatio,
                        "Max Ratio",
                        "Maximum compression (-mx)",
                    ),
                    (
                        QuickProfile::Balanced,
                        "Balanced",
                        "Recommended sweet spot (-m5)",
                    ),
                    (QuickProfile::Fast, "Fast", "Fast everyday backup (-m2)"),
                ] {
                    let is_active = active == Some(prof);
                    let mut btn =
                        egui::Button::new(RichText::new(label).small().color(if is_active {
                            Color32::WHITE
                        } else {
                            ui.visuals().text_color()
                        }));
                    if is_active {
                        btn = btn.fill(ACCENT);
                    }
                    if ui.add(btn).on_hover_text(tip).clicked() {
                        self.comp.apply_profile(prof);
                    }
                }
                ui.label(RichText::new("Profiles:").small().color(MUTED));
            });
        });
        ui.add_space(2.0);

        let mut add_files = false;
        let mut add_dir = false;

        drop_zone(
            ui,
            hovering_files,
            "Items to Archive",
            "Drag and drop files or folders here",
            |ui| {
                add_files = ui.button("Add Files…").clicked();
                add_dir = ui.button("Add Folder…").clicked();
                if !self.items.is_empty() && ui.button("Clear All").clicked() {
                    self.items.clear();
                    if !self.archive_touched {
                        self.archive.clear();
                    }
                }
            },
        );

        if add_files && let Some(paths) = rfd::FileDialog::new().pick_files() {
            for p in paths {
                self.add_item(p);
            }
        }
        if add_dir && let Some(dir) = rfd::FileDialog::new().pick_folder() {
            self.add_item(dir);
        }

        if !self.items.is_empty() {
            ui.add_space(4.0);
            let mut remove = None;
            egui::ScrollArea::vertical()
                .max_height(110.0)
                .auto_shrink([false, true])
                .show(ui, |ui| {
                    for (idx, path) in self.items.iter().enumerate() {
                        ui.horizontal(|ui| {
                            if ui.small_button("x").on_hover_text("Remove").clicked() {
                                remove = Some(idx);
                            }
                            let tag = if path.is_dir() { "[DIR]" } else { "[FILE]" };
                            ui.label(RichText::new(tag).small().color(MUTED));
                            ui.add(egui::Label::new(path.display().to_string()).selectable(true));
                        });
                    }
                });
            if let Some(idx) = remove {
                self.items.remove(idx);
                self.refresh_archive_name();
            }
            ui.label(
                RichText::new(format!("{} item(s) selected", self.items.len()))
                    .small()
                    .color(MUTED),
            );
        }

        ui.add_space(6.0);

        // Destination
        ui.horizontal(|ui| {
            ui.label("Archive:");
            let width = (ui.available_width() - 220.0).max(120.0);
            let resp = ui.add(
                egui::TextEdit::singleline(&mut self.archive)
                    .hint_text("/path/to/archive.arc")
                    .desired_width(width),
            );
            if resp.changed() {
                self.archive_touched = !self.archive.trim().is_empty();
            }
            if ui.button("Browse…").clicked() {
                let mut dialog =
                    rfd::FileDialog::new().add_filter("FreeArc Archive", &["arc", "run", "exe"]);
                if let Some(parent) = Path::new(&self.archive).parent()
                    && parent.is_dir()
                {
                    dialog = dialog.set_directory(parent);
                }
                if let Some(name) = Path::new(&self.archive).file_name() {
                    dialog = dialog.set_file_name(name.to_string_lossy().to_string());
                }
                if let Some(path) = dialog.save_file() {
                    self.archive = path.to_string_lossy().to_string();
                    self.archive_touched = true;
                }
            }
            if ui
                .button("Open folder")
                .on_hover_text("Open the archive's folder")
                .clicked()
            {
                let archive = self.archive.clone();
                self.open_folder(&archive);
            }
        });
        ui.horizontal(|ui| {
            let changed = ui
                .checkbox(&mut self.comp.sfx, "Self-extracting executable (-sfx)")
                .on_hover_text("Embeds an SFX stub (Standard, Mini, GUI, or Installer)")
                .changed();
            if changed && !self.archive_touched {
                self.refresh_archive_name();
            }
            ui.label(
                RichText::new("(.run on Linux, .exe on Windows)")
                    .small()
                    .color(MUTED),
            );
        });
        if self.comp.sfx {
            self.ui_sfx_selector(ui, "comp_sfx", true);
        }

        ui.add_space(6.0);

        // Common options
        egui::Frame::new()
            .fill(ui.visuals().faint_bg_color)
            .inner_margin(10)
            .corner_radius(6)
            .show(ui, |ui| {
                ui.set_width(ui.available_width());
                egui::Grid::new("common_opts")
                    .num_columns(2)
                    .spacing([12.0, 6.0])
                    .show(ui, |ui| {
                        ui.label("Action");
                        egui::ComboBox::from_id_salt("arc_action")
                            .selected_text(self.comp.action.label())
                            .width(280.0)
                            .show_ui(ui, |ui| {
                                for act in ArchiveAction::ALL {
                                    ui.selectable_value(&mut self.comp.action, act, act.label());
                                }
                            });
                        ui.end_row();

                        ui.label("Compression level");
                        egui::ComboBox::from_id_salt("level")
                            .selected_text(self.comp.level.label())
                            .width(280.0)
                            .show_ui(ui, |ui| {
                                for level in Level::ALL {
                                    ui.selectable_value(&mut self.comp.level, level, level.label());
                                }
                            });
                        ui.end_row();

                        ui.label("Algorithm");
                        egui::ComboBox::from_id_salt("codec")
                            .selected_text(self.comp.codec.label())
                            .width(280.0)
                            .show_ui(ui, |ui| {
                                for codec in Codec::ALL {
                                    ui.selectable_value(&mut self.comp.codec, codec, codec.label());
                                }
                            });
                        ui.end_row();

                        ui.label("Threads (-mt)");
                        ui.horizontal(|ui| {
                            ui.add(
                                egui::TextEdit::singleline(&mut self.comp.threads)
                                    .hint_text("auto")
                                    .desired_width(70.0),
                            );
                            ui.label(RichText::new("blank = all CPU cores").small().color(MUTED));
                        });
                        ui.end_row();

                        ui.label("Password");
                        ui.horizontal(|ui| {
                            ui.add(
                                egui::TextEdit::singleline(&mut self.comp.password)
                                    .password(true)
                                    .hint_text("none")
                                    .desired_width(180.0),
                            );
                            ui.checkbox(
                                &mut self.comp.encrypt_headers,
                                "encrypt headers & filenames (-hp)",
                            );
                        });
                        ui.end_row();
                    });
            });

        // Inline warnings for option interactions
        let mut warnings: Vec<&str> = Vec::new();
        if !self.comp.method_expr.trim().is_empty() {
            warnings.push("Custom -m expression in Advanced overrides Level & Algorithm.");
        } else if self.comp.codec != Codec::Auto {
            warnings.push("Level is ignored because a specific Algorithm is selected.");
        }
        if !self.comp.nobitexact
            && (!self.comp.lzma_mc.trim().is_empty() || !self.comp.lzma_fb.trim().is_empty())
        {
            warnings.push("-mc / -fb require -nobitexact (MaxRatio) and will be omitted.");
        }
        if !self.comp.encryption_algo.trim().is_empty() && self.comp.password.is_empty() {
            warnings.push("Cipher (-ae) has no effect without a password.");
        }
        if self.comp.solid == Solid::Continuous {
            warnings.push("--solid forces continuous single-stream mode and disables 4x4 multi-core chunking.");
        }
        if self.comp.filters.srep || self.comp.method_expr.to_ascii_lowercase().contains("srep") {
            warnings.push("Built-in SREP (-srep): packed & unpacked natively by FreeArc-c; legacy 0.67 unarc/unarc.dll require an external srep binary.");
        }
        for w in warnings {
            ui.label(RichText::new(format!("[!] {w}")).small().color(WARN_AMBER));
        }

        ui.add_space(4.0);

        ui.horizontal(|ui| {
            ui.checkbox(
                &mut self.test_after,
                "Verify archive integrity after creation",
            );
        });

        ui.add_space(4.0);

        ui.with_layout(Layout::right_to_left(Align::Center), |ui| {
            let enabled = (!self.items.is_empty() || self.comp.action == ArchiveAction::Delete)
                && !self.archive.trim().is_empty()
                && self.job.is_none();
            let fill = if enabled {
                ACCENT
            } else {
                ui.visuals().widgets.noninteractive.bg_fill
            };
            let btn_label = match self.comp.action {
                ArchiveAction::Add => "  Create Archive  ",
                ArchiveAction::Update => "  Update Archive  ",
                ArchiveAction::Freshen => "  Freshen Archive  ",
                ArchiveAction::Move => "  Move to Archive  ",
                ArchiveAction::Delete => "  Delete from Archive  ",
            };
            let button = egui::Button::new(
                RichText::new(btn_label)
                    .size(15.0)
                    .strong()
                    .color(Color32::WHITE),
            )
            .fill(fill)
            .min_size(egui::vec2(190.0, 34.0));
            if ui.add_enabled(enabled, button).clicked() {
                self.start_compress();
            }
            status_label(ui, self.status_kind, &self.status, self.job.is_some());
        });
    }

    // -- UI: extraction ---------------------------------------------------

    fn ui_extract(&mut self, ui: &mut egui::Ui, hovering_files: bool) {
        ui.heading("Extract, Inspect or Convert Archive");
        ui.add_space(2.0);

        let mut browse = false;
        drop_zone(
            ui,
            hovering_files,
            "FreeArc Archive",
            "Drag and drop a .arc archive (or .run / .exe self-extractor)",
            |ui| {
                browse = ui.button("Browse…").clicked();
            },
        );
        if browse
            && let Some(path) = rfd::FileDialog::new()
                .add_filter("FreeArc Archive", &["arc", "run", "exe"])
                .add_filter("All Files", &["*"])
                .pick_file()
        {
            self.set_archive_in(path.to_string_lossy().to_string());
        }

        ui.horizontal(|ui| {
            ui.label("Archive:");
            let width = (ui.available_width() - 130.0).max(140.0);
            let resp = ui.add(
                egui::TextEdit::singleline(&mut self.archive_in)
                    .hint_text("/path/to/archive.arc")
                    .desired_width(width),
            );
            if resp.changed() {
                self.note_archive_in_edited();
            }
            if ui
                .button("Open folder")
                .on_hover_text("Open the archive's folder")
                .clicked()
            {
                let path = self.archive_in.clone();
                self.open_folder(&path);
            }
        });

        ui.horizontal(|ui| {
            ui.label("Destination:");
            let width = (ui.available_width() - 250.0).max(120.0);
            let dest_resp = ui.add(
                egui::TextEdit::singleline(&mut self.ext.dest)
                    .hint_text("extraction directory")
                    .desired_width(width),
            );
            if dest_resp.changed() {
                self.note_dest_edited();
            }
            if ui.button("Browse…").clicked()
                && let Some(dir) = rfd::FileDialog::new().pick_folder()
            {
                self.ext.dest = dir.to_string_lossy().to_string();
                self.dest_touched = true;
            }
            if ui
                .button("Open folder")
                .on_hover_text("Open the destination folder")
                .clicked()
            {
                let dest = self.ext.dest.clone();
                self.open_folder(&dest);
            }
        });

        ui.add_space(6.0);

        egui::Frame::new()
            .fill(ui.visuals().faint_bg_color)
            .inner_margin(10)
            .corner_radius(6)
            .show(ui, |ui| {
                ui.set_width(ui.available_width());
                egui::Grid::new("extract_opts")
                    .num_columns(2)
                    .spacing([12.0, 6.0])
                    .show(ui, |ui| {
                        ui.label("Paths");
                        ui.horizontal(|ui| {
                            ui.checkbox(&mut self.ext.restore_paths, "Restore directory tree");
                            if self.ext.restore_paths {
                                ui.label(RichText::new("(command x)").small().color(MUTED));
                            } else {
                                ui.label(RichText::new("(command e — flat)").small().color(MUTED));
                            }
                        });
                        ui.end_row();

                        ui.label("Existing files");
                        ui.horizontal(|ui| {
                            let mut overwrite = self.ext.overwrite == Overwrite::Always;
                            if ui.checkbox(&mut overwrite, "Overwrite existing").changed() {
                                self.ext.overwrite = if overwrite {
                                    Overwrite::Always
                                } else {
                                    Overwrite::Never
                                };
                            }
                            ui.label(
                                RichText::new(if overwrite { "(-o+)" } else { "(-o- skip)" })
                                    .small()
                                    .color(MUTED),
                            );
                        });
                        ui.end_row();

                        ui.label("Password");
                        ui.add(
                            egui::TextEdit::singleline(&mut self.ext.password)
                                .password(true)
                                .hint_text("if encrypted")
                                .desired_width(220.0),
                        );
                        ui.end_row();

                        ui.label("Threads / RAM");
                        ui.horizontal(|ui| {
                            ui.label("Threads (-mt):");
                            ui.add(
                                egui::TextEdit::singleline(&mut self.ext.threads)
                                    .hint_text("auto")
                                    .desired_width(60.0),
                            );
                            ui.add_space(8.0);
                            ui.label("Max RAM (-ld):");
                            ui.add(
                                egui::TextEdit::singleline(&mut self.ext.decomp_mem)
                                    .hint_text("e.g. 512m")
                                    .desired_width(80.0),
                            );
                        });
                        ui.end_row();

                        ui.label("Inspect / Pipe");
                        ui.horizontal(|ui| {
                            ui.checkbox(&mut self.ext.verbose_list, "Verbose list (v)");
                            ui.add_space(8.0);
                            ui.label("Pipe filter (p):");
                            ui.add(
                                egui::TextEdit::singleline(&mut self.ext.pipe_filter)
                                    .hint_text("e.g. README.md")
                                    .desired_width(140.0),
                            );
                        });
                        ui.end_row();

                        ui.label("Integrity check");
                        ui.checkbox(
                            &mut self.ext.verify_checksum,
                            "Verify .sha256 / .md5 sidecar before extract/test (--verify-checksum)",
                        );
                        ui.end_row();
                    });
            });

        ui.add_space(8.0);

        ui.horizontal(|ui| {
            let enabled = !self.archive_in.trim().is_empty() && self.job.is_none();
            let fill = if enabled {
                ACCENT
            } else {
                ui.visuals().widgets.noninteractive.bg_fill
            };
            let button = egui::Button::new(
                RichText::new("  Extract  ")
                    .size(15.0)
                    .strong()
                    .color(Color32::WHITE),
            )
            .fill(fill)
            .min_size(egui::vec2(130.0, 34.0));
            if ui.add_enabled(enabled, button).clicked() {
                self.start_extract(ExtractAction::Extract);
            }
            if ui
                .add_enabled(enabled, egui::Button::new("Test Integrity (t)"))
                .clicked()
            {
                self.start_extract(ExtractAction::Test);
            }
            if ui
                .add_enabled(enabled, egui::Button::new("List Contents (l/v)"))
                .clicked()
            {
                self.start_extract(ExtractAction::List);
            }
            if ui
                .add_enabled(enabled, egui::Button::new("Preview to Log (p)"))
                .on_hover_text("Decompresses matching file(s) to stdout and displays in the log")
                .clicked()
            {
                self.start_extract(ExtractAction::Pipe);
            }
            status_label(ui, self.status_kind, &self.status, self.job.is_some());
        });

        ui.add_space(6.0);
        egui::CollapsingHeader::new("Convert Existing Archive to SFX (arc s)")
            .default_open(false)
            .show(ui, |ui| {
                self.ui_sfx_selector(ui, "ext_sfx", false);
                ui.add_space(4.0);
                ui.horizontal(|ui| {
                    ui.label("Output SFX:");
                    ui.add(
                        egui::TextEdit::singleline(&mut self.sfx_out)
                            .hint_text("optional (defaults to <archive>.sfx / .exe)")
                            .desired_width(260.0),
                    );
                    let enabled = !self.archive_in.trim().is_empty() && self.job.is_none();
                    if ui
                        .add_enabled(enabled, egui::Button::new("Convert to SFX"))
                        .clicked()
                    {
                        self.start_sfx_convert();
                    }
                });
            });

        if !self.listing.is_empty() {
            ui.add_space(6.0);
            let shown = self.listing.len();
            egui::CollapsingHeader::new(format!("Archive Contents ({shown} lines)"))
                .default_open(true)
                .show(ui, |ui| {
                    ui.horizontal(|ui| {
                        ui.label("Filter:");
                        ui.add(
                            egui::TextEdit::singleline(&mut self.listing_filter)
                                .hint_text("substring")
                                .desired_width(180.0),
                        );
                        if ui
                            .button("All")
                            .on_hover_text("Select visible files")
                            .clicked()
                        {
                            let filter = self.listing_filter.to_lowercase();
                            for line in &self.listing {
                                if !filter.is_empty() && !line.to_lowercase().contains(&filter) {
                                    continue;
                                }
                                if let Some(name) = parse_list_filename(line) {
                                    self.selected_entries.insert(name);
                                }
                            }
                        }
                        if ui.button("None").clicked() {
                            self.selected_entries.clear();
                        }
                    });
                    let filter = self.listing_filter.to_lowercase();
                    let rows: Vec<(String, Option<String>)> = self
                        .listing
                        .iter()
                        .filter(|line| filter.is_empty() || line.to_lowercase().contains(&filter))
                        .map(|line| (line.clone(), parse_list_filename(line)))
                        .collect();
                    egui::ScrollArea::vertical()
                        .max_height(180.0)
                        .auto_shrink([false, true])
                        .show(ui, |ui| {
                            let mut toggles: Vec<(String, bool)> = Vec::new();
                            for (line, name) in &rows {
                                ui.horizontal(|ui| {
                                    if let Some(name) = name {
                                        let mut on = self.selected_entries.contains(name);
                                        if ui.checkbox(&mut on, "").changed() {
                                            toggles.push((name.clone(), on));
                                        }
                                    }
                                    selectable_mono(ui, line);
                                });
                            }
                            for (name, on) in toggles {
                                if on {
                                    self.selected_entries.insert(name);
                                } else {
                                    self.selected_entries.remove(&name);
                                }
                            }
                        });
                    let n = self.selected_entries.len();
                    if n > 0 {
                        ui.horizontal(|ui| {
                            let idle = self.job.is_none();
                            if ui
                                .add_enabled(idle, egui::Button::new(format!("Extract {n}")))
                                .clicked()
                            {
                                let names = self.selected_names();
                                self.start_extract_files(ExtractAction::Extract, names, true);
                            }
                            if ui
                                .add_enabled(idle, egui::Button::new("Preview"))
                                .on_hover_text("unarc p of the selected names, capped at 256 KiB")
                                .clicked()
                            {
                                let names = self.selected_names();
                                self.start_extract_files(ExtractAction::Pipe, names, true);
                            }
                            if ui
                                .add_enabled(idle, egui::Button::new("Delete"))
                                .on_hover_text("arc d — remove the selected names from the archive")
                                .clicked()
                            {
                                self.pending = Some(Pending::Delete(self.selected_names()));
                            }
                        });
                    }
                });
        }
    }

    // -- UI: log & progress panel -----------------------------------------

    fn log_panel(&mut self, ui: &mut egui::Ui) {
        egui::Panel::bottom("log_panel")
            .resizable(true)
            .default_size(200.0)
            .min_size(90.0)
            .show(ui, |ui| {
                // Live Progress Bar
                if self.job.is_some() || self.progress.processed_files > 0 {
                    ui.add_space(2.0);
                    let frac = self.progress.fraction().unwrap_or(0.0);
                    let mut bar = egui::ProgressBar::new(frac).show_percentage();
                    if self.job.is_some() && self.progress.fraction().is_none() {
                        bar = bar.animate(true);
                    }
                    let mut details = Vec::new();
                    if !self.progress.phase.is_empty() {
                        details.push(self.progress.phase.clone());
                    }
                    if self.progress.total_bytes > 0 {
                        details.push(format!(
                            "{} / {}",
                            format_bytes(self.progress.processed_bytes),
                            format_bytes(self.progress.total_bytes)
                        ));
                    } else if self.progress.processed_bytes > 0 {
                        details.push(format_bytes(self.progress.processed_bytes));
                    }
                    if let Some(bps) = self.progress.throughput_bps() {
                        details.push(format!("{}/s", format_bytes(bps as u64)));
                    }
                    if let Some(started) = self.progress.started_at {
                        details.push(format!("Elapsed {}", format_duration(started.elapsed())));
                    }
                    if let Some(eta) = self.progress.eta()
                        && self.job.is_some()
                    {
                        details.push(format!("ETA {}", format_duration(eta)));
                    }
                    if !self.progress.current_file.is_empty() {
                        details.push(self.progress.current_file.clone());
                    }
                    if !details.is_empty() {
                        bar = bar.text(details.join("  •  "));
                    }
                    ui.add(bar);
                }

                ui.horizontal(|ui| {
                    ui.label(RichText::new("Log").strong());
                    if self.job.is_some() {
                        ui.spinner();
                    }
                    ui.with_layout(Layout::right_to_left(Align::Center), |ui| {
                        if ui.button("Clear").clicked() {
                            self.log.clear();
                        }
                        if ui.button("Copy").on_hover_text("Copy the log").clicked() {
                            let text = self
                                .log
                                .iter()
                                .map(|l| l.text.as_str())
                                .collect::<Vec<_>>()
                                .join("\n");
                            ui.ctx().copy_text(text);
                        }
                        if ui
                            .add_enabled(self.job.is_some(), egui::Button::new("Cancel"))
                            .clicked()
                        {
                            self.cancel();
                        }
                    });
                });
                ui.separator();
                egui::ScrollArea::vertical()
                    .stick_to_bottom(true)
                    .auto_shrink([false, false])
                    .show(ui, |ui| {
                        let dark_mode = ui.visuals().dark_mode;
                        for line in &self.log {
                            ui.add(
                                egui::Label::new(
                                    RichText::new(line.text.as_str())
                                        .monospace()
                                        .size(12.0)
                                        .color(line.color(dark_mode)),
                                )
                                .selectable(true)
                                .wrap(),
                            );
                        }
                    });
            });
    }

    // -- UI: advanced window ----------------------------------------------

    fn advanced_window(&mut self, ctx: &egui::Context) {
        let mut open = self.show_advanced;
        egui::Window::new("Advanced Options & Configuration")
            .open(&mut open)
            .default_width(640.0)
            .default_height(580.0)
            .resizable(true)
            .show(ctx, |ui| {
                ui.horizontal(|ui| {
                    ui.selectable_value(&mut self.adv_tab, AdvancedTab::Options, "CLI Options");
                    ui.selectable_value(&mut self.adv_tab, AdvancedTab::Cls, "CLS Plugins");
                    ui.selectable_value(
                        &mut self.adv_tab,
                        AdvancedTab::ArcIni,
                        "arc.ini & External Tools",
                    );
                    ui.selectable_value(&mut self.adv_tab, AdvancedTab::Binaries, "Binaries");
                });
                ui.separator();

                egui::ScrollArea::vertical()
                    .auto_shrink([false, false])
                    .show(ui, |ui| match self.adv_tab {
                        AdvancedTab::Options => self.ui_adv_options(ui),
                        AdvancedTab::Cls => self.ui_adv_cls(ui),
                        AdvancedTab::ArcIni => self.ui_adv_arc_ini(ui),
                        AdvancedTab::Binaries => self.ui_adv_binaries(ui),
                    });
            });
        self.show_advanced = open;
    }

    fn ui_adv_options(&mut self, ui: &mut egui::Ui) {
        // Highlighted -nobitexact card
        egui::Frame::new()
            .fill(ui.visuals().extreme_bg_color)
            .stroke(egui::Stroke::new(
                1.5,
                if self.comp.nobitexact {
                    OK_GREEN
                } else {
                    MUTED
                },
            ))
            .inner_margin(10)
            .corner_radius(6)
            .show(ui, |ui| {
                ui.set_width(ui.available_width());
                ui.horizontal(|ui| {
                    ui.checkbox(
                        &mut self.comp.nobitexact,
                        RichText::new("MaxRatio Mode  (-nobitexact)")
                            .size(15.0)
                            .strong(),
                    );
                    ui.add_space(6.0);
                    if self.comp.nobitexact {
                        ui.label(RichText::new("ENABLED").small().strong().color(OK_GREEN));
                    } else {
                        ui.label(
                            RichText::new("BIT-EXACT 0.67")
                                .small()
                                .strong()
                                .color(MUTED),
                        );
                    }
                });
                ui.label(
                    RichText::new(
                        "Recommended for archiving: lifts legacy 32-bit/0.67 encoder caps for \
                         higher ratios and multi-core 4x4 speed while staying compatible with \
                         legacy unarc.exe 0.67 (non-LAA 32-bit unarc.dll hosts limited to 2 GiB VA \
                         may need -m5/-m6 or modern 64-bit unarc.dll for -nobitexact -m7..-m9, or \
                         un-clamped Bit-Exact -m9). Uncheck only for byte-for-byte 0.67 Bit-Exact parity.",
                    )
                    .small(),
                );
            });
        ui.add_space(6.0);

        // Highlighted -mNx Fast Decompression card
        egui::Frame::new()
            .fill(ui.visuals().extreme_bg_color)
            .stroke(egui::Stroke::new(
                1.5,
                if self.comp.fast_decomp {
                    WARN_AMBER
                } else {
                    MUTED
                },
            ))
            .inner_margin(10)
            .corner_radius(6)
            .show(ui, |ui| {
                ui.set_width(ui.available_width());
                ui.horizontal(|ui| {
                    ui.checkbox(
                        &mut self.comp.fast_decomp,
                        RichText::new("Fast Decompression  (-m1x..-m9x)")
                            .size(15.0)
                            .strong(),
                    );
                    ui.add_space(6.0);
                    if self.comp.fast_decomp {
                        ui.label(RichText::new("ENABLED").small().strong().color(WARN_AMBER));
                    } else {
                        ui.label(RichText::new("STANDARD").small().strong().color(MUTED));
                    }
                });
                ui.label(
                    RichText::new(
                        "Emphasizes faster unpacking across all presets (-m1..-m9, in both MaxRatio \
                         and Bit-Exact modes) by reducing heavy preprocessors and using lighter \
                         text/media paths, with a slight compression ratio trade-off.",
                    )
                    .small(),
                );
            });
        ui.add_space(8.0);

        egui::CollapsingHeader::new("Compression & Method Tuning")
            .default_open(true)
            .show(ui, |ui| {
                egui::Grid::new("adv_comp")
                    .num_columns(2)
                    .spacing([12.0, 6.0])
                    .show(ui, |ui| {
                        ui.label("Custom -m expression");
                        ui.add(
                            egui::TextEdit::singleline(&mut self.comp.method_expr)
                                .hint_text("e.g. exe+lzma:64m, ppmd:16:256m, srep+lolz")
                                .desired_width(320.0),
                        );
                        ui.end_row();

                        ui.label("Compression RAM (-lc)");
                        ui.add(
                            egui::TextEdit::singleline(&mut self.comp.comp_mem)
                                .hint_text("e.g. 512m, 4g")
                                .desired_width(120.0),
                        );
                        ui.end_row();

                        ui.label("Decompression RAM (-ld)");
                        ui.add(
                            egui::TextEdit::singleline(&mut self.comp.decomp_mem)
                                .hint_text("e.g. 256m")
                                .desired_width(120.0),
                        );
                        ui.end_row();

                        ui.label("LZMA -mc / -fb");
                        ui.horizontal(|ui| {
                            ui.add_enabled(
                                self.comp.nobitexact,
                                egui::TextEdit::singleline(&mut self.comp.lzma_mc)
                                    .hint_text("mc (16..1000)")
                                    .desired_width(95.0),
                            );
                            ui.add_enabled(
                                self.comp.nobitexact,
                                egui::TextEdit::singleline(&mut self.comp.lzma_fb)
                                    .hint_text("fb (32..273)")
                                    .desired_width(95.0),
                            );
                            if !self.comp.nobitexact {
                                ui.label(
                                    RichText::new("(requires -nobitexact)").small().color(MUTED),
                                );
                            }
                        });
                        ui.end_row();

                        ui.label("Solid grouping");
                        ui.horizontal(|ui| {
                            egui::ComboBox::from_id_salt("solid")
                                .selected_text(self.comp.solid.label())
                                .width(240.0)
                                .show_ui(ui, |ui| {
                                    for solid in Solid::ALL {
                                        ui.selectable_value(
                                            &mut self.comp.solid,
                                            solid,
                                            solid.label(),
                                        );
                                    }
                                });
                            match self.comp.solid {
                                Solid::BlockSize => {
                                    ui.add(
                                        egui::TextEdit::singleline(&mut self.comp.solid_value)
                                            .hint_text("64m")
                                            .desired_width(70.0),
                                    );
                                }
                                Solid::FileCount => {
                                    ui.add(
                                        egui::TextEdit::singleline(&mut self.comp.solid_value)
                                            .hint_text("100f")
                                            .desired_width(70.0),
                                    );
                                }
                                Solid::Custom => {
                                    ui.add(
                                        egui::TextEdit::singleline(&mut self.comp.solid_value)
                                            .hint_text("100m1000fe")
                                            .desired_width(95.0),
                                    );
                                }
                                _ => {}
                            }
                        });
                        ui.end_row();

                        ui.label("File sorting (-ds)");
                        ui.horizontal(|ui| {
                            egui::ComboBox::from_id_salt("sort_mode")
                                .selected_text(self.comp.sort_mode.label())
                                .width(220.0)
                                .show_ui(ui, |ui| {
                                    for m in SortMode::ALL {
                                        ui.selectable_value(&mut self.comp.sort_mode, m, m.label());
                                    }
                                });
                            if self.comp.sort_mode == SortMode::Custom {
                                ui.add(
                                    egui::TextEdit::singleline(&mut self.comp.sort_spec)
                                        .hint_text("gerpn")
                                        .desired_width(80.0),
                                );
                            }
                        });
                        ui.end_row();

                        ui.label("Type autodetect (-ma)");
                        ui.horizontal(|ui| {
                            egui::ComboBox::from_id_salt("autodetect")
                                .selected_text(self.comp.autodetect.label())
                                .width(220.0)
                                .show_ui(ui, |ui| {
                                    for m in AutodetectMode::ALL {
                                        ui.selectable_value(
                                            &mut self.comp.autodetect,
                                            m,
                                            m.label(),
                                        );
                                    }
                                });
                            if self.comp.autodetect == AutodetectMode::Custom {
                                ui.add(
                                    egui::TextEdit::singleline(&mut self.comp.autodetect_level)
                                        .hint_text("1..9")
                                        .desired_width(55.0),
                                );
                            }
                        });
                        ui.end_row();

                        ui.label("Groups rules");
                        ui.horizontal(|ui| {
                            egui::ComboBox::from_id_salt("groups_mode")
                                .selected_text(self.comp.groups_mode.label())
                                .width(220.0)
                                .show_ui(ui, |ui| {
                                    for m in GroupsMode::ALL {
                                        ui.selectable_value(
                                            &mut self.comp.groups_mode,
                                            m,
                                            m.label(),
                                        );
                                    }
                                });
                            if self.comp.groups_mode == GroupsMode::CustomFile {
                                ui.add(
                                    egui::TextEdit::singleline(&mut self.comp.groups_file)
                                        .hint_text("arc.groups")
                                        .desired_width(140.0),
                                );
                            }
                        });
                        ui.end_row();

                        ui.label("Comment (-z)");
                        ui.add(
                            egui::TextEdit::singleline(&mut self.comp.comment)
                                .hint_text("text or file path")
                                .desired_width(300.0),
                        );
                        ui.end_row();
                    });
            });

        egui::CollapsingHeader::new("Paths & Traversal").show(ui, |ui| {
            egui::Grid::new("adv_paths")
                .num_columns(2)
                .spacing([12.0, 6.0])
                .show(ui, |ui| {
                    ui.label("Recursion");
                    egui::ComboBox::from_id_salt("recurse")
                        .selected_text(self.comp.recurse.label())
                        .width(220.0)
                        .show_ui(ui, |ui| {
                            for r in RecurseMode::ALL {
                                ui.selectable_value(&mut self.comp.recurse, r, r.label());
                            }
                        });
                    ui.end_row();

                    ui.label("Stored paths");
                    egui::ComboBox::from_id_salt("path_mode")
                        .selected_text(self.comp.path_mode.label())
                        .width(220.0)
                        .show_ui(ui, |ui| {
                            for pm in PathMode::ALL {
                                ui.selectable_value(&mut self.comp.path_mode, pm, pm.label());
                            }
                        });
                    ui.end_row();

                    ui.label("Archive prefix (-ap)");
                    ui.add(
                        egui::TextEdit::singleline(&mut self.comp.archive_prefix)
                            .hint_text("optional subfolder inside archive")
                            .desired_width(240.0),
                    );
                    ui.end_row();
                });
            ui.checkbox(
                &mut self.comp.noarcext,
                "Do not auto-append .arc extension (--noarcext)",
            );
            ui.horizontal_wrapped(|ui| {
                ui.checkbox(&mut self.comp.gen_sha256, "Write .sha256 (--sha256)");
                ui.checkbox(&mut self.comp.gen_md5, "Write .md5 (--md5)");
                ui.add_enabled(
                    self.comp.gen_sha256 || self.comp.gen_md5,
                    egui::Checkbox::new(&mut self.comp.checksum_stem, "Stem filename (--checksum-stem)"),
                );
            });
        });

        egui::CollapsingHeader::new("Preprocessors / Filters").show(ui, |ui| {
            ui.horizontal_wrapped(|ui| {
                ui.checkbox(&mut self.comp.filters.bcj, "x86/x64 BCJ (-bcj)");
                ui.checkbox(&mut self.comp.filters.dict, "Dictionary (-dict)");
                ui.checkbox(&mut self.comp.filters.rep, "Repetition (-rep)");
                ui.checkbox(&mut self.comp.filters.srep, "SuperREP (-srep)")
                    .on_hover_text("Built-in long-range deduplication (internal FreeArc-c SREP engine)");
                ui.checkbox(&mut self.comp.filters.delta, "Delta (-delta)");
                ui.checkbox(&mut self.comp.filters.lzp, "LZP (-lzp)");
                ui.checkbox(&mut self.comp.filters.mm, "Multimedia (-mm)");
                ui.checkbox(&mut self.comp.filters.tta, "TTA audio (-tta)");
            });
            if self.comp.filters.srep {
                ui.add_space(4.0);
                ui.horizontal_wrapped(|ui| {
                    ui.label("SREP mode:");
                    let mode_label = match self.comp.srep_mode.as_str() {
                        "" => "Default (m3)",
                        "m3f" => "m3f (Future-LZ, 1-pass unpack)",
                        "m3o" => "m3o (Streaming)",
                        "m4" => "m4 (Exact, slower)",
                        "m5" => "m5 (Max ratio)",
                        "m5f" => "m5f (Max + Future-LZ)",
                        other => other,
                    };
                    egui::ComboBox::from_id_salt("srep_mode")
                        .selected_text(mode_label)
                        .width(210.0)
                        .show_ui(ui, |ui| {
                            for (val, lbl) in [
                                ("", "Default (m3)"),
                                ("m3f", "m3f (Future-LZ, 1-pass unpack)"),
                                ("m3o", "m3o (Streaming)"),
                                ("m4", "m4 (Exact, slower)"),
                                ("m5", "m5 (Max ratio)"),
                                ("m5f", "m5f (Max + Future-LZ)"),
                            ] {
                                ui.selectable_value(
                                    &mut self.comp.srep_mode,
                                    val.to_string(),
                                    lbl,
                                );
                            }
                        });
                    ui.label("Options:");
                    ui.add(
                        egui::TextEdit::singleline(&mut self.comp.srep_opts)
                            .hint_text("e.g. l512:c512:a4:mem512mb:hash-")
                            .desired_width(220.0),
                    );
                });
                ui.label(
                    RichText::new(
                        "[!] Uses the hardened built-in SREP engine (no external binary required with FreeArc-c unarc/libunarc). Legacy unarc.exe / unarc.dll 0.67 still require external srep to unpack.",
                    )
                    .small()
                    .color(WARN_AMBER),
                );
            }
        });

        egui::CollapsingHeader::new("Encryption").show(ui, |ui| {
            ui.horizontal(|ui| {
                ui.label("Cipher (-ae):");
                egui::ComboBox::from_id_salt("cipher")
                    .selected_text(if self.comp.encryption_algo.is_empty() {
                        "default (aes-256)"
                    } else {
                        self.comp.encryption_algo.as_str()
                    })
                    .show_ui(ui, |ui| {
                        for algo in [
                            "",
                            "aes",
                            "aes-128",
                            "aes-192",
                            "aes-256",
                            "aes-256-gcm",
                            "aes-192-gcm",
                            "aes-128-gcm",
                            "blowfish",
                            "twofish",
                            "serpent",
                        ] {
                            ui.selectable_value(
                                &mut self.comp.encryption_algo,
                                algo.to_string(),
                                if algo.is_empty() {
                                    "default (aes-256)"
                                } else {
                                    algo
                                },
                            );
                        }
                    });
            });
        });

        egui::CollapsingHeader::new("File Filters, Volumes, Logging & Config").show(ui, |ui| {
            egui::Grid::new("adv_misc")
                .num_columns(2)
                .spacing([12.0, 6.0])
                .show(ui, |ui| {
                    ui.label("Exclude (-x)");
                    ui.add(
                        egui::TextEdit::singleline(&mut self.comp.excludes)
                            .hint_text("*.tmp; build/*")
                            .desired_width(300.0),
                    );
                    ui.end_row();

                    ui.label("Include (-i)");
                    ui.add(
                        egui::TextEdit::singleline(&mut self.comp.includes)
                            .hint_text("*.rs; src/*")
                            .desired_width(300.0),
                    );
                    ui.end_row();

                    ui.label("Volumes (-v)");
                    ui.add(
                        egui::TextEdit::singleline(&mut self.comp.volumes)
                            .hint_text("e.g. 10m, or 4200m,4480m (DiskSpan)")
                            .desired_width(220.0),
                    )
                    .on_hover_text(
                        "Split into .001/.partN volumes. Pass <first>,<rest> (e.g. 4200m,4480m) for DiskSpan-style DVD sizing.",
                    );
                    ui.end_row();

                    ui.label("Custom SFX stub");
                    ui.add(
                        egui::TextEdit::singleline(&mut self.comp.sfx_stub)
                            .hint_text("optional path or alias (win64-gui, mini)")
                            .desired_width(260.0),
                    );
                    ui.end_row();

                    ui.label("Log file (-lo)");
                    ui.add(
                        egui::TextEdit::singleline(&mut self.comp.logfile)
                            .hint_text("operation.log")
                            .desired_width(260.0),
                    );
                    ui.end_row();

                    ui.label("Config (-cfg)");
                    ui.horizontal(|ui| {
                        ui.add_enabled(
                            !self.comp.no_config,
                            egui::TextEdit::singleline(&mut self.comp.config)
                                .hint_text("auto-discover arc.ini")
                                .desired_width(200.0),
                        );
                        ui.checkbox(&mut self.comp.no_config, "Disable (-cfg-)");
                    });
                    ui.end_row();

                    ui.label("Extra raw args (arc)");
                    ui.add(
                        egui::TextEdit::singleline(&mut self.comp.extra)
                            .hint_text("e.g. -di or -y")
                            .desired_width(260.0),
                    );
                    ui.end_row();
                });
            ui.checkbox(&mut self.comp.quiet, "Quiet console output (-q)");
        });

        egui::CollapsingHeader::new("Extraction Options (unarc)").show(ui, |ui| {
            egui::Grid::new("adv_ext")
                .num_columns(2)
                .spacing([12.0, 6.0])
                .show(ui, |ui| {
                    ui.label("Temp dir (-w)");
                    ui.add(
                        egui::TextEdit::singleline(&mut self.ext.workdir)
                            .hint_text("system temp")
                            .desired_width(240.0),
                    );
                    ui.end_row();

                    ui.label("Archive prefix (-ap)");
                    ui.add(
                        egui::TextEdit::singleline(&mut self.ext.archive_prefix)
                            .hint_text("strip/match prefix")
                            .desired_width(240.0),
                    );
                    ui.end_row();

                    ui.label("Log file (-lo)");
                    ui.add(
                        egui::TextEdit::singleline(&mut self.ext.logfile)
                            .hint_text("extract.log")
                            .desired_width(240.0),
                    );
                    ui.end_row();

                    ui.label("Config (-cfg)");
                    ui.horizontal(|ui| {
                        ui.add_enabled(
                            !self.ext.no_config,
                            egui::TextEdit::singleline(&mut self.ext.config)
                                .hint_text("auto")
                                .desired_width(180.0),
                        );
                        ui.checkbox(&mut self.ext.no_config, "Disable (-cfg-)");
                    });
                    ui.end_row();

                    ui.label("Extra raw args (unarc)");
                    ui.add(
                        egui::TextEdit::singleline(&mut self.ext.extra)
                            .hint_text("additional switches")
                            .desired_width(240.0),
                    );
                    ui.end_row();
                });
            ui.horizontal(|ui| {
                ui.checkbox(&mut self.ext.quiet, "Quiet (-q)");
                ui.checkbox(&mut self.ext.noarcext, "No .arc ext (--noarcext)");
            });
        });

        ui.separator();
        let line = match self.mode {
            Mode::Compress => {
                let archive = if self.archive.trim().is_empty() {
                    "archive.arc".to_string()
                } else {
                    self.archive.clone()
                };
                let (_, rel) = plan_items(&self.items);
                let args = self.effective_comp().arc_args(&archive, &rel);
                match self.arc_bin() {
                    Some(p) => preview_redacted(&p, &args),
                    None => preview_redacted(Path::new("arc"), &args),
                }
            }
            Mode::Extract => {
                let archive = if self.archive_in.trim().is_empty() {
                    "archive.arc".to_string()
                } else {
                    self.archive_in.clone()
                };
                let args = self.ext.extract_args(&archive);
                match self.unarc_bin() {
                    Some(p) => preview_redacted(&p, &args),
                    None => preview_redacted(Path::new("unarc"), &args),
                }
            }
        };
        ui.horizontal(|ui| {
            ui.label(RichText::new("Command Preview").strong());
            if ui
                .button("Copy")
                .on_hover_text("Copy the command. Passwords are hidden.")
                .clicked()
            {
                ui.ctx().copy_text(line.clone());
            }
        });
        ui.add(
            egui::Label::new(RichText::new(line).monospace().small())
                .selectable(true)
                .wrap(),
        );
    }

    fn ui_adv_arc_ini(&mut self, ui: &mut egui::Ui) {
        egui::CollapsingHeader::new("External Compressor Helper (lolz, ztool, ...)")
            .default_open(true)
            .show(ui, |ui| {
                ui.label(
                    RichText::new(
                        "SREP is built into FreeArc-c (see Preprocessors / Filters -> -srep). Add Custom [External compressor:srep] and pass --external-srep in Extra flags only to override with an external srep binary.",
                    )
                    .small()
                    .color(MUTED),
                );
                ui.add_space(4.0);
                egui::Grid::new("ext_helper")
                    .num_columns(2)
                    .spacing([10.0, 6.0])
                    .show(ui, |ui| {
                        ui.label("Preset");
                        ui.horizontal(|ui| {
                            let mut chosen = self.ext_draft.preset;
                            egui::ComboBox::from_id_salt("ext_preset")
                                .selected_text(chosen.label())
                                .width(230.0)
                                .show_ui(ui, |ui| {
                                    for p in ExtPreset::ALL {
                                        if ui.selectable_value(&mut chosen, p, p.label()).clicked()
                                        {
                                            self.ext_draft.apply_preset(p);
                                        }
                                    }
                                });
                        });
                        ui.end_row();

                        ui.label("Method name");
                        ui.add(
                            egui::TextEdit::singleline(&mut self.ext_draft.name)
                                .hint_text("e.g. lolz, ztool")
                                .desired_width(160.0),
                        );
                        ui.end_row();

                        ui.label("Tool binary / path");
                        ui.horizontal(|ui| {
                            ui.add(
                                egui::TextEdit::singleline(&mut self.ext_draft.tool_path)
                                    .hint_text("executable name or full path")
                                    .desired_width(260.0),
                            );
                            if ui.small_button("Browse…").clicked()
                                && let Some(p) = rfd::FileDialog::new().pick_file()
                            {
                                self.ext_draft.tool_path = p.to_string_lossy().to_string();
                            }
                        });
                        ui.end_row();

                        ui.label("I/O mode");
                        egui::ComboBox::from_id_salt("ext_iomode")
                            .selected_text(self.ext_draft.io_mode.label())
                            .width(340.0)
                            .show_ui(ui, |ui| {
                                for m in ExtIoMode::ALL {
                                    ui.selectable_value(&mut self.ext_draft.io_mode, m, m.label());
                                }
                            });
                        ui.end_row();

                        ui.label("packcmd args");
                        ui.add(
                            egui::TextEdit::singleline(&mut self.ext_draft.pack_args)
                                .desired_width(340.0),
                        );
                        ui.end_row();

                        ui.label("unpackcmd args");
                        ui.add(
                            egui::TextEdit::singleline(&mut self.ext_draft.unpack_args)
                                .desired_width(340.0),
                        );
                        ui.end_row();

                        ui.label("Memory (MiB)");
                        ui.horizontal(|ui| {
                            ui.add(
                                egui::TextEdit::singleline(&mut self.ext_draft.mem_mb)
                                    .hint_text("optional")
                                    .desired_width(80.0),
                            );
                            ui.checkbox(&mut self.ext_draft.solid, "solid = 1");
                        });
                        ui.end_row();
                    });

                ui.horizontal(|ui| {
                    if ui.button("Insert / Update in arc.ini").clicked() {
                        let (name, block) = self.ext_draft.build_section();
                        if !name.is_empty() {
                            self.ini_content =
                                upsert_external_compressor(&self.ini_content, &name, &block);
                            self.ini_status = format!(
                                "Updated [External compressor:{name}] (click Save to write)"
                            );
                        }
                    }
                    if ui
                        .button("Use in -m")
                        .on_hover_text(
                            "Sets this method (or appends with +) in Custom -m expression",
                        )
                        .clicked()
                    {
                        let name = self.ext_draft.name.trim();
                        if !name.is_empty() {
                            if self.comp.method_expr.trim().is_empty() {
                                self.comp.method_expr = name.to_string();
                            } else {
                                self.comp.method_expr =
                                    format!("{}+{}", self.comp.method_expr.trim(), name);
                            }
                        }
                    }
                });
            });

        ui.add_space(8.0);
        ui.label(RichText::new("arc.ini Editor").strong());
        ui.horizontal(|ui| {
            ui.label("File:");
            ui.add(
                egui::TextEdit::singleline(&mut self.ini_path)
                    .hint_text("path to arc.ini")
                    .desired_width(280.0),
            );
            if ui.button("Reload").clicked() {
                self.load_discovered_ini();
            }
            if ui.button("Save").clicked() {
                self.save_ini();
            }
            if ui.button("Reset Template").clicked() {
                self.ini_content = default_arc_ini_template();
                self.ini_status = "Template loaded (unsaved)".into();
            }
        });
        if !self.ini_status.is_empty() {
            ui.label(RichText::new(&self.ini_status).small().color(MUTED));
        }

        ui.add(
            egui::TextEdit::multiline(&mut self.ini_content)
                .code_editor()
                .desired_rows(12)
                .desired_width(f32::INFINITY),
        );

        ui.add_space(6.0);
        ui.horizontal(|ui| {
            if ui
                .button("Inspect Resolved Config (--print-config)")
                .clicked()
            {
                if let Some(arc_bin) = self.arc_bin() {
                    self.print_gen = self.print_gen.wrapping_add(1);
                    let op = self.print_gen;
                    let cfg = self.comp.config.clone();
                    let no_config = self.comp.no_config;
                    let tx = self.spawn_bg();
                    self.print_config_output = "Inspecting resolved configuration…".into();
                    std::thread::spawn(move || {
                        let result = run_print_config(&arc_bin, &cfg, no_config);
                        let _ = tx.send(BgEvent::PrintConfig { op, result });
                    });
                } else {
                    self.print_config_output = "`arc` binary not found.".into();
                }
            }
        });
        if !self.print_config_output.is_empty() {
            egui::ScrollArea::vertical()
                .max_height(140.0)
                .show(ui, |ui| {
                    selectable_mono(ui, &self.print_config_output);
                });
        }
    }

    fn ui_sfx_selector(&mut self, ui: &mut egui::Ui, salt: &str, show_installer_opts: bool) {
        ui.indent(salt, |ui| {
            ui.horizontal(|ui| {
                ui.label("Variant:");
                egui::ComboBox::from_id_salt(format!("{salt}_var"))
                    .selected_text(self.comp.sfx_variant.short_label())
                    .width(175.0)
                    .show_ui(ui, |ui| {
                        for v in SfxVariant::ALL {
                            ui.selectable_value(&mut self.comp.sfx_variant, v, v.label());
                        }
                    });
                ui.label("Target:");
                let prev_exe = self.comp.sfx_target.is_exe();
                let mut target_changed = false;
                egui::ComboBox::from_id_salt(format!("{salt}_tgt"))
                    .selected_text(self.comp.sfx_target.label())
                    .width(165.0)
                    .show_ui(ui, |ui| {
                        for t in SfxTarget::ALL {
                            if ui
                                .selectable_value(&mut self.comp.sfx_target, t, t.label())
                                .changed()
                            {
                                target_changed = true;
                            }
                        }
                    });
                if target_changed
                    && !self.archive_touched
                    && prev_exe != self.comp.sfx_target.is_exe()
                {
                    self.refresh_archive_name();
                }

                let present = self.sfx_is_present();
                let spec = effective_sfx_spec(
                    self.comp.sfx_variant,
                    self.comp.sfx_target,
                    &self.comp.sfx_stub,
                );
                let flag_lbl = match spec {
                    Some(s) => format!("-sfx={s}"),
                    None => "-sfx".to_string(),
                };
                ui.label(
                    RichText::new(if present {
                        format!("{flag_lbl} (found)")
                    } else {
                        format!("{flag_lbl} (stub not found)")
                    })
                    .small()
                    .color(if present { OK_GREEN } else { WARN_AMBER }),
                );
            });

            if show_installer_opts && self.comp.sfx_variant == SfxVariant::Installer {
                ui.add_space(3.0);
                egui::Frame::new()
                    .fill(ui.visuals().extreme_bg_color)
                    .inner_margin(8)
                    .corner_radius(4)
                    .show(ui, |ui| {
                        ui.label(
                            RichText::new(
                                "Installer SFX directives (-z metadata; overridden if Custom Comment is set in Advanced)",
                            )
                            .small()
                            .color(MUTED),
                        );
                        egui::Grid::new(format!("{salt}_inst_grid"))
                            .num_columns(2)
                            .spacing([8.0, 4.0])
                            .show(ui, |ui| {
                                ui.label("Title");
                                ui.add(
                                    egui::TextEdit::singleline(&mut self.comp.sfx_installer.title)
                                        .hint_text("My App Installer")
                                        .desired_width(280.0),
                                );
                                ui.end_row();
                                ui.label("RunWin");
                                ui.add(
                                    egui::TextEdit::singleline(&mut self.comp.sfx_installer.run_win)
                                        .hint_text("setup.exe /S")
                                        .desired_width(280.0),
                                );
                                ui.end_row();
                                ui.label("RunUnix");
                                ui.add(
                                    egui::TextEdit::singleline(
                                        &mut self.comp.sfx_installer.run_unix,
                                    )
                                    .hint_text("./install.sh")
                                    .desired_width(280.0),
                                );
                                ui.end_row();
                            });
                        ui.horizontal(|ui| {
                            ui.checkbox(&mut self.comp.sfx_installer.temp, "Temp dir (Temp=1)");
                            ui.checkbox(&mut self.comp.sfx_installer.keep_temp, "KeepTemp=1");
                            ui.checkbox(&mut self.comp.sfx_installer.silent, "Silent=1");
                        });
                    });
            }
        });
    }

    fn ui_adv_cls(&mut self, ui: &mut egui::Ui) {
        let installed_count = self
            .cls_discovered
            .iter()
            .filter(|d| d.found_path.is_some())
            .count();
        let total_count = self.cls_discovered.len();

        ui.horizontal(|ui| {
            ui.label(
                RichText::new(format!(
                    "64-bit CLS v0.10 Plugins ({installed_count}/{total_count} detected)"
                ))
                .strong(),
            );
            if ui.small_button("Rescan").clicked() {
                self.refresh_cls_plugins();
            }
        });
        ui.label(
            RichText::new(
                "No arc.ini needed: drop cls-*.so / cls-*.dll beside arc & unarc (or build with `make -C cls all-platforms`).",
            )
            .small()
            .color(MUTED),
        );

        ui.add_space(4.0);
        ui.horizontal(|ui| {
            ui.label("Active -m:");
            ui.add(
                egui::TextEdit::singleline(&mut self.comp.method_expr)
                    .hint_text("auto (click 'Use as -m' or 'Append +' below)")
                    .desired_width(320.0),
            );
            if !self.comp.method_expr.is_empty() && ui.small_button("Clear").clicked() {
                self.comp.method_expr.clear();
            }
        });

        ui.horizontal(|ui| {
            ui.label("Filter:");
            ui.add(
                egui::TextEdit::singleline(&mut self.cls_filter)
                    .hint_text("name, extension, use (dds, ogg, xtool...)")
                    .desired_width(220.0),
            );
            ui.checkbox(&mut self.cls_only_installed, "Only installed");
        });

        ui.horizontal_wrapped(|ui| {
            for cat in ClsCategory::ALL {
                ui.selectable_value(&mut self.cls_cat, cat, cat.label());
            }
        });
        ui.separator();

        let query = self.cls_filter.trim().to_ascii_lowercase();
        let mut apply_action: Option<(String, bool)> = None;
        let items = self.cls_discovered.clone();

        for d in &items {
            let installed = d.found_path.is_some();
            if self.cls_only_installed && !installed {
                continue;
            }
            let spec = d.spec_index.map(|i| BUNDLED_CLS_PLUGINS[i]);
            if self.cls_cat != ClsCategory::All {
                match spec {
                    Some(sp) if sp.category == self.cls_cat => {}
                    _ => continue,
                }
            }
            if !query.is_empty() {
                let hay = match spec {
                    Some(sp) => format!(
                        "{} {} {} {}",
                        sp.method, sp.binary, sp.typical_use, sp.params_hint
                    )
                    .to_ascii_lowercase(),
                    None => d.method.to_ascii_lowercase(),
                };
                if !hay.contains(&query) {
                    continue;
                }
            }

            let is_filter = spec.map(|s| s.is_filter).unwrap_or(false);
            let ts = spec.map(|s| s.thread_safe).unwrap_or(false);
            let typical = spec
                .map(|s| s.typical_use)
                .unwrap_or("Custom third-party CLS v0.10 plugin detected on disk");
            let params = spec.map(|s| s.params_hint).unwrap_or("plugin-specific options");
            let example = spec.map(|s| s.example_method).unwrap_or(d.method.as_str());

            egui::Frame::new()
                .fill(ui.visuals().faint_bg_color)
                .inner_margin(7)
                .corner_radius(5)
                .show(ui, |ui| {
                    ui.set_width(ui.available_width());
                    ui.horizontal(|ui| {
                        ui.label(RichText::new(&d.method).strong());
                        ui.label(
                            RichText::new(format!("({})", d.binary_name))
                                .small()
                                .color(MUTED),
                        );
                        ui.label(
                            RichText::new(if is_filter { "Filter" } else { "Codec" })
                                .small()
                                .color(ACCENT),
                        );
                        if spec.is_some() {
                            ui.label(
                                RichText::new(if ts { "MT" } else { "Mutex" })
                                    .small()
                                    .color(MUTED),
                            );
                        }
                        ui.label(
                            RichText::new(if installed { "Installed" } else { "Missing" })
                                .small()
                                .color(if installed { OK_GREEN } else { WARN_AMBER }),
                        );
                        ui.with_layout(Layout::right_to_left(Align::Center), |ui| {
                            if ui
                                .small_button("Append +")
                                .on_hover_text(format!("Append `+{example}` to active -m"))
                                .clicked()
                            {
                                apply_action = Some((example.to_string(), true));
                            }
                            if ui
                                .small_button("Use as -m")
                                .on_hover_text(format!("Set `-m` to `{example}`"))
                                .clicked()
                            {
                                apply_action = Some((example.to_string(), false));
                            }
                        });
                    });
                    ui.label(RichText::new(typical).small());
                    ui.label(RichText::new(format!("Params: {params}")).small().color(MUTED));
                });
            ui.add_space(3.0);
        }

        if let Some((expr, append)) = apply_action {
            self.comp.method_expr = apply_cls_method(&self.comp.method_expr, &expr, append);
        }

        if !self.cls_dirs.is_empty() {
            ui.add_space(6.0);
            ui.label(RichText::new("Scanned plugin directories:").small().color(MUTED));
            for d in &self.cls_dirs {
                ui.label(RichText::new(format!("  {}", d.display())).small().color(MUTED));
            }
        }
    }

    fn ui_adv_binaries(&mut self, ui: &mut egui::Ui) {
        egui::Grid::new("adv_bin")
            .num_columns(2)
            .spacing([12.0, 8.0])
            .show(ui, |ui| {
                ui.label("arc");
                ui.horizontal(|ui| {
                    let arc_edit = ui.add(
                        egui::TextEdit::singleline(&mut self.arc_path)
                            .hint_text("auto-detected")
                            .desired_width(320.0),
                    );
                    if arc_edit.changed() {
                        self.save_settings(ui.ctx(), false);
                    }
                    if ui.small_button("…").clicked()
                        && let Some(p) = rfd::FileDialog::new().pick_file()
                    {
                        self.arc_path = p.to_string_lossy().to_string();
                        self.refresh_binary_versions();
                        self.save_settings(ui.ctx(), false);
                    }
                });
                ui.end_row();

                ui.label("unarc");
                ui.horizontal(|ui| {
                    let unarc_edit = ui.add(
                        egui::TextEdit::singleline(&mut self.unarc_path)
                            .hint_text("auto-detected")
                            .desired_width(320.0),
                    );
                    if unarc_edit.changed() {
                        self.save_settings(ui.ctx(), false);
                    }
                    if ui.small_button("…").clicked()
                        && let Some(p) = rfd::FileDialog::new().pick_file()
                    {
                        self.unarc_path = p.to_string_lossy().to_string();
                        self.refresh_binary_versions();
                        self.save_settings(ui.ctx(), false);
                    }
                });
                ui.end_row();

                ui.label("arc.sfx");
                ui.horizontal(|ui| {
                    let resp = ui.add(
                        egui::TextEdit::singleline(&mut self.sfx_path)
                            .hint_text("stub used by -sfx and Convert to SFX")
                            .desired_width(320.0),
                    );
                    if resp.changed() {
                        self.save_settings(ui.ctx(), false);
                    }
                    if ui.small_button("…").clicked()
                        && let Some(p) = rfd::FileDialog::new().pick_file()
                    {
                        self.sfx_path = p.to_string_lossy().to_string();
                        self.save_settings(ui.ctx(), false);
                    }
                    let present = self.sfx_is_present();
                    ui.label(
                        RichText::new(if present { "found" } else { "not found" })
                            .small()
                            .color(if present { OK_GREEN } else { WARN_AMBER }),
                    );
                });
                ui.end_row();
            });

        ui.add_space(6.0);
        if ui.button("Re-detect Binaries").clicked() {
            self.redetect_binaries();
            self.save_settings(ui.ctx(), false);
        }
        ui.label(
            RichText::new(
                "Auto-search order: next to GUI binary, repo build/{linux,win64,linux-arm64}, src/, /usr/local/lib/freearc, /usr/local/bin, PATH.",
            )
            .small()
            .color(MUTED),
        );
        ui.add_space(6.0);
        ui.label(
            RichText::new(format!(
                "Detected SFX stubs for {}:",
                self.comp.sfx_target.label()
            ))
            .small()
            .strong(),
        );
        for v in SfxVariant::ALL {
            let fname = self.comp.sfx_target.stub_filename(v);
            let found = find_sfx_stub_for(v, self.comp.sfx_target);
            ui.horizontal(|ui| {
                ui.label(RichText::new(format!("  {fname}")).small().monospace());
                match found {
                    Some(p) => ui.label(
                        RichText::new(format!("found ({})", p.display()))
                            .small()
                            .color(OK_GREEN),
                    ),
                    None => ui.label(RichText::new("not found").small().color(MUTED)),
                };
            });
        }
    }

    // -- UI: About modal --------------------------------------------------

    fn about_window(&mut self, ctx: &egui::Context) {
        if !self.show_about {
            return;
        }
        let mut open = self.show_about;
        egui::Window::new("About FreeArc-c GUI")
            .open(&mut open)
            .collapsible(false)
            .resizable(false)
            .default_width(440.0)
            .show(ctx, |ui| {
                ui.heading("FreeArc-c");
                ui.label(
                    "Cross-platform GUI for the 100% native C/C++ FreeArc-c archiver (arc / unarc).",
                );
                ui.add_space(6.0);
                ui.label(RichText::new("Credits").strong());
                ui.label("• Original FreeArc format & codecs: Bulat Ziganshin");
                ui.label("• FreeArc-c native C/C++ engine & GUI: seb3773");
                ui.label("• Stress testing, edge cases, extraction parity: ant-sh");
                ui.hyperlink_to("github.com/ant-sh", "https://github.com/ant-sh");
                ui.label("• Bug reports and code fixes: sergey3695");
                ui.hyperlink_to("github.com/sergey3695", "https://github.com/sergey3695");
                ui.label("• License: GPL-3.0-or-later");
                ui.add_space(4.0);
                ui.hyperlink_to(
                    "https://github.com/seb3773/freearc-c",
                    "https://github.com/seb3773/freearc-c",
                );
                ui.separator();
                ui.label(RichText::new("Detected Binaries").strong());
                let arc_disp = self
                    .arc_bin()
                    .map(|p| p.display().to_string())
                    .unwrap_or_else(|| "not found".into());
                let unarc_disp = self
                    .unarc_bin()
                    .map(|p| p.display().to_string())
                    .unwrap_or_else(|| "not found".into());
                ui.label(RichText::new(format!("arc:   {arc_disp}")).monospace().small());
                if let Some(v) = &self.arc_version {
                    ui.label(RichText::new(format!("       {v}")).small().color(MUTED));
                }
                ui.label(
                    RichText::new(format!("unarc: {unarc_disp}"))
                        .monospace()
                        .small(),
                );
                if let Some(v) = &self.unarc_version {
                    ui.label(RichText::new(format!("       {v}")).small().color(MUTED));
                }
            });
        self.show_about = open;
    }

    fn confirm_window(&mut self, ctx: &egui::Context) {
        let Some(pending) = self.pending.clone() else {
            return;
        };
        let mut open = true;
        let mut accept = false;
        let title = match &pending {
            Pending::Pipe => "Preview to log",
            Pending::Delete(_) => "Delete from archive",
        };
        egui::Window::new(title)
            .collapsible(false)
            .resizable(false)
            .show(ctx, |ui| {
                match &pending {
                    Pending::Pipe => {
                        ui.label(
                            "No pipe filter is set. unarc p writes file bytes into the log. Binary files show up as garbage, so output is capped at 256 KiB.",
                        );
                    }
                    Pending::Delete(names) => {
                        let noun = if names.len() == 1 { "entry" } else { "entries" };
                        ui.label(format!(
                            "Delete {} {noun} from the archive? This rewrites the archive.",
                            names.len()
                        ));
                    }
                }
                ui.horizontal(|ui| {
                    if ui.button("Continue").clicked() {
                        accept = true;
                    }
                    if ui.button("Cancel").clicked() {
                        open = false;
                    }
                });
            });
        if accept {
            self.pending = None;
            match pending {
                Pending::Pipe => self.start_extract_files(ExtractAction::Pipe, Vec::new(), true),
                Pending::Delete(names) => self.start_delete_entries(names),
            }
        } else if !open {
            self.pending = None;
        }
    }
}

#[derive(Clone, Copy, PartialEq, Eq)]
enum ExtractAction {
    Extract,
    Test,
    List,
    Pipe,
}

impl eframe::App for App {
    fn ui(&mut self, ui: &mut egui::Ui, _frame: &mut eframe::Frame) {
        let ctx = ui.ctx().clone();
        if ctx.input(|i| i.viewport().close_requested()) && !self.saved_on_close {
            self.saved_on_close = true;
            self.save_settings(&ctx, true);
        }
        self.poll_background(&ctx);
        self.poll_job(&ctx);
        self.handle_dropped(&ctx);
        self.top_bar(ui);
        self.log_panel(ui);

        let hovering_files = ctx.input(|i| !i.raw.hovered_files.is_empty());

        egui::CentralPanel::default().show(ui, |ui| {
            egui::ScrollArea::vertical()
                .auto_shrink([false, false])
                .show(ui, |ui| match self.mode {
                    Mode::Compress => self.ui_compress(ui, hovering_files),
                    Mode::Extract => self.ui_extract(ui, hovering_files),
                });
        });

        self.advanced_window(&ctx);
        self.about_window(&ctx);
        self.confirm_window(&ctx);

        if self.job.is_some() {
            ctx.request_repaint_after(Duration::from_millis(100));
        }
    }
}

// ---------------------------------------------------------------------------
// Small widgets & formatters
// ---------------------------------------------------------------------------

fn selectable_mono(ui: &mut egui::Ui, text: &str) {
    ui.add(
        egui::Label::new(RichText::new(text).monospace().small())
            .selectable(true)
            .wrap(),
    );
}

fn open_in_file_manager(path: &Path) -> Result<(), String> {
    #[cfg(windows)]
    let mut cmd = std::process::Command::new("explorer");
    #[cfg(target_os = "macos")]
    let mut cmd = std::process::Command::new("open");
    #[cfg(all(unix, not(target_os = "macos")))]
    let mut cmd = std::process::Command::new("xdg-open");
    cmd.arg(path)
        .stdin(std::process::Stdio::null())
        .stdout(std::process::Stdio::null())
        .stderr(std::process::Stdio::null())
        .spawn()
        .map(|_| ())
        .map_err(|e| e.to_string())
}

fn paths_from_args<I, S>(args: I) -> Vec<PathBuf>
where
    I: IntoIterator<Item = S>,
    S: AsRef<std::ffi::OsStr>,
{
    let mut it = args.into_iter();
    let _argv0 = it.next();
    let mut out = Vec::new();
    while let Some(a) = it.next() {
        let text = a.as_ref().to_string_lossy().into_owned();
        if text == "--" {
            out.extend(it.map(|x| PathBuf::from(x.as_ref())));
            break;
        }
        if text.starts_with('-') {
            continue;
        }
        out.push(PathBuf::from(text));
    }
    out
}

fn is_arc_archive(path: &Path) -> bool {
    if path.is_dir() {
        return false;
    }
    path.extension()
        .and_then(|e| e.to_str())
        .is_some_and(|e| e.eq_ignore_ascii_case("arc"))
}

fn classify_launch(paths: &[PathBuf]) -> Launch {
    if paths.is_empty() {
        Launch::None
    } else if paths.iter().all(|p| is_arc_archive(p)) {
        Launch::Extract(paths[0].clone())
    } else {
        Launch::Compress(paths.to_vec())
    }
}

fn led_toggle(ui: &mut egui::Ui, label: &str, color: Color32, tooltip: &str) -> egui::Response {
    ui.horizontal(|ui| {
        let (rect, sense) = ui.allocate_exact_size(egui::vec2(10.0, 10.0), egui::Sense::click());
        ui.painter().circle_filled(rect.center(), 4.5, color);
        let lbl = ui.add(
            egui::Label::new(RichText::new(label).small().strong().color(color))
                .sense(egui::Sense::click()),
        );
        sense.union(lbl)
    })
    .inner
    .on_hover_text(tooltip)
}

fn status_label(ui: &mut egui::Ui, kind: StatusKind, text: &str, running: bool) {
    if running {
        ui.spinner();
        ui.label(RichText::new(text).color(ACCENT));
        return;
    }
    let color = match kind {
        StatusKind::Ok => OK_GREEN,
        StatusKind::Err => ERR_RED,
        _ => MUTED,
    };
    ui.label(RichText::new(text).color(color));
}

fn drop_zone(
    ui: &mut egui::Ui,
    hovered: bool,
    title: &str,
    hint: &str,
    buttons: impl FnOnce(&mut egui::Ui),
) {
    let visuals = ui.visuals().clone();
    let fill = if hovered {
        ACCENT.gamma_multiply(0.25)
    } else {
        visuals.faint_bg_color
    };
    egui::Frame::new()
        .fill(fill)
        .stroke(egui::Stroke::new(
            1.0,
            if hovered {
                ACCENT
            } else {
                visuals.widgets.noninteractive.bg_stroke.color
            },
        ))
        .inner_margin(10)
        .corner_radius(8)
        .show(ui, |ui| {
            ui.set_width(ui.available_width());
            ui.label(RichText::new(title).strong().size(14.0));
            ui.label(RichText::new(hint).small().color(MUTED));
            ui.add_space(4.0);
            ui.horizontal(|ui| buttons(ui));
        });
}

fn format_duration(d: Duration) -> String {
    if d.as_secs() >= 60 {
        format!("{}m {:02}s", d.as_secs() / 60, d.as_secs() % 60)
    } else {
        format!("{:.1}s", d.as_secs_f32())
    }
}

fn format_bytes(b: u64) -> String {
    const KIB: f64 = 1024.0;
    const MIB: f64 = KIB * 1024.0;
    const GIB: f64 = MIB * 1024.0;
    let bf = b as f64;
    if bf >= GIB {
        format!("{:.2} GiB", bf / GIB)
    } else if bf >= MIB {
        format!("{:.1} MiB", bf / MIB)
    } else if bf >= KIB {
        format!("{:.1} KiB", bf / KIB)
    } else {
        format!("{b} B")
    }
}

fn absolutize(path: &str) -> PathBuf {
    let pb = PathBuf::from(path);
    if pb.is_absolute() {
        pb
    } else {
        std::env::current_dir()
            .map(|cwd| cwd.join(&pb))
            .unwrap_or(pb)
    }
}

#[cfg(test)]
mod ui_tests {
    use super::*;

    fn frame(app: &mut App) {
        let ctx = egui::Context::default();
        let output = ctx.run_ui(egui::RawInput::default(), |ui| {
            app.top_bar(ui);
            app.log_panel(ui);
            egui::CentralPanel::default().show(ui, |ui| match app.mode {
                Mode::Compress => app.ui_compress(ui, false),
                Mode::Extract => app.ui_extract(ui, false),
            });
            app.advanced_window(ui.ctx());
            app.about_window(ui.ctx());
        });
        // No GPU backend here: acknowledge font/texture uploads instead of applying them.
        output.drop_without_applying_deltas();
    }

    #[test]
    fn both_tabs_and_modals_render_without_panicking() {
        let mut app = App::new_headless();
        app.items.push(PathBuf::from("/tmp/fat/in"));
        app.archive = "/tmp/fat/test.arc".into();
        app.comp.password = "pw".into();
        app.test_after = true;
        frame(&mut app);

        app.mode = Mode::Extract;
        app.set_archive_in("/tmp/fat/test.arc".into());
        app.listing
            .push("2024-01-02 03:04:05          12 readme.txt".into());
        app.selected_entries.insert("readme.txt".into());
        app.pending = Some(Pending::Pipe);
        app.show_advanced = true;
        app.show_about = true;
        frame(&mut app);
        app.pending = None;

        app.adv_tab = AdvancedTab::Cls;
        frame(&mut app);

        app.adv_tab = AdvancedTab::ArcIni;
        frame(&mut app);

        app.adv_tab = AdvancedTab::Binaries;
        frame(&mut app);

        assert_eq!(app.ext.dest, "/tmp/fat/test");
    }

    #[test]
    fn editing_archive_keeps_a_manual_destination() {
        let mut app = App::new_headless();
        app.set_archive_in("/tmp/fat/test.arc".into());
        assert_eq!(app.ext.dest, "/tmp/fat/test");
        app.ext.dest = "/custom/out".into();
        app.note_dest_edited();
        assert!(app.dest_touched);
        app.archive_in = "/tmp/fat/other.arc".into();
        app.note_archive_in_edited();
        assert_eq!(app.ext.dest, "/custom/out");
        app.ext.dest.clear();
        app.note_dest_edited();
        assert!(!app.dest_touched);
        app.archive_in = "/tmp/fat/third.arc".into();
        app.note_archive_in_edited();
        assert_eq!(app.ext.dest, "/tmp/fat/third");
    }

    #[test]
    fn launch_routes_archives_and_plain_files() {
        let arc = PathBuf::from("/tmp/does-not-exist.arc");
        let txt = PathBuf::from("/tmp/notes.txt");
        assert!(matches!(
            classify_launch(std::slice::from_ref(&arc)),
            Launch::Extract(_)
        ));
        assert!(matches!(classify_launch(&[txt, arc]), Launch::Compress(_)));
        assert!(matches!(
            classify_launch(&[std::env::temp_dir()]),
            Launch::Compress(_)
        ));
        let paths = paths_from_args(["gui", "--flag", "--", "-odd.arc", "dir"]);
        assert_eq!(paths, vec![PathBuf::from("-odd.arc"), PathBuf::from("dir")]);
    }

    #[test]
    fn queued_follow_up_is_fifo() {
        let mut app = App::new_headless();
        app.queue.push_back(JobSpec {
            program: PathBuf::from("first"),
            args: Vec::new(),
            cwd: None,
            label: "first".into(),
            total_bytes: 0,
            total_files: 0,
            cap_output: false,
        });
        app.queue.push_back(JobSpec {
            program: PathBuf::from("second"),
            args: Vec::new(),
            cwd: None,
            label: "second".into(),
            total_bytes: 0,
            total_files: 0,
            cap_output: false,
        });
        assert_eq!(app.queue.pop_front().unwrap().label, "first");
    }
}
