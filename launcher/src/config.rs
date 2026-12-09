//! The launcher's settings: kept in `deadsouls.ini` (one `key=value` per line) next to `run.sh`,
//! and handed to the game as the environment variables `run.sh` and the engine read.

use std::collections::BTreeMap;
use std::fs;
use std::path::{Path, PathBuf};

/// One choice of a list setting: what is stored, what the player reads.
pub struct Choice {
    pub value: &'static str,
    pub label: &'static str,
}

pub const RESOLUTIONS: &[Choice] = &[
    Choice { value: "720p", label: "720p (PS3 original)" },
    Choice { value: "1080p", label: "1080p" },
    Choice { value: "1440p", label: "1440p" },
    Choice { value: "4k", label: "4K" },
];
pub const DISPLAY_MODES: &[Choice] = &[
    Choice { value: "window", label: "Windowed" },
    Choice { value: "fullscreen", label: "Fullscreen" },
];
pub const PRESENT_MODES: &[Choice] = &[
    Choice { value: "mailbox", label: "No tearing, low latency (default)" },
    Choice { value: "fifo", label: "Classic VSync" },
    Choice { value: "immediate", label: "Immediate (may tear)" },
];
pub const AA_MODES: &[Choice] = &[
    Choice { value: "smaa", label: "SMAA" },
    Choice { value: "fxaa", label: "FXAA" },
    Choice { value: "off", label: "Off" },
];
pub const MSAA_MODES: &[Choice] = &[
    Choice { value: "off", label: "Off" },
    Choice { value: "2", label: "2x" },
    Choice { value: "4", label: "4x" },
];
pub const SHADOW_MODES: &[Choice] = &[
    Choice { value: "1", label: "Original (PS3 size)" },
    Choice { value: "2", label: "High (2x map)" },
];
pub const FPS_MODES: &[Choice] = &[
    Choice { value: "60", label: "60 FPS" },
    Choice { value: "30", label: "30 FPS (as on the PS3, lighter)" },
];
pub const PED_MODES: &[Choice] = &[
    Choice { value: "normal", label: "Normal" },
    Choice { value: "reduced", label: "Reduced" },
    Choice { value: "minimal", label: "Minimal" },
];
pub const RUMBLE_MODES: &[Choice] = &[
    Choice { value: "0", label: "Off" },
    Choice { value: "1", label: "On (experimental)" },
];
pub const INPUT_MODES: &[Choice] = &[
    Choice { value: "both", label: "Controller, keyboard and mouse" },
    Choice { value: "controller", label: "Controller only" },
    Choice { value: "keyboard", label: "Keyboard and mouse only" },
];
pub const ANISO_MODES: &[Choice] = &[
    Choice { value: "1", label: "Off" },
    Choice { value: "4", label: "4x" },
    Choice { value: "8", label: "8x" },
    Choice { value: "16", label: "16x" },
];

#[derive(Clone, PartialEq)]
pub struct Settings {
    pub resolution: String,
    pub display_mode: String,
    pub present: String,
    pub aa: String,
    pub msaa: String,
    pub shadows: String,
    pub sharpen: f32,
    pub aniso: String,
    pub fps: String,
    pub pedestrians: String,
    pub rumble: String,
    pub input_mode: String,
}

impl Default for Settings {
    fn default() -> Self {
        Settings {
            resolution: "1080p".into(),
            display_mode: "window".into(),
            present: "mailbox".into(),
            aa: "smaa".into(),
            msaa: "off".into(),
            shadows: "1".into(),
            sharpen: 0.3,
            aniso: "16".into(),
            fps: "60".into(),
            pedestrians: "reduced".into(),
            rumble: "0".into(),
            input_mode: "both".into(),
        }
    }
}

/// A named group of settings for the Performance page.
pub struct Preset {
    pub name: &'static str,
    pub about: &'static str,
    pub apply: fn(&mut Settings),
}

pub const PRESETS: &[Preset] = &[
    Preset {
        name: "Low",
        about: "For modest PCs: 720p, original shadows, FXAA, 30 FPS, few pedestrians.",
        apply: |s| {
            s.resolution = "720p".into();
            s.shadows = "1".into();
            s.msaa = "off".into();
            s.aa = "fxaa".into();
            s.fps = "30".into();
            s.pedestrians = "minimal".into();
        },
    },
    Preset {
        name: "Standard",
        about: "The tested balance: 1080p, original shadows, 60 FPS.",
        apply: |s| {
            s.resolution = "1080p".into();
            s.shadows = "1".into();
            s.msaa = "off".into();
            s.aa = "smaa".into();
            s.fps = "60".into();
            s.pedestrians = "reduced".into();
        },
    },
    Preset {
        name: "High",
        about: "For powerful PCs: 1440p, high shadows, 2x MSAA, 60 FPS.",
        apply: |s| {
            s.resolution = "1440p".into();
            s.shadows = "2".into();
            s.msaa = "2".into();
            s.aa = "smaa".into();
            s.fps = "60".into();
            s.pedestrians = "reduced".into();
        },
    },
];

