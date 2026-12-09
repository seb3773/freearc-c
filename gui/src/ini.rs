//! `arc.ini` discovery, `--print-config` inspection, and `[External compressor:...]` template builder.

use std::path::{Path, PathBuf};
use std::process::{Command, Stdio};

#[derive(Clone, Copy, PartialEq, Eq, Debug)]
pub enum ExtPreset {
    Custom,
    Lolz,
    Srep,
    Ztool,
}

impl ExtPreset {
    pub const ALL: [ExtPreset; 4] = [
        ExtPreset::Custom,
        ExtPreset::Lolz,
        ExtPreset::Srep,
        ExtPreset::Ztool,
    ];

    pub fn label(self) -> &'static str {
        match self {
            ExtPreset::Custom => "Custom",
            ExtPreset::Lolz => "lolz (high-ratio LZ/context)",
            ExtPreset::Srep => "srep (SuperREP deduplicator)",
            ExtPreset::Ztool => "ztool / precomp",
        }
    }
}

#[derive(Clone, Copy, PartialEq, Eq, Debug)]
pub enum ExtIoMode {
    TempFiles,
    StdioRedirect,
}

impl ExtIoMode {
    pub const ALL: [ExtIoMode; 2] = [ExtIoMode::TempFiles, ExtIoMode::StdioRedirect];

    pub fn label(self) -> &'static str {
        match self {
            ExtIoMode::TempFiles => "Temp files ($$arcdatafile$$.tmp / $$arcpackedfile$$.tmp)",
            ExtIoMode::StdioRedirect => "Stdin/Stdout shell redirect (< $$arcdatafile$$.tmp > ...)",
        }
    }
}

#[derive(Clone, Debug)]
pub struct ExternalCompressorDraft {
    pub preset: ExtPreset,
    pub name: String,
    pub tool_path: String,
    pub io_mode: ExtIoMode,
    pub pack_args: String,
    pub unpack_args: String,
    pub mem_mb: String,
    pub solid: bool,
}

impl Default for ExternalCompressorDraft {
    fn default() -> Self {
        let mut d = Self {
            preset: ExtPreset::Lolz,
            name: String::new(),
            tool_path: String::new(),
            io_mode: ExtIoMode::TempFiles,
            pack_args: String::new(),
            unpack_args: String::new(),
            mem_mb: String::new(),
            solid: true,
        };
        d.apply_preset(ExtPreset::Lolz);
        d
    }
}

impl ExternalCompressorDraft {
    pub fn apply_preset(&mut self, preset: ExtPreset) {
        self.preset = preset;
        match preset {
            ExtPreset::Lolz => {
                self.name = "lolz".into();
                self.tool_path = "lolz".into();
                self.io_mode = ExtIoMode::TempFiles;
                self.pack_args = "{options} $$arcdatafile$$.tmp $$arcpackedfile$$.tmp".into();
                self.unpack_args = "$$arcpackedfile$$.tmp $$arcdatafile$$.tmp".into();
                self.mem_mb.clear();
                self.solid = true;
            }
            ExtPreset::Srep => {
                self.name = "srep".into();
                self.tool_path = "srep".into();
                self.io_mode = ExtIoMode::TempFiles;
                self.pack_args = "{options} $$arcdatafile$$.tmp $$arcpackedfile$$.tmp".into();
                self.unpack_args = "-d $$arcpackedfile$$.tmp $$arcdatafile$$.tmp".into();
                self.mem_mb.clear();
                self.solid = true;
            }
            ExtPreset::Ztool => {
                self.name = "ztool".into();
                self.tool_path = "ztool".into();
                self.io_mode = ExtIoMode::StdioRedirect;
                self.pack_args =
                    "e:pzlib:m2 {options} < $$arcdatafile$$.tmp > $$arcpackedfile$$.tmp".into();
                self.unpack_args = "d:pzlib < $$arcpackedfile$$.tmp > $$arcdatafile$$.tmp".into();
                self.mem_mb.clear();
                self.solid = true;
            }
            ExtPreset::Custom => {
                if self.name.is_empty() {
                    self.name = "mytool".into();
                }
                if self.tool_path.is_empty() {
                    self.tool_path = "{compressor}".into();
                }
                if self.pack_args.is_empty() {
                    self.pack_args = "{options} $$arcdatafile$$.tmp $$arcpackedfile$$.tmp".into();
                }
                if self.unpack_args.is_empty() {
                    self.unpack_args = "-d $$arcpackedfile$$.tmp $$arcdatafile$$.tmp".into();
                }
            }
        }
    }

