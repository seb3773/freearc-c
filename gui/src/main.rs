//! Cross-platform GUI for the FreeArc-c (`arc` / `unarc`) archiver.
#![cfg_attr(not(debug_assertions), windows_subsystem = "windows")]

mod ini;
mod job;

use eframe::egui::{self, Align, Color32, Layout, RichText};
use ini::{
    default_arc_ini_target, default_arc_ini_template, discover_arc_ini, run_print_config,
    upsert_external_compressor, ExtIoMode, ExtPreset, ExternalCompressorDraft,
};
use job::{
    find_binary, plan_items, preview, probe_archive_totals, probe_binary_version,
    scan_input_totals, sfx_convert_args, ArchiveAction, AutodetectMode, Codec, CompressOptions,
    Event, ExtractOptions, GroupsMode, Job, Level, Overwrite, PathMode, ProgressState,
    QuickProfile, RecurseMode, Solid, SortMode,
};
use std::path::{Path, PathBuf};
use std::time::Duration;

const ACCENT: Color32 = Color32::from_rgb(0x2d, 0x7d, 0xd2);
const OK_GREEN: Color32 = Color32::from_rgb(0x4c, 0xaf, 0x50);
const WARN_AMBER: Color32 = Color32::from_rgb(0xf0, 0xad, 0x4e);
const ERR_RED: Color32 = Color32::from_rgb(0xe5, 0x53, 0x53);
const MUTED: Color32 = Color32::from_rgb(0x9e, 0x9e, 0x9e);

