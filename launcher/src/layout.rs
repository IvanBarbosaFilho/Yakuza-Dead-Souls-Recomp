//! Where everything is, in the two ways the launcher runs.
//!
//! Development (no KZ_APPDIR): the kenzan-lle checkout; Play runs run.sh, which enters the
//! game's nix-shell. Bundle (the AppImage's AppRun sets KZ_APPDIR): the port's files are read-only
//! under $KZ_APPDIR/usr; the player's (kenzan.ini, the installed game, saves, logs, caches) live in
//! $XDG_DATA_HOME/deadsouls-port; Play starts KenzanRecomp itself, through the bundle's own dynamic
//! loader and libraries (KZ_LDSO / KZ_LIBPATH), with the environment run.sh would have set.

use std::fs;
use std::path::{Path, PathBuf};
use std::process::{Command, Stdio};

#[derive(Clone)]
pub struct Layout {
    /// The bundle's root (AppDir), if running from one.
    pub app: Option<PathBuf>,
    /// Writable root: kenzan.ini and game/ live here.
    pub data: PathBuf,
    /// The engine's working directory (saves under gamedata/, logs/, hdd0/ ...).
    pub work: PathBuf,
    pub exe: PathBuf,
    /// Folder with libInfamous2Game{,_60,_120}.so and EBOOT_{60,120}.elf.
    pub modules: PathBuf,
}

/// (2026-12-04) The player's folder was `kenzan-port`, the Kenzan port's own: with both ports installed they
/// shared the game, saves, settings and logs. Now `deadsouls-port`; a `kenzan-port` that holds Dead Souls
/// (its game is BLUS30826) moves there once, with the in-game menu's settings. One that holds Kenzan stays.
#[cfg(not(windows))]
fn migrate_data(share: &Path) -> PathBuf {
    let new = share.join("deadsouls-port");
    let old = share.join("kenzan-port");
    if new.exists() || !old.is_dir() {
        return new;
    }
    let sfo = crate::import::game_dir(&old).join("PS3_GAME/PARAM.SFO");
    let ours = fs::read(&sfo).map(|b| b.windows(9).any(|w| w == b"BLUS30826")).unwrap_or(false);
    if ours && fs::rename(&old, &new).is_ok() {
        let _ = fs::remove_file(new.join(".shortcut-made"));   // the menu entry made again, under the new name
        let cfg = std::env::var_os("XDG_CONFIG_HOME").map(PathBuf::from)
            .or_else(|| std::env::var_os("HOME").map(|h| PathBuf::from(h).join(".config")));
        if let Some(cfg) = cfg {
            let (from, to) = (cfg.join("kenzan-port/settings.ini"), cfg.join("deadsouls-port/settings.ini"));
            if from.is_file() && !to.exists() && fs::create_dir_all(cfg.join("deadsouls-port")).is_ok() {
                let _ = fs::copy(&from, &to);
            }
        }
    }
    new
}
#[cfg(windows)]
#[allow(dead_code)]
fn migrate_data(share: &Path) -> PathBuf {
    share.join("deadsouls-port")
}

impl Layout {
    pub fn detect(dev_root: PathBuf) -> Layout {
        // Windows: a portable folder. The launcher's own folder holds kenzan.ini, game/ and work/;
        // engine/ next to it holds KenzanRecomp.exe, SDL2.dll, the game modules and EBOOT_{60,120}.elf.
        #[cfg(windows)]
        {
            let _ = &dev_root;
            let root = std::env::current_exe()
                .ok()
                .and_then(|e| e.parent().map(|p| p.to_path_buf()))
                .unwrap_or_else(|| PathBuf::from("."));
            let eng = root.join("engine");
            let _ = fs::create_dir_all(root.join("work"));
            return Layout {
                exe: eng.join("KenzanRecomp.exe"),
                modules: eng.clone(),
                work: root.join("work"),
                data: root,
                app: Some(eng),
            };
        }
        #[allow(unreachable_code)]
        if let Ok(app) = std::env::var("KZ_APPDIR") {
            let app = PathBuf::from(app);
            let data = std::env::var("XDG_DATA_HOME")
                .map(PathBuf::from)
                .or_else(|_| std::env::var("HOME").map(|h| PathBuf::from(h).join(".local/share")))
                .unwrap_or_else(|_| PathBuf::from("."));
            let data = migrate_data(&data);
            let _ = fs::create_dir_all(data.join("work"));
            return Layout {
                exe: app.join("usr/bin/KenzanRecomp"),
                modules: app.join("usr/share/kenzan"),
                work: data.join("work"),
                data,
                app: Some(app),
            };
        }
        Layout {
            app: None,
            work: dev_root.join("work"),
            exe: dev_root.join("work/build/KenzanRecomp"),
            modules: dev_root.join("work/build"),
            data: dev_root,
        }
    }

    pub fn game(&self) -> PathBuf {
        crate::import::game_dir(&self.data)
    }