pub fn ini_path(root: &Path) -> PathBuf {
    root.join("deadsouls.ini")
}

impl Settings {
    pub fn load(root: &Path) -> Settings {
        let mut s = Settings::default();
        let Ok(text) = fs::read_to_string(ini_path(root)) else { return s };
        let kv: BTreeMap<String, String> = text
            .lines()
            .filter_map(|l| {
                let l = l.trim();
                if l.is_empty() || l.starts_with('#') || l.starts_with('[') {
                    return None;
                }
                let (k, v) = l.split_once('=')?;
                Some((k.trim().to_string(), v.trim().to_string()))
            })
            .collect();
        let pick = |key: &str, list: &[Choice], cur: &mut String| {
            if let Some(v) = kv.get(key) {
                if list.iter().any(|c| c.value == v) {
                    *cur = v.clone();
                }
            }
        };
        pick("resolution", RESOLUTIONS, &mut s.resolution);
        pick("display_mode", DISPLAY_MODES, &mut s.display_mode);
        pick("present", PRESENT_MODES, &mut s.present);
        pick("aa", AA_MODES, &mut s.aa);
        pick("msaa", MSAA_MODES, &mut s.msaa);
        pick("shadows", SHADOW_MODES, &mut s.shadows);
        pick("aniso", ANISO_MODES, &mut s.aniso);
        pick("fps", FPS_MODES, &mut s.fps);
        pick("pedestrians", PED_MODES, &mut s.pedestrians);
        // the game's F2 menu (Cheats -> Pedestrians) remembers its choice in its settings.ini, and that wins in the
        // game: show it here, so the page says what the game will do
        if let Some(i) = game_ini_value("PS3_CHEAT_PEDESTRIANS").and_then(|v| v.parse::<f32>().ok()) {
            if let Some(c) = PED_MODES.get(i as usize) { s.pedestrians = c.value.to_string(); }
        }
        pick("rumble", RUMBLE_MODES, &mut s.rumble);
        pick("input_mode", INPUT_MODES, &mut s.input_mode);
        if let Some(v) = kv.get("sharpen").and_then(|v| v.parse::<f32>().ok()) {
            s.sharpen = v.clamp(0.0, 1.0);
        }
        s
    }

    pub fn save(&self, root: &Path) -> std::io::Result<()> {
        let text = format!(
            "# Yakuza: Dead Souls PC port -- written by the launcher\n\
             [graphics]\n\
             resolution={}\ndisplay_mode={}\npresent={}\naa={}\nmsaa={}\nshadows={}\nsharpen={:.2}\naniso={}\n\
             [performance]\n\
             fps={}\npedestrians={}\n\
             [controls]\n\
             rumble={}\ninput_mode={}\n",
            self.resolution, self.display_mode, self.present, self.aa, self.msaa, self.shadows,
            self.sharpen, self.aniso, self.fps, self.pedestrians, self.rumble, self.input_mode
        );
        fs::write(ini_path(root), text)?;
        // the game's own settings file (what its F2 menu writes): the launcher's choices go there too, so the
        // game and the launcher share one place and the last change wins (2026-12-02: the launcher's
        // environment used to override every F2 change at the next start)
        let _ = update_game_ini(&self.game_keys());
        Ok(())
    }

    /// The graphics settings as the game's own keys (its settings.ini / environment names).
    fn game_keys(&self) -> Vec<(String, String)> {
        let mut e: Vec<(String, String)> = vec![
            ("PS3RECOMP_RENDER_SCALE".into(), self.resolution.clone()),
            ("PS3RECOMP_VK_PRESENT".into(), self.present.clone()),
            ("PS3RECOMP_AA".into(), self.aa.clone()),
            ("PS3RECOMP_SHADOW_RES".into(), self.shadows.clone()),
            ("PS3RECOMP_SHARPEN".into(), format!("{:.2}", self.sharpen)),
            ("PS3RECOMP_ANISO".into(), self.aniso.clone()),
            ("PS3RECOMP_MSAA".into(), self.msaa.clone()),
        ];
        e.push(("PS3RECOMP_VK_FULLSCREEN".into(), if self.display_mode == "fullscreen" { "1" } else { "0" }.into()));
        // (2026-12-07) the pedestrians as the F2 menu remembers them (0 normal, 1 reduced, 2 minimal): the game sets
        // the remembered value after reading DS_PEDESTRIANS, so a player's old F2 "Reduced" undid the Low preset's
        // "Minimal" at every start
        let ped = PED_MODES.iter().position(|c| c.value == self.pedestrians).unwrap_or(1);
        e.push(("PS3_CHEAT_PEDESTRIANS".into(), ped.to_string()));
        e
    }