fn main() -> eframe::Result<()> {
    let options = eframe::NativeOptions {
        viewport: egui::ViewportBuilder::default()
            .with_inner_size([920.0, 680.0])
            .with_min_inner_size([740.0, 540.0])
            .with_title("FreeArc-c GUI"),
        ..Default::default()
    };
    eframe::run_native(
        "FreeArc-c",
        options,
        Box::new(|cc| Ok(Box::new(App::new(cc)))),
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
    fn color(&self) -> Color32 {
        match self.kind {
            LogKind::Info => ACCENT,
            LogKind::Output => Color32::from_gray(205),
            LogKind::Error => ERR_RED,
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

    // Advanced & Modals
    show_advanced: bool,
    adv_tab: AdvancedTab,
    show_about: bool,
    arc_path: String,
    unarc_path: String,
    arc_version: Option<String>,
    unarc_version: Option<String>,

    // arc.ini & External Compressor Editor
    ini_path: String,
    ini_content: String,
    ini_status: String,
    print_config_output: String,
    ext_draft: ExternalCompressorDraft,

    // Runtime & Progress
    log: Vec<LogLine>,
    collect_listing: bool,
    job: Option<Job>,
    queue: Vec<JobSpec>,
    progress: ProgressState,
    status: String,
    status_kind: StatusKind,
    busy_label: Option<String>,
}

impl App {
    fn new(cc: &eframe::CreationContext<'_>) -> Self {
        cc.egui_ctx.all_styles_mut(|style| {
            style.spacing.item_spacing = egui::vec2(8.0, 6.0);
            style.spacing.button_padding = egui::vec2(9.0, 5.0);
        });
        let mut app = Self::new_headless();
        app.refresh_binary_versions();
        app.load_discovered_ini();
        app
    }

    /// Same state as `new`, without an egui backend or subprocess probes (used by headless tests).
    fn new_headless() -> Self {
        let arc_path = find_binary("arc")
            .map(|p| p.to_string_lossy().to_string())
            .unwrap_or_default();
        let unarc_path = find_binary("unarc")
            .map(|p| p.to_string_lossy().to_string())
            .unwrap_or_default();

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
            show_advanced: false,
            adv_tab: AdvancedTab::Options,
            show_about: false,
            arc_path,
            unarc_path,
            arc_version: None,
            unarc_version: None,
            ini_path: String::new(),
            ini_content: default_arc_ini_template(),
            ini_status: String::new(),
            print_config_output: String::new(),
            ext_draft: ExternalCompressorDraft::default(),
            log: Vec::new(),
            collect_listing: false,
            job: None,
            queue: Vec::new(),
            progress: ProgressState::default(),
            status: String::new(),
            status_kind: StatusKind::Idle,
            busy_label: None,
        };
        app.info("Ready. Drop files or folders here, or use the buttons above.");
        app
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
        self.refresh_binary_versions();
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
            && !parent.as_os_str().is_empty() {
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

    fn run(&mut self, spec: JobSpec) {
        if !spec.program.is_file() {
            let name = spec.program.display().to_string();
            self.error(format!(
                "Binary not found: {name} — configure its path in Advanced -> Binaries."
            ));
            return;
        }
        self.info(format!("$ {}", preview(&spec.program, &spec.args)));
        self.progress.reset(spec.total_bytes, spec.total_files);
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

    fn poll_job(&mut self, ctx: &egui::Context) {
        let Some(job) = &self.job else { return };
        let mut events = Vec::new();
        while let Ok(ev) = job.rx.try_recv() {
            events.push(ev);
        }
        let finished = job.finished.load(std::sync::atomic::Ordering::SeqCst);
        let mut done: Option<(i32, Duration)> = None;

        for ev in events {
            match ev {
                Event::Line(line) => {
                    self.progress.observe_line(&line);
                    if self.collect_listing {
                        self.listing.push(line.clone());
                    }
                    self.push(LogKind::Output, line);
                }
                Event::Done { code, duration } => done = Some((code, duration)),
            }
        }

        if let Some((code, elapsed)) = done {
            self.job = None;
            let label = self.busy_label.take().unwrap_or_else(|| "Operation".into());
            if code == 0 {
                if self.progress.total_bytes > 0 {
                    self.progress.processed_bytes = self.progress.total_bytes;
                }
                self.status = format!("{label} — finished in {}", format_duration(elapsed));
                self.status_kind = StatusKind::Ok;
                if let Some(next) = self.queue.pop() {
                    self.run(next);
                }
            } else {
                self.status = format!("{label} — failed (exit code {code})");
                self.status_kind = StatusKind::Err;
                self.queue.clear();
            }
        } else if finished {
            self.job = None;
        } else {
            ctx.request_repaint_after(Duration::from_millis(100));
        }
    }

    fn cancel(&mut self) {
        if let Some(job) = &self.job {
            job.cancel();
        }
        self.queue.clear();
        self.info("Cancellation requested.");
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
            if cfg!(windows) {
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
        self.listing.clear();
        self.suggest_dest();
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
        let args = self.comp.arc_args(&archive.to_string_lossy(), &rel);
        let (total_bytes, total_files) = if self.comp.action == ArchiveAction::Delete {
            (0, 0)
        } else {
            scan_input_totals(&self.items)
        };

        self.queue.clear();
        self.collect_listing = false;
        if self.test_after && self.comp.action != ArchiveAction::Delete
            && let Some(unarc) = self.unarc_bin() {
                self.queue.push(JobSpec {
                    program: unarc,
                    args: self.comp.test_args(&archive.to_string_lossy()),
                    cwd: None,
                    label: "Testing archive".into(),
                    total_bytes,
                    total_files,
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
            total_bytes,
            total_files,
        });
    }

    fn start_extract(&mut self, action: ExtractAction) {
        let archive = self.archive_in.trim().to_string();
        if archive.is_empty() {
            self.error("Select an archive first.");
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

        let (total_bytes, total_files) = match action {
            ExtractAction::Extract | ExtractAction::Test => probe_archive_totals(
                &program,
                &archive,
                &opts.password,
                opts.noarcext,
                &opts.config,
                opts.no_config,
            ),
            ExtractAction::List | ExtractAction::Pipe => (0, 0),
        };

        let (args, label, collect) = match action {
            ExtractAction::Extract => (opts.extract_args(&archive), "Extracting archive", false),
            ExtractAction::Test => (opts.test_args(&archive), "Testing archive", false),
            ExtractAction::List => (opts.list_args(&archive), "Listing contents", true),
            ExtractAction::Pipe => (opts.pipe_args(&archive), "Previewing stdout (p)", false),
        };

        self.queue.clear();
        self.listing.clear();
        self.collect_listing = collect;
        self.run(JobSpec {
            program,
            args,
            cwd: None,
            label: label.into(),
            total_bytes,
            total_files,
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
            absolutize(self.sfx_out.trim()).to_string_lossy().to_string()
        };
        let args = sfx_convert_args(&archive, &out, &self.comp.sfx_stub);
        self.queue.clear();
        self.collect_listing = false;
        self.run(JobSpec {
            program,
            args,
            cwd: None,
            label: "Converting to SFX".into(),
            total_bytes: 0,
            total_files: 0,
        });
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
                            "MaxRatio (-nobitexact) is ON: higher compression ratio and multi-core 4x4 speed, 100% compatible with legacy unarc 0.67. Click to switch to Bit-Exact."
                        } else {
                            "MaxRatio (-nobitexact) is OFF: legacy FreeArc 0.67 byte-for-byte Bit-Exact parity mode. Click to enable -nobitexact."
                        };
                        if led_toggle(ui, "MaxRatio", max_color, max_tip).clicked() {
                            self.comp.nobitexact = !self.comp.nobitexact;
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
                    let mut btn = egui::Button::new(
                        RichText::new(label)
                            .small()
                            .color(if is_active {
                                Color32::WHITE
                            } else {
                                ui.visuals().text_color()
                            }),
                    );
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

        if add_files
            && let Some(paths) = rfd::FileDialog::new().pick_files() {
                for p in paths {
                    self.add_item(p);
                }
            }
        if add_dir
            && let Some(dir) = rfd::FileDialog::new().pick_folder() {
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
                            ui.label(path.display().to_string());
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
            let width = (ui.available_width() - 105.0).max(120.0);
            let resp = ui.add(
                egui::TextEdit::singleline(&mut self.archive)
                    .hint_text("/path/to/archive.arc")
                    .desired_width(width),
            );
            if resp.changed() {
                self.archive_touched = !self.archive.trim().is_empty();
            }
            if ui.button("Browse…").clicked() {
                let mut dialog = rfd::FileDialog::new().add_filter("FreeArc Archive", &["arc", "run", "exe"]);
                if let Some(parent) = Path::new(&self.archive).parent()
                    && parent.is_dir() {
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
        });
        ui.horizontal(|ui| {
            let changed = ui
                .checkbox(&mut self.comp.sfx, "Self-extracting executable (-sfx)")
                .on_hover_text("Embeds arc.sfx stub so recipients can extract without unarc")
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
                                    ui.selectable_value(
                                        &mut self.comp.level,
                                        level,
                                        level.label(),
                                    );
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
                            ui.label(
                                RichText::new("blank = all CPU cores")
                                    .small()
                                    .color(MUTED),
                            );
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
        for w in warnings {
            ui.label(RichText::new(format!("[!] {w}")).small().color(WARN_AMBER));
        }

        ui.add_space(4.0);

        ui.horizontal(|ui| {
            ui.checkbox(&mut self.test_after, "Verify archive integrity after creation");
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
            let width = (ui.available_width() - 120.0).max(140.0);
            let resp = ui.add(
                egui::TextEdit::singleline(&mut self.archive_in)
                    .hint_text("/path/to/archive.arc")
                    .desired_width(width),
            );
            if resp.changed() {
                self.dest_touched = false;
                self.listing.clear();
                self.suggest_dest();
            }
        });

        ui.horizontal(|ui| {
            ui.label("Destination:");
            let width = (ui.available_width() - 140.0).max(140.0);
            ui.add(
                egui::TextEdit::singleline(&mut self.ext.dest)
                    .hint_text("extraction directory")
                    .desired_width(width),
            );
            if ui.button("Browse…").clicked()
                && let Some(dir) = rfd::FileDialog::new().pick_folder() {
                    self.ext.dest = dir.to_string_lossy().to_string();
                    self.dest_touched = true;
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
                ui.horizontal(|ui| {
                    ui.label("Output SFX:");
                    ui.add(
                        egui::TextEdit::singleline(&mut self.sfx_out)
                            .hint_text("optional (defaults to <archive>.sfx / .run)")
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
            egui::CollapsingHeader::new(format!("Archive Contents ({} lines)", self.listing.len()))
                .default_open(true)
                .show(ui, |ui| {
                    egui::ScrollArea::vertical()
                        .max_height(180.0)
                        .auto_shrink([false, true])
                        .show(ui, |ui| {
                            for line in &self.listing {
                                ui.label(RichText::new(line).monospace().small());
                            }
                        });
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
                        && self.job.is_some() {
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
                        for line in &self.log {
                            ui.label(
                                RichText::new(line.text.as_str())
                                    .monospace()
                                    .size(12.0)
                                    .color(line.color()),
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
                if self.comp.nobitexact { OK_GREEN } else { MUTED },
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
                        ui.label(RichText::new("BIT-EXACT 0.67").small().strong().color(MUTED));
                    }
                });
                ui.label(
                    RichText::new(
                        "Recommended for archiving: lifts legacy 32-bit/0.67 encoder caps for \
                         higher ratios and multi-core 4x4 speed while staying 100% compatible with \
                         legacy unarc 0.67. Uncheck only for byte-for-byte 0.67 Bit-Exact parity.",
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
                                    RichText::new("(requires -nobitexact)")
                                        .small()
                                        .color(MUTED),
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
        });

        egui::CollapsingHeader::new("Preprocessors / Filters").show(ui, |ui| {
            ui.horizontal_wrapped(|ui| {
                ui.checkbox(&mut self.comp.filters.bcj, "x86/x64 BCJ (-bcj)");
                ui.checkbox(&mut self.comp.filters.dict, "Dictionary (-dict)");
                ui.checkbox(&mut self.comp.filters.rep, "Repetition (-rep)");
                ui.checkbox(&mut self.comp.filters.delta, "Delta (-delta)");
                ui.checkbox(&mut self.comp.filters.lzp, "LZP (-lzp)");
                ui.checkbox(&mut self.comp.filters.mm, "Multimedia (-mm)");
                ui.checkbox(&mut self.comp.filters.tta, "TTA audio (-tta)");
            });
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
                            .hint_text("e.g. 10m, 4700m")
                            .desired_width(140.0),
                    );
                    ui.end_row();

                    ui.label("Custom SFX stub");
                    ui.add(
                        egui::TextEdit::singleline(&mut self.comp.sfx_stub)
                            .hint_text("optional path to arc.sfx")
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
                            .hint_text("e.g. --")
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
        ui.label(RichText::new("Command Preview").strong());
        let line = match self.mode {
            Mode::Compress => {
                let archive = if self.archive.trim().is_empty() {
                    "archive.arc".to_string()
                } else {
                    self.archive.clone()
                };
                let (_, rel) = plan_items(&self.items);
                let args = self.comp.arc_args(&archive, &rel);
                match self.arc_bin() {
                    Some(p) => preview(&p, &args),
                    None => preview(Path::new("arc"), &args),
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
                    Some(p) => preview(&p, &args),
                    None => preview(Path::new("unarc"), &args),
                }
            }
        };
        ui.add(egui::Label::new(RichText::new(line).monospace().small()).wrap());
    }

    fn ui_adv_arc_ini(&mut self, ui: &mut egui::Ui) {
        egui::CollapsingHeader::new("External Compressor Helper (lolz, srep, ztool, ...)")
            .default_open(true)
            .show(ui, |ui| {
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
                                .hint_text("e.g. lolz, srep")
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
                                && let Some(p) = rfd::FileDialog::new().pick_file() {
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
                            self.ini_status =
                                format!("Updated [External compressor:{name}] (click Save to write)");
                        }
                    }
                    if ui
                        .button("Use in -m")
                        .on_hover_text("Sets this method (or appends with +) in Custom -m expression")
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
            if ui.button("Inspect Resolved Config (--print-config)").clicked() {
                if let Some(arc_bin) = self.arc_bin() {
                    match run_print_config(&arc_bin, &self.comp.config, self.comp.no_config) {
                        Ok(out) => self.print_config_output = out,
                        Err(e) => self.print_config_output = format!("Error: {e}"),
                    }
                } else {
                    self.print_config_output = "`arc` binary not found.".into();
                }
            }
        });
        if !self.print_config_output.is_empty() {
            egui::ScrollArea::vertical()
                .max_height(140.0)
                .show(ui, |ui| {
                    ui.label(
                        RichText::new(&self.print_config_output)
                            .monospace()
                            .small(),
                    );
                });
        }
    }

    fn ui_adv_binaries(&mut self, ui: &mut egui::Ui) {
        egui::Grid::new("adv_bin")
            .num_columns(2)
            .spacing([12.0, 8.0])
            .show(ui, |ui| {
                ui.label("arc");
                ui.horizontal(|ui| {
                    ui.add(
                        egui::TextEdit::singleline(&mut self.arc_path)
                            .hint_text("auto-detected")
                            .desired_width(320.0),
                    );
                    if ui.small_button("…").clicked()
                        && let Some(p) = rfd::FileDialog::new().pick_file() {
                            self.arc_path = p.to_string_lossy().to_string();
                            self.refresh_binary_versions();
                        }
                });
                ui.end_row();

                ui.label("unarc");
                ui.horizontal(|ui| {
                    ui.add(
                        egui::TextEdit::singleline(&mut self.unarc_path)
                            .hint_text("auto-detected")
                            .desired_width(320.0),
                    );
                    if ui.small_button("…").clicked()
                        && let Some(p) = rfd::FileDialog::new().pick_file() {
                            self.unarc_path = p.to_string_lossy().to_string();
                            self.refresh_binary_versions();
                        }
                });
                ui.end_row();
            });

        ui.add_space(6.0);
        if ui.button("Re-detect Binaries").clicked() {
            self.redetect_binaries();
        }
        ui.label(
            RichText::new(
                "Auto-search order: next to GUI binary, repo build/{linux,win64,linux-arm64}, src/, /usr/local/bin, then PATH.",
            )
            .small()
            .color(MUTED),
        );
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
}

#[derive(Clone, Copy)]
enum ExtractAction {
    Extract,
    Test,
    List,
    Pipe,
}

impl eframe::App for App {
    fn ui(&mut self, ui: &mut egui::Ui, _frame: &mut eframe::Frame) {
        let ctx = ui.ctx().clone();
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

        if self.job.is_some() {
            ctx.request_repaint_after(Duration::from_millis(100));
        }
    }
}

// ---------------------------------------------------------------------------
// Small widgets & formatters
// ---------------------------------------------------------------------------

fn led_toggle(
    ui: &mut egui::Ui,
    label: &str,
    color: Color32,
    tooltip: &str,
) -> egui::Response {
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
        app.show_advanced = true;
        app.show_about = true;
        frame(&mut app);

        app.adv_tab = AdvancedTab::ArcIni;
        frame(&mut app);

        app.adv_tab = AdvancedTab::Binaries;
        frame(&mut app);

        assert_eq!(app.ext.dest, "/tmp/fat/test");
    }
}
