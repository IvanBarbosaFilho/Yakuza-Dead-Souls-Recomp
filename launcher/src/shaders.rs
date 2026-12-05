//! The shader step: after the install (or on demand), the game runs once without a window and only
//! builds the pipelines of the shader seed (engine vk_pipe_async.inc, PS3RECOMP_VK_PREWARM_ONLY), so
//! the first session does not compile them while it plays. The engine rewrites a small progress file
//! ("<done> <total> <state>"); a "<file>.stop" file makes it stop early, keeping what it built.

use crate::layout::Layout;
use std::fs;
use std::path::PathBuf;
use std::process::Child;
use std::time::{Duration, Instant};

pub struct ShaderJob {
    child: Option<Child>,
    progress: PathBuf,
    started: Instant,
    /// the first progress line: the game booted and the prewarm began
    first: Option<(Instant, u64)>,
    stop_at: Option<Instant>,
    pub done: u64,
    pub total: u64,
    /// 0 building, 1 finished, 2 stopped (the engine's state)
    pub state: i32,
    /// set when the process ended: the line to show
    pub ended: Option<(bool, String)>,
}

impl ShaderJob {
    pub fn start(lay: &Layout, fps: &str, env: &[(String, String)]) -> Result<ShaderJob, String> {
        let progress = lay.work.join("logs/shader_step.txt");
        let _ = fs::create_dir_all(lay.work.join("logs"));
        let _ = fs::remove_file(&progress);
        let _ = fs::remove_file(stop_file(&progress));
        let mut env: Vec<(String, String)> = env.to_vec();
        for (k, v) in [
            ("PS3RECOMP_VK_WINDOW", "0".to_string()),
            ("PS3RECOMP_VK_PREWARM_ONLY", "1".to_string()),
            ("PS3RECOMP_VK_PREWARM_PROGRESS", progress.display().to_string()),
            ("PS3_AUDIO_MUTE", "1".to_string()),
        ] {
            env.push((k.to_string(), v));
        }
        let mut cmd = lay.game_command(fps, &env, "shader_step")?;
        let child = cmd.spawn().map_err(|e| format!("could not start the game: {e}"))?;
        Ok(ShaderJob {
            child: Some(child),
            progress,
            started: Instant::now(),
            first: None,
            stop_at: None,
            done: 0,
            total: 0,
            state: 0,
            ended: None,
        })
    }

    pub fn running(&self) -> bool {
        self.ended.is_none()
    }

    pub fn stopping(&self) -> bool {
        self.stop_at.is_some() && self.running()
    }

    /// Stop early: the engine finishes the pipelines being built, saves and ends.
    pub fn stop(&mut self) {
        if self.stop_at.is_none() {
            let _ = fs::write(stop_file(&self.progress), b"stop");
            self.stop_at = Some(Instant::now());
        }
    }

    pub fn poll(&mut self) {
        if !self.running() {
            return;
        }
        if let Ok(t) = fs::read_to_string(&self.progress) {
            let v: Vec<&str> = t.split_whitespace().collect();
            if v.len() == 3 {
                if let (Ok(d), Ok(n), Ok(s)) = (v[0].parse::<u64>(), v[1].parse::<u64>(), v[2].parse::<i32>()) {
                    self.done = d;
                    self.total = n;
                    self.state = s;
                    if self.first.is_none() {
                        self.first = Some((Instant::now(), d));
                    }
                }
            }
        }
        // the game never got to its first pipeline, or does not end after a stop: end it here
        let stuck = (self.first.is_none() && self.started.elapsed() > Duration::from_secs(180))
            || self.stop_at.map(|t| t.elapsed() > Duration::from_secs(40)).unwrap_or(false);
        let Some(c) = self.child.as_mut() else { return };
        if stuck {
            let _ = c.kill();
        }
        if let Ok(Some(st)) = c.try_wait() {
            self.child = None;
            let _ = fs::remove_file(stop_file(&self.progress));
            self.ended = Some(match self.state {
                1 => (true, format!("Shaders ready: {} pipelines compiled.", self.total)),
                2 => (true, format!("Stopped at {} of {}: the rest compiles while you play.", self.done, self.total)),
                _ if self.stop_at.is_some() => (true, "Skipped: the shaders compile while you play.".into()),
                _ => (false, format!("The shader step ended early ({st}). The shaders compile while you play; \
                                      logs/shader_step_err.txt has the details.")),
            });
        }
    }

    pub fn frac(&self) -> f32 {
        if self.total == 0 { 0.0 } else { (self.done as f32 / self.total as f32).min(1.0) }
    }

    /// "Compiling shaders: N of M (about K min left)", or the boot line before the first progress.
    pub fn line(&self) -> String {
        if self.stopping() {
            return "Stopping: saving what was compiled…".into();
        }
        let Some((t0, d0)) = self.first else {
            return "Starting the game in the background (no window)…".into();
        };
        let mut s = format!("Compiling shaders: {} of {}", self.done, self.total);
        let secs = t0.elapsed().as_secs_f64();
        let got = self.done.saturating_sub(d0) as f64;
        if secs > 5.0 && got > 0.0 && self.total > self.done {
            let left = (self.total - self.done) as f64 * secs / got;
            s += &if left < 90.0 { format!(" (about {:.0} s left)", left.max(1.0)) } else { format!(" (about {:.0} min left)", left / 60.0) };
        }
        s
    }
}

impl Drop for ShaderJob {
    /// the launcher closing: the step stops (and saves) on its own
    fn drop(&mut self) {
        if self.child.is_some() {
            let _ = fs::write(stop_file(&self.progress), b"stop");
        }
    }
}

fn stop_file(p: &PathBuf) -> PathBuf {
    let mut s = p.clone().into_os_string();
    s.push(".stop");
    PathBuf::from(s)
}