    pub fn build_section(&self) -> (String, String) {
        let name = self.name.trim();
        let tool = if self.tool_path.trim().is_empty() {
            "{compressor}"
        } else {
            self.tool_path.trim()
        };
        let quoted_tool = if tool.chars().any(char::is_whitespace) && !tool.starts_with('"') {
            format!("\"{tool}\"")
        } else {
            tool.to_string()
        };

        let mut lines = vec![format!("[External compressor:{name}]")];
        if !self.mem_mb.trim().is_empty() {
            lines.push(format!("mem        = {}", self.mem_mb.trim()));
        }
        if !self.solid {
            lines.push("solid      = 0".into());
        }
        let pack_tail = self.pack_args.trim();
        let unpack_tail = self.unpack_args.trim();
        let pack_cmd = match self.io_mode {
            ExtIoMode::TempFiles => format!("{quoted_tool} {pack_tail}").trim().to_string(),
            ExtIoMode::StdioRedirect => {
                if pack_tail.contains("$$arcdatafile$$") {
                    format!("{quoted_tool} {pack_tail}").trim().to_string()
                } else {
                    format!(
                        "{quoted_tool} {pack_tail} < $$arcdatafile$$.tmp > $$arcpackedfile$$.tmp"
                    )
                    .trim()
                    .to_string()
                }
            }
        };
        let unpack_cmd = match self.io_mode {
            ExtIoMode::TempFiles => format!("{quoted_tool} {unpack_tail}").trim().to_string(),
            ExtIoMode::StdioRedirect => {
                if unpack_tail.contains("$$arcpackedfile$$") {
                    format!("{quoted_tool} {unpack_tail}").trim().to_string()
                } else {
                    format!(
                        "{quoted_tool} {unpack_tail} < $$arcpackedfile$$.tmp > $$arcdatafile$$.tmp"
                    )
                    .trim()
                    .to_string()
                }
            }
        };
        lines.push(format!("packcmd    = {pack_cmd}"));
        lines.push(format!("unpackcmd  = {unpack_cmd}"));
        lines.push("datafile   = $$arcdatafile$$.tmp".into());
        lines.push("packedfile = $$arcpackedfile$$.tmp".into());

        (name.to_string(), lines.join("\n"))
    }
}

/// Insert or replace `[External compressor:<name>]` inside `ini_text`.
pub fn upsert_external_compressor(ini_text: &str, name: &str, section_block: &str) -> String {
    let target_header = format!("[external compressor:{}]", name.trim().to_ascii_lowercase());
    let mut out: Vec<String> = Vec::new();
    let mut skipping = false;
    let mut replaced = false;

    for line in ini_text.lines() {
        let trimmed = line.trim();
        if trimmed.starts_with('[') && trimmed.ends_with(']') {
            if skipping {
                skipping = false;
            }
            if trimmed.to_ascii_lowercase() == target_header {
                if !replaced {
                    out.push(section_block.to_string());
                    replaced = true;
                }
                skipping = true;
                continue;
            }
        }
        if !skipping {
            out.push(line.to_string());
        }
    }

    if !replaced {
        if !out.is_empty() && !out.last().is_some_and(|l| l.trim().is_empty()) {
            out.push(String::new());
        }
        out.push(section_block.to_string());
    }

    let mut joined = out.join("\n");
    if !joined.ends_with('\n') {
        joined.push('\n');
    }
    joined
}