    /// The environment the game reads (run.sh keeps its own default for anything not set here).
    pub fn env(&self) -> Vec<(String, String)> {
        let mut e: Vec<(String, String)> = vec![
            ("KZ_FPS".into(), self.fps.clone()),
            ("PS3RECOMP_RENDER_SCALE".into(), self.resolution.clone()),
            ("PS3RECOMP_VK_PRESENT".into(), self.present.clone()),
            ("PS3RECOMP_AA".into(), self.aa.clone()),
            ("PS3RECOMP_SHADOW_RES".into(), self.shadows.clone()),
            ("PS3RECOMP_SHARPEN".into(), format!("{:.2}", self.sharpen)),
            ("PS3RECOMP_ANISO".into(), self.aniso.clone()),
        ];
        e.push(("PS3_RUMBLE".into(), self.rumble.clone()));
        // the port's version, for the game's F2 > About
        e.push(("DS_PORT_VERSION".into(), env!("CARGO_PKG_VERSION").into()));
        // always: run.sh and the packaged defaults now start from "reduced", so "normal" must be said
        e.push(("DS_PEDESTRIANS".into(), self.pedestrians.clone()));
        if self.input_mode != "both" {
            e.push(("PS3_INPUT_MODE".into(), self.input_mode.clone()));
        }
        if self.msaa != "off" {
            e.push(("PS3RECOMP_MSAA".into(), self.msaa.clone()));
        }
        if self.display_mode == "fullscreen" {
            e.push(("PS3RECOMP_VK_FULLSCREEN".into(), "1".into()));
        }
        // a setting the game's settings.ini holds is the game's to read: an environment variable would win over
        // it and undo what the player chose in the in-game menu
        let held = game_ini_keys();
        e.retain(|(k, _)| !held.contains(k));
        e
    }
}

/// The game's settings file: $XDG_CONFIG_HOME/deadsouls-port/settings.ini (the engine's in-game menu writes it).
pub fn game_ini_path() -> PathBuf {
    // Windows: %APPDATA% only, as the engine (vk_overlay.cpp); elsewhere XDG_CONFIG_HOME, then ~/.config
    #[cfg(windows)]
    let base = std::env::var_os("APPDATA").map(PathBuf::from).unwrap_or_else(|| PathBuf::from("."));
    #[cfg(not(windows))]
    let base = std::env::var_os("XDG_CONFIG_HOME").map(PathBuf::from)
        .or_else(|| std::env::var_os("HOME").map(|h| PathBuf::from(h).join(".config")))
        .unwrap_or_else(|| PathBuf::from("."));
    base.join("deadsouls-port").join("settings.ini")
}

pub fn game_ini_keys() -> Vec<String> {
    fs::read_to_string(game_ini_path()).map(|t| {
        t.lines().filter_map(|l| {
            let l = l.trim();
            if l.is_empty() || l.starts_with('#') { return None; }
            l.split_once('=').map(|(k, _)| k.trim().to_string())
        }).collect()
    }).unwrap_or_default()
}

/// (2026-12-07) DS_SKIP_LAUNCHER=1 in the game's settings file: the launcher starts the game without its window
/// (main.rs). Home's "Start directly" sets it; the game's F2 menu (Display -> Open the launcher at start) clears it.
pub fn skip_launcher() -> bool {
    game_ini_value("DS_SKIP_LAUNCHER").map(|v| v == "1").unwrap_or(false)
}
pub fn set_skip_launcher(on: bool) -> std::io::Result<()> {
    update_game_ini(&[("DS_SKIP_LAUNCHER".to_string(), if on { "1" } else { "0" }.to_string())])
}

/// One key's value in the game's settings file.
fn game_ini_value(key: &str) -> Option<String> {
    let t = fs::read_to_string(game_ini_path()).ok()?;
    t.lines().filter_map(|l| l.split_once('=')).filter(|(k, _)| k.trim() == key).last().map(|(_, v)| v.trim().to_string())
}

/// Set these keys in the game's settings file, keeping every other line as it is.
fn update_game_ini(kv: &[(String, String)]) -> std::io::Result<()> {
    let path = game_ini_path();
    let old = fs::read_to_string(&path).unwrap_or_default();
    let mut done = vec![false; kv.len()];
    let mut out = String::new();
    for line in old.lines() {
        let key = line.split_once('=').map(|(k, _)| k.trim()).unwrap_or("");
        if let Some(i) = kv.iter().position(|(k, _)| k == key) {
            out.push_str(&format!("{}={}\n", kv[i].0, kv[i].1));
            done[i] = true;
        } else {
            out.push_str(line);
            out.push('\n');
        }
    }
    for (i, (k, v)) in kv.iter().enumerate() {
        if !done[i] { out.push_str(&format!("{}={}\n", k, v)); }
    }
    if let Some(dir) = path.parent() { let _ = fs::create_dir_all(dir); }
    fs::write(path, out)
}

pub fn label_of(list: &[Choice], value: &str) -> &'static str {
    list.iter().find(|c| c.value == value).map(|c| c.label).unwrap_or("?")
}
