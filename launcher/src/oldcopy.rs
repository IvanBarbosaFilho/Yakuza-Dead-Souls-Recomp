//! The copies a reinstall kept (install.rs move_aside: `game.old-<secs>`, `translation.old-<secs>`).
//! Once the new game passes the file check (verify.rs), the Install tab and the Home page offer to delete
//! them: each one is a whole copy of the game (about 20 GB) that nothing uses any more.

use std::fs;
use std::path::{Path, PathBuf};
use std::sync::atomic::{AtomicBool, Ordering};
use std::sync::{Arc, Mutex};
use std::time::{Duration, Instant};

#[derive(Default)]
pub struct OldCopies {
    pub found: Vec<(PathBuf, u64)>,
    scanned: Option<Instant>,
    /// the delete running in its thread, and its outcome ("" while running)
    deleting: Option<(Arc<AtomicBool>, Arc<Mutex<String>>)>,
    pub confirm: bool,
}

fn size_of(d: &Path) -> u64 {
    let mut n = 0;
    for e in fs::read_dir(d).into_iter().flatten().flatten() {
        let Ok(m) = fs::symlink_metadata(e.path()) else { continue };
        if m.is_dir() {
            n += size_of(&e.path());
        } else {
            n += m.len();
        }
    }
    n
}

/// `game.old-<digits>` / `translation.old-<digits>` folders in `root` (not links).
pub fn scan(root: &Path) -> Vec<(PathBuf, u64)> {
    let mut v = vec![];
    for e in fs::read_dir(root).into_iter().flatten().flatten() {
        let name = e.file_name().to_string_lossy().to_string();
        let Some(rest) = name.strip_prefix("game.old-").or_else(|| name.strip_prefix("translation.old-")) else { continue };
        if rest.is_empty() || !rest.bytes().all(|b| b.is_ascii_digit()) {
            continue;
        }
        let Ok(m) = fs::symlink_metadata(e.path()) else { continue };
        if m.is_dir() {
            v.push((e.path(), size_of(&e.path())));
        }
    }
    v.sort();
    v
}

pub fn gb(n: u64) -> String {
    format!("{:.1} GB", n as f64 / 1e9)
}

impl OldCopies {
    pub fn total(&self) -> u64 {
        self.found.iter().map(|x| x.1).sum()
    }

    pub fn deleting(&self) -> bool {
        self.deleting.as_ref().map(|d| !d.0.load(Ordering::Acquire)).unwrap_or(false)
    }

    /// Every frame: rescans now and then (not while deleting); returns a finished delete's message.
    pub fn poll(&mut self, root: &Path) -> Option<String> {
        let mut msg = None;
        if let Some((done, out)) = &self.deleting {
            if !done.load(Ordering::Acquire) {
                return None;
            }
            msg = Some(out.lock().map(|s| s.clone()).unwrap_or_default());
            self.deleting = None;
            self.scanned = None;
        }
        if self.scanned.map(|t| t.elapsed() > Duration::from_secs(10)).unwrap_or(true) {
            self.found = scan(root);
            self.scanned = Some(Instant::now());
            if self.found.is_empty() {
                self.confirm = false;
            }
        }
        msg
    }

    pub fn start_delete(&mut self) {
        let list: Vec<(PathBuf, u64)> = self.found.clone();
        let done = Arc::new(AtomicBool::new(false));
        let out = Arc::new(Mutex::new(String::new()));
        let (d2, o2) = (done.clone(), out.clone());
        std::thread::spawn(move || {
            let mut freed = 0u64;
            let mut errs = vec![];
            for (p, n) in &list {
                match fs::remove_dir_all(p) {
                    Ok(()) => freed += n,
                    Err(e) => errs.push(format!("{}: {e}", p.display())),
                }
            }
            let m = if errs.is_empty() {
                format!("Deleted the previous copy of the game ({} freed).", gb(freed))
            } else {
                format!("Could not delete everything ({} freed): {}", gb(freed), errs.join("; "))
            };
            if let Ok(mut g) = o2.lock() {
                *g = m;
            }
            d2.store(true, Ordering::Release);
        });
        self.deleting = Some((done, out));
        self.confirm = false;
    }
}
