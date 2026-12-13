//! Playing files: gathering them, starting playback, and the in-terminal file browser.
//! SPDX-License-Identifier: MIT
//!
//! Folders are gathered as the Mac's `eta play` does: their audio files, recursively, in name
//! order, hidden files skipped, up to 200 tracks. The Linux and Windows senders get the list over
//! their status socket (`play files`); on the Mac `eta play` hands the files to etad.

use std::path::{Path, PathBuf};

pub const MAX_TRACKS: usize = 200;

/// What the sender can decode. The Mac's etad also plays ALAC and CAF (through AudioToolbox).
pub fn audio(p: &Path) -> bool {
    let ext = p.extension().and_then(|e| e.to_str()).map(str::to_ascii_lowercase).unwrap_or_default();
    matches!(ext.as_str(), "flac" | "wav" | "wave" | "aif" | "aiff" | "aifc" | "dsf" | "dff")
        || (cfg!(target_os = "macos") && matches!(ext.as_str(), "m4a" | "alac" | "caf"))
}

fn hidden(p: &Path) -> bool {
    p.file_name().and_then(|n| n.to_str()).is_some_and(|n| n.starts_with('.'))
}

/// A folder's entries worth showing or playing: sub-folders and audio files, in name order.
pub fn entries(dir: &Path) -> Vec<PathBuf> {
    let mut v: Vec<PathBuf> = std::fs::read_dir(dir)
        .map(|rd| rd.filter_map(Result::ok).map(|e| e.path()).filter(|p| !hidden(p) && (p.is_dir() || audio(p))).collect())
        .unwrap_or_default();
    v.sort();
    v
}

/// Files as given, folders as their audio files, recursively; at most 200.
pub fn gather(paths: &[PathBuf]) -> Vec<PathBuf> {
    fn add(p: &Path, out: &mut Vec<PathBuf>) {
        if out.len() >= MAX_TRACKS {
            return;
        }
        if p.is_dir() {
            for e in entries(p) {
                add(&e, out);
            }
        } else {
            out.push(p.to_path_buf());
        }
    }
    let mut out = Vec::new();
    for p in paths {
        add(p, &mut out);
    }
    out
}

/// An absolute path as the sender should open it (Windows: no \\?\ prefix).
fn absolute(p: &Path) -> PathBuf {
    let a = std::path::absolute(p).unwrap_or_else(|_| p.to_path_buf());
    let s = a.to_string_lossy();
    match s.strip_prefix(r"\\?\") {
        Some(rest) => PathBuf::from(rest),
        None => a,
    }
}

/// Start playing `files` from track `start`. Ok: what to tell the user.
pub fn play(socket: &str, files: &[PathBuf], start: usize) -> Result<String, String> {
    if files.is_empty() {
        return Err("no audio files there (FLAC, WAV, AIFF, DSF, DFF)".into());
    }
    if cfg!(target_os = "macos") {
        // etad takes files from `eta play`, which opens them as you and passes them over XPC
        let out = std::process::Command::new("eta").arg("play").args(&files[start..]).output().map_err(|e| format!("eta play: {e}"))?;
        let text = String::from_utf8_lossy(if out.status.success() { &out.stdout } else { &out.stderr }).trim().to_string();
        return if out.status.success() { Ok(text) } else { Err(text) };
    }
    let mut cmd = format!("play files {start}");
    for f in files {
        let a = absolute(f);
        match a.to_str() {
            Some(s) if !s.contains(['\t', '\n']) => {
                cmd.push('\t');
                cmd.push_str(s);
            }
            _ => return Err(format!("can't send this file name: {}", a.display())),
        }
    }
    crate::command(socket, &cmd)?;
    let n = files.len();
    Ok(format!("playing {} of {n} track{}", start + 1, if n == 1 { "" } else { "s" }))
}

/// The file browser popup (key f): folders and audio files; Enter plays from the chosen file.
pub struct Browser {
    pub dir: PathBuf,
    pub items: Vec<PathBuf>,
    pub sel: usize,
}

impl Browser {
    pub fn open(dir: PathBuf) -> Browser {
        let items = entries(&dir);
        Browser { dir, items, sel: 0 }
    }

    /// Where the browser starts: the Music folder if there is one, else home.
    pub fn start_dir() -> PathBuf {
        let home = std::env::var_os(if cfg!(windows) { "USERPROFILE" } else { "HOME" }).map(PathBuf::from).unwrap_or_else(|| PathBuf::from("."));
        let music = home.join("Music");
        if music.is_dir() { music } else { home }
    }

    pub fn go(&mut self, dir: PathBuf) {
        let from = std::mem::replace(&mut self.dir, dir);
        self.items = entries(&self.dir);
        // going up: land on the folder we came from
        self.sel = self.items.iter().position(|p| *p == from).unwrap_or(0);
    }

    pub fn up(&mut self) {
        if let Some(parent) = self.dir.parent().map(Path::to_path_buf) {
            self.go(parent);
        }
    }

    /// Enter on the selection: a folder opens; a file gives the folder's audio files and its index.
    pub fn enter(&mut self) -> Option<(Vec<PathBuf>, usize)> {
        let p = self.items.get(self.sel)?.clone();
        if p.is_dir() {
            self.go(p);
            return None;
        }
        let files: Vec<PathBuf> = self.items.iter().filter(|p| !p.is_dir()).take(MAX_TRACKS).cloned().collect();
        let start = files.iter().position(|f| *f == p).unwrap_or(0);
        Some((files, start))
    }

    /// `a`: everything in the selected folder (or this one), recursively.
    pub fn all(&self) -> Vec<PathBuf> {
        match self.items.get(self.sel) {
            Some(p) if p.is_dir() => gather(std::slice::from_ref(p)),
            _ => gather(std::slice::from_ref(&self.dir)),
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn gathers_folders_in_name_order_and_skips_the_rest() {
        let d = std::env::temp_dir().join(format!("eta-tui-files-{}", std::process::id()));
        let _ = std::fs::remove_dir_all(&d);
        std::fs::create_dir_all(d.join("b disc")).unwrap();
        std::fs::create_dir_all(d.join(".hidden")).unwrap();
        for f in ["02 two.flac", "01 one.FLAC", "cover.jpg", ".03 hidden.flac", "b disc/01 a.dsf", ".hidden/x.wav"] {
            std::fs::write(d.join(f), b"x").unwrap();
        }
        let names: Vec<String> = gather(&[d.clone()]).iter().map(|p| p.strip_prefix(&d).unwrap().to_string_lossy().replace('\\', "/")).collect();
        assert_eq!(names, ["01 one.FLAC", "02 two.flac", "b disc/01 a.dsf"]);
        let mut b = Browser::open(d.clone());
        b.sel = 1; // "02 two.flac"
        let (files, start) = b.enter().unwrap();
        assert_eq!((files.len(), start), (2, 1));
        std::fs::remove_dir_all(&d).unwrap();
    }
}