/// Discover active `arc.ini` following `ArcIni::find_arc_ini` precedence.
pub fn discover_arc_ini(arc_bin: Option<&Path>, custom_cfg: &str) -> Option<PathBuf> {
    let custom = custom_cfg.trim();
    if !custom.is_empty() {
        let p = PathBuf::from(custom);
        return p.is_file().then_some(p);
    }

    if let Some(bin) = arc_bin
        && let Some(dir) = bin.parent()
    {
        let cand = dir.join("arc.ini");
        if cand.is_file() {
            return Some(cand);
        }
    }

    let cwd_ini = PathBuf::from("arc.ini");
    if cwd_ini.is_file() {
        return Some(cwd_ini);
    }

    #[cfg(unix)]
    {
        let etc_ini = PathBuf::from("/etc/arc.ini");
        if etc_ini.is_file() {
            return Some(etc_ini);
        }
    }

    None
}

/// Return the target path to save/create `arc.ini`.
pub fn default_arc_ini_target(arc_bin: Option<&Path>, custom_cfg: &str) -> PathBuf {
    let custom = custom_cfg.trim();
    if !custom.is_empty() {
        return PathBuf::from(custom);
    }
    if let Some(existing) = discover_arc_ini(arc_bin, "") {
        return existing;
    }
    if let Some(bin) = arc_bin
        && let Some(dir) = bin.parent()
    {
        return dir.join("arc.ini");
    }
    PathBuf::from("arc.ini")
}

pub fn default_arc_ini_template() -> String {
    "\
; FreeArc-c Configuration File (arc.ini)
[Default options]
arc = -nobitexact

[Compression methods]
; Custom aliases, e.g.:
; fast = tor:4
"
    .to_string()
}

pub fn run_print_config(
    arc_bin: &Path,
    custom_cfg: &str,
    no_config: bool,
) -> Result<String, String> {
    let mut cmd = Command::new(arc_bin);
    if no_config {
        cmd.arg("-cfg-");
    } else if !custom_cfg.trim().is_empty() {
        cmd.arg("-cfg").arg(custom_cfg.trim());
    }
    cmd.arg("--print-config").stdin(Stdio::null());
    #[cfg(windows)]
    {
        use std::os::windows::process::CommandExt;
        const CREATE_NO_WINDOW: u32 = 0x0800_0000;
        cmd.creation_flags(CREATE_NO_WINDOW);
    }
    let out = cmd
        .output()
        .map_err(|e| format!("Failed to run --print-config: {e}"))?;
    let stdout = String::from_utf8_lossy(&out.stdout).to_string();
    let stderr = String::from_utf8_lossy(&out.stderr).to_string();
    if out.status.success() {
        Ok(stdout)
    } else {
        Err(format!("{stdout}\n{stderr}").trim().to_string())
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn external_section_and_upsert_work() {
        let mut draft = ExternalCompressorDraft::default();
        draft.apply_preset(ExtPreset::Srep);
        draft.mem_mb = "512".into();
        let (name, block) = draft.build_section();
        assert_eq!(name, "srep");
        assert!(block.contains("[External compressor:srep]"));
        assert!(block.contains("mem        = 512"));
        assert!(block.contains("packcmd    = srep"));
        assert!(block.contains("unpackcmd  = srep -d"));

        let initial = "[Default options]\narc = -nobitexact\n";
        let updated = upsert_external_compressor(initial, &name, &block);
        assert!(updated.contains("[External compressor:srep]"));

        // Re-upserting replaces existing section cleanly instead of duplicating it.
        draft.mem_mb = "1024".into();
        let (_, block2) = draft.build_section();
        let updated2 = upsert_external_compressor(&updated, &name, &block2);
        assert_eq!(updated2.matches("[External compressor:srep]").count(), 1);
        assert!(updated2.contains("mem        = 1024"));
        assert!(!updated2.contains("mem        = 512"));
    }
}
