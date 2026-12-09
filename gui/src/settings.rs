//! Small user preferences file (paths, theme, window size, two top-bar toggles).
//!
//! Stored as `key=value` lines under the platform config directory. Passwords and
//! archive contents are never written.

use std::fs;
use std::path::PathBuf;
#[cfg(test)]
use std::path::Path;

#[derive(Clone, Debug, PartialEq)]
pub struct UserSettings {
    pub arc: String,
    pub unarc: String,
    pub sfx: String,
    pub dark: bool,
    pub nobitexact: bool,
    pub fast_decomp: bool,
    pub width: f32,
    pub height: f32,
}

impl Default for UserSettings {
    fn default() -> Self {
        Self {
            arc: String::new(),
            unarc: String::new(),
            sfx: String::new(),
            dark: true,
            nobitexact: true,
            fast_decomp: false,
            width: 920.0,
            height: 680.0,
        }
    }
}

impl UserSettings {
    pub fn load() -> Self {
        let path = config_path();
        match fs::read_to_string(&path) {
            Ok(text) => parse(&text),
            Err(_) => Self::default(),
        }
    }

    pub fn save(&self) -> std::io::Result<()> {
        let path = config_path();
        if let Some(dir) = path.parent() {
            fs::create_dir_all(dir)?;
        }
        fs::write(path, self.serialize())
    }

    #[cfg(test)]
    pub fn load_from(path: &Path) -> Self {
        match fs::read_to_string(path) {
            Ok(text) => parse(&text),
            Err(_) => Self::default(),
        }
    }

    #[cfg(test)]
    pub fn save_to(&self, path: &Path) -> std::io::Result<()> {
        if let Some(dir) = path.parent() {
            fs::create_dir_all(dir)?;
        }
        fs::write(path, self.serialize())
    }

    fn serialize(&self) -> String {
        format!(
            "\
# freearc-gui settings
arc={arc}
unarc={unarc}
sfx={sfx}
dark={dark}
nobitexact={nobitexact}
fast_decomp={fast_decomp}
width={width}
height={height}
",
            arc = self.arc,
            unarc = self.unarc,
            sfx = self.sfx,
            dark = bit(self.dark),
            nobitexact = bit(self.nobitexact),
            fast_decomp = bit(self.fast_decomp),
            width = self.width,
            height = self.height,
        )
    }
}

fn bit(v: bool) -> u8 {
    if v { 1 } else { 0 }
}

fn truthy(v: &str) -> bool {
    matches!(
        v.trim().to_ascii_lowercase().as_str(),
        "1" | "true" | "yes" | "on"
    )
}

fn parse(text: &str) -> UserSettings {
    let mut s = UserSettings::default();
    for line in text.lines() {
        let line = line.trim();
        if line.is_empty() || line.starts_with('#') {
            continue;
        }
        let Some((k, v)) = line.split_once('=') else {
            continue;
        };
        match k.trim() {
            "arc" => s.arc = v.to_string(),
            "unarc" => s.unarc = v.to_string(),
            "sfx" => s.sfx = v.to_string(),
            "dark" => s.dark = truthy(v),
            "nobitexact" => s.nobitexact = truthy(v),
            "fast_decomp" => s.fast_decomp = truthy(v),
            "width" => {
                if let Ok(n) = v.trim().parse::<f32>()
                    && (640.0..=4000.0).contains(&n)
                {
                    s.width = n;
                }
            }
            "height" => {
                if let Ok(n) = v.trim().parse::<f32>()
                    && (480.0..=3000.0).contains(&n)
                {
                    s.height = n;
                }
            }
            _ => {}
        }
    }
    s
}

pub fn config_path() -> PathBuf {
    config_dir().join("settings.ini")
}

fn config_dir() -> PathBuf {
    if let Ok(xdg) = std::env::var("XDG_CONFIG_HOME") {
        let xdg = xdg.trim();
        if !xdg.is_empty() {
            return PathBuf::from(xdg).join("freearc-gui");
        }
    }
    #[cfg(windows)]
    if let Ok(appdata) = std::env::var("APPDATA") {
        let appdata = appdata.trim();
        if !appdata.is_empty() {
            return PathBuf::from(appdata).join("freearc-gui");
        }
    }
    #[cfg(target_os = "macos")]
    if let Ok(home) = std::env::var("HOME") {
        return PathBuf::from(home).join("Library/Application Support/freearc-gui");
    }
    if let Ok(home) = std::env::var("HOME") {
        let home = home.trim();
        if !home.is_empty() {
            return PathBuf::from(home).join(".config/freearc-gui");
        }
    }
    PathBuf::from(".config/freearc-gui")
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn roundtrip_preserves_paths_and_toggles() {
        let dir = std::env::temp_dir().join(format!(
            "freearc-gui-settings-{}-{}",
            std::process::id(),
            std::time::SystemTime::now()
                .duration_since(std::time::UNIX_EPOCH)
                .map(|d| d.as_nanos())
                .unwrap_or(0)
        ));
        let path = dir.join("settings.ini");
        let saved = UserSettings {
            arc: "/opt/arc".into(),
            unarc: "/opt/unarc".into(),
            sfx: "/opt/arc.sfx".into(),
            dark: false,
            nobitexact: false,
            fast_decomp: true,
            width: 1024.0,
            height: 700.0,
        };
        saved.save_to(&path).unwrap();
        let loaded = UserSettings::load_from(&path);
        assert_eq!(loaded, saved);
        let _ = fs::remove_dir_all(dir);
    }
}