    /// The module and the executable to boot for a frame rate (30 = the shipped game).
    /// The game module and executable for a frame rate and language.
    pub fn mode(&self, fps: &str, lang: crate::lang::Lang) -> (PathBuf, PathBuf) {
        if lang == crate::lang::Lang::Jp {
            // japanese/ (downloaded), or work/jp with its modules in build/ (a dev tree)
            let d = crate::lang::jp_dir(self);
            let m = if self.app.is_some() { d.clone() } else { d.join("build") };
            #[cfg(windows)]
            let (m30, m60, m120) = ("KenzanGame.dll", "KenzanGame_60.dll", "KenzanGame_120.dll");
            #[cfg(not(windows))]
            let (m30, m60, m120) = ("libInfamous2Game.so", "libInfamous2Game_60.so", "libInfamous2Game_120.so");
            return match fps {
                "120" => (m.join(m120), d.join("EBOOT_120.elf")),
                "60" => (m.join(m60), d.join("EBOOT_60.elf")),
                _ => (m.join(m30), d.join("EBOOT.elf")),
            };
        }
        let ebootdir = if self.app.is_some() { self.modules.clone() } else { self.work.clone() };
        #[cfg(windows)]
        let (m30, m60, m120) = ("KenzanGame.dll", "KenzanGame_60.dll", "KenzanGame_120.dll");
        #[cfg(not(windows))]
        let (m30, m60, m120) = ("libInfamous2Game.so", "libInfamous2Game_60.so", "libInfamous2Game_120.so");
        match fps {
            "120" => (self.modules.join(m120), ebootdir.join("EBOOT_120.elf")),
            "60" => (self.modules.join(m60), ebootdir.join("EBOOT_60.elf")),
            _ => (self.modules.join(m30), ebootdir.join("EBOOT.elf")),
        }
    }

    /// The mods folder: one folder per mod, whose files replace the game's while playing
    /// (engine runtime/ppu/ppu_fs_loose_mods.h); the game's own files are never changed.
    pub fn mods(&self) -> PathBuf {
        self.data.join("mods")
    }

    /// The controls file (input.toml), shared with the in-game menu's Controls page.
    pub fn input_file(&self) -> PathBuf {
        self.data.join("input.toml")
    }

    pub fn saves(&self) -> PathBuf {
        self.work.join("gamedata/dev_hdd0/home/00000001/savedata")
    }

    pub fn last_log(&self) -> PathBuf {
        self.work.join("logs/last_run_err.txt")
    }

    /// The command that plays the game with `env` (the launcher's settings) applied.
    pub fn play_command(&self, fps: &str, env: &[(String, String)]) -> Result<Command, String> {
        self.game_command(fps, env, "last_run")
    }

    /// The game's command line with its logs in logs/<log>_{out,err}.txt (the shader step keeps the
    /// player's last_run_* logs).
    pub fn game_command(&self, fps: &str, env: &[(String, String)], log: &str) -> Result<Command, String> {
        let lang = crate::lang::get(&self.data);
        // English over the untouched game: the translation layer (engine ppu_fs_loose_mods.h)
        let tr = crate::lang::translation_dir(&self.data);
        let tr_env = (lang == crate::lang::Lang::En && crate::lang::has_translation(&self.data))
            .then(|| tr.display().to_string());
        let Some(app) = &self.app else {
            let mut cmd = Command::new("bash");
            cmd.arg(self.data.join("run.sh")).current_dir(&self.data);
            // the launcher runs inside its own nix-shell (GUI libraries only): run.sh must enter the
            // game's shell.nix itself, so it must not see this one as "already in a nix-shell"
            cmd.env_remove("IN_NIX_SHELL").env_remove("LD_LIBRARY_PATH");
            let _ = fs::create_dir_all(self.mods());
            cmd.env("PS3_LOOSE_MODS_DIR", self.mods());
            let _ = &tr_env;   // (Dead Souls) no translation layer: the game is in English
            for (k, v) in env {
                cmd.env(k, v);
            }
            return Ok(cmd);
        };
        let (module, eboot) = self.mode(fps, lang);
        let w = &self.work;
        for d in ["hdd0", "hdd1", "no_flash", "logs/player"] {
            fs::create_dir_all(w.join(d)).map_err(|e| e.to_string())?;
        }
        let _ = fs::remove_dir_all(w.join("hdd1/cache"));
        #[cfg(windows)]
        let cache = w.join("cache/spirv");
        #[cfg(not(windows))]
        let cache = std::env::var("XDG_CACHE_HOME")
            .map(PathBuf::from)
            .or_else(|_| std::env::var("HOME").map(|h| PathBuf::from(h).join(".cache")))
            .unwrap_or_else(|_| w.join("cache"))
            .join("deadsouls-port/spirv");
        let _ = fs::create_dir_all(&cache);
        let out = fs::File::create(w.join(format!("logs/{log}_out.txt"))).map_err(|e| e.to_string())?;
        let err = fs::File::create(w.join(format!("logs/{log}_err.txt"))).map_err(|e| e.to_string())?;
        #[cfg(windows)]
        let mut cmd = {
            use std::os::windows::process::CommandExt;
            let _ = app;
            let mut c = Command::new(&self.exe);
            c.arg(&eboot).creation_flags(0x0800_0000);   // CREATE_NO_WINDOW: no console behind the game
            c
        };
        // through the bundle's loader: its glibc and libraries, the host's GPU drivers
        #[cfg(not(windows))]
        let ldso = std::env::var("KZ_LDSO").unwrap_or_else(|_| app.join("usr/lib/glibc/ld-linux-x86-64.so.2").display().to_string());
        #[cfg(not(windows))]
        let libpath = std::env::var("KZ_LIBPATH").unwrap_or_else(|_| app.join("usr/lib").display().to_string());
        #[cfg(not(windows))]
        let mut cmd = Command::new(ldso);
        #[cfg(not(windows))]
        cmd.arg("--library-path").arg(libpath).arg(&self.exe).arg(&eboot);
        cmd.current_dir(w).stdout(Stdio::from(out)).stderr(Stdio::from(err));
        let p = |x: &Path| x.display().to_string();
        // (Dead Souls, 2026-12-02) paths and identity only: every behaviour setting comes from defaults.env,
        // generated from run.sh at packaging time (packaging/linux/build_appimage.sh, packaging/windows/
        // build_windows.sh), so the packaged game runs exactly as ./run.sh does. The verified job shapes ship
        // beside it and are copied to the player's folder once (the native job runner starts at once with them).
        let shapes = w.join("nchain_shapes.txt");
        if !shapes.exists() {
            let _ = fs::copy(self.modules.join("nchain_shapes.txt"), &shapes);
        }
        let fixed: Vec<(&str, String)> = vec![
            ("PS3_VFS_ROOT", p(&self.game())),
            ("PS3_GAME_MODULE", p(&module)),
            ("PS3_HDD0_ROOT", p(&w.join("hdd0"))),
            ("PS3_HDD1_ROOT", p(&w.join("hdd1"))),
            ("PS3_DEV_FLASH", p(&w.join("no_flash"))),
            ("PS3_TOGGLE_FILE", p(&w.join("toggles.txt"))),
            ("KZ_WATCHR_TRIGGER", p(&w.join("kzwatchr_now"))),
            ("DS_NATIVE_CHAIN_SHAPES_FILE", p(&shapes)),
            ("PS3RECOMP_VK_WINDOW", "1".into()),
            ("PS3RECOMP_SPIRV_CACHE", p(&cache)),
            ("PS3_VERBOSE", "0".into()),
            ("KZ_INI", p(&self.data.join("deadsouls.ini"))),
            ("PS3_INPUT_MAP", p(&self.input_file())),
            ("KZ_FPS", fps.to_string()),
            ("PS3_LOOSE_MODS_DIR", p(&self.mods())),
            // the in-game menu's About / Update / Display pages (engine vk_overlay_menu.inc)
            ("PS3_PORT_NAME", "Yakuza: Dead Souls PC port".into()),
            ("PS3_PORT_BY", "by IvanBarbosaFilho".into()),
            ("PS3_PORT_URL", "https://github.com/IvanBarbosaFilho/Yakuza-Dead-Souls-Recomp".into()),
            ("PS3_PORT_VERSION", format!("v{}", env!("CARGO_PKG_VERSION"))),
            ("PS3_UPDATE_BY", "launcher".into()),
            ("PS3RECOMP_VK_SHADER_SEED", p(&self.modules.join("shader_seed"))),
        ];
        let _ = fs::create_dir_all(self.mods());
        // run.sh's settings (KEY=VALUE lines), then the paths above over them
        // (a key the player set in the in-game menu stays the menu's: settings.ini, read by the engine)
        let menu_keys = crate::config::game_ini_keys();
        if let Ok(text) = fs::read_to_string(self.modules.join("defaults.env")) {
            for line in text.lines() {
                if let Some((k, v)) = line.split_once('=') {
                    if !k.is_empty() && !k.starts_with('#') && !menu_keys.iter().any(|m| m == k.trim()) {
                        cmd.env(k.trim(), v);
                    }
                }
            }
        }
        for (k, v) in fixed {
            cmd.env(k, v);
        }
        if fps == "120" {
            cmd.env("KZ_VBLANK_HZ", "120");
        }
        if let Some(t) = &tr_env {
            cmd.env("PS3_TRANSLATION_DIR", t);
        }
        for (k, v) in env {
            cmd.env(k, v);
        }
        Ok(cmd)
    }

    /// After a bundle session: keep a copy of its logs, as run.sh does.
    pub fn archive_logs(&self) {
        if self.app.is_none() {
            return;
        }
        let secs = std::time::SystemTime::now()
            .duration_since(std::time::UNIX_EPOCH)
            .map(|d| d.as_secs())
            .unwrap_or(0);
        let dir = self.work.join("logs/player");
        let _ = fs::copy(self.work.join("logs/last_run_err.txt"), dir.join(format!("{secs}-err.txt")));
        let _ = fs::copy(self.work.join("logs/last_run_out.txt"), dir.join(format!("{secs}-out.txt")));
    }
}
