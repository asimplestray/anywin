//! Walks a game folder: which DLLs, Python modules and executables it holds, and which of the
//! executables is most likely the game itself.

use std::fs;
use std::path::{Path, PathBuf};

use crate::pe::{self, Machine};

const MAX_DEPTH: usize = 7;
const MAX_ENTRIES: usize = 50_000;

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum Kind {
    Dll,
    Pyd,
    Exe,
}

#[derive(Clone, Debug)]
pub struct FileEntry {
    pub path: PathBuf,
    /// Path relative to the scanned root, with '/' separators.
    pub rel: String,
    /// Lower-case file name.
    pub name: String,
    pub kind: Kind,
    pub size: u64,
    /// None when the file is not a PE image.
    pub machine: Option<Machine>,
    pub pe_is_dll: bool,
}

#[derive(Clone, Debug, Default)]
pub struct GameFiles {
    pub root: PathBuf,
    pub files: Vec<FileEntry>,
    /// Lower-case names of every folder below the root.
    pub dirs: Vec<String>,
    pub truncated: bool,
}

impl GameFiles {
    pub fn scan(root: &Path) -> GameFiles {
        let mut g = GameFiles { root: root.to_path_buf(), ..Default::default() };
        let mut count = 0;
        walk(root, root, 0, &mut g, &mut count);
        g.files.sort_by(|a, b| a.rel.cmp(&b.rel));
        g
    }

    pub fn find_in<'a>(&'a self, dir: &Path, name: &str) -> Option<&'a FileEntry> {
        let name = name.to_ascii_lowercase();
        self.files.iter().find(|f| f.name == name && f.path.parent() == Some(dir))
    }

    /// Every file with this name, anywhere below the root.
    pub fn find_all<'a>(&'a self, name: &str) -> impl Iterator<Item = &'a FileEntry> + 'a {
        let name = name.to_ascii_lowercase();
        self.files.iter().filter(move |f| f.name == name)
    }

    pub fn executables(&self) -> Vec<ExeCandidate> {
        let root_name = self.root.file_name().map(|n| simplify(&n.to_string_lossy())).unwrap_or_default();
        let mut out: Vec<ExeCandidate> = self
            .files
            .iter()
            .filter(|f| f.kind == Kind::Exe && f.machine.is_some() && !f.pe_is_dll)
            .map(|f| ExeCandidate { score: score(f, &root_name), file: f.clone() })
            .collect();
        out.sort_by(|a, b| b.score.cmp(&a.score).then(a.file.rel.cmp(&b.file.rel)));
        out
    }
}

fn walk(root: &Path, dir: &Path, depth: usize, g: &mut GameFiles, count: &mut usize) {
    let Ok(rd) = fs::read_dir(dir) else { return };
    let mut subdirs = Vec::new();
    for e in rd.flatten() {
        *count += 1;
        if *count > MAX_ENTRIES {
            g.truncated = true;
            return;
        }
        let path = e.path();
        let Ok(ft) = e.file_type() else { continue };
        let name = e.file_name().to_string_lossy().to_ascii_lowercase();
        if ft.is_dir() {
            if name.starts_with('.') {
                continue; // .git, .cache and the like hold no part of the game
            }
            g.dirs.push(name);
            subdirs.push(path);
            continue;
        }
        let kind = if name.ends_with(".dll") {
            Kind::Dll
        } else if name.ends_with(".pyd") {
            Kind::Pyd
        } else if name.ends_with(".exe") {
            Kind::Exe
        } else {
            continue;
        };
        let size = e.metadata().map(|m| m.len()).unwrap_or(0);
        let q = pe::quick_machine(&path);
        let rel = path.strip_prefix(root).unwrap_or(&path).to_string_lossy().replace('\\', "/");
        g.files.push(FileEntry { rel, name, kind, size, machine: q.map(|q| q.0), pe_is_dll: q.is_some_and(|q| q.1), path });
    }
    if depth < MAX_DEPTH {
        for d in subdirs {
            walk(root, &d, depth + 1, g, count);
        }
    }
}

#[derive(Clone, Debug)]
pub struct ExeCandidate {
    pub file: FileEntry,
    pub score: i64,
}

impl ExeCandidate {
    /// Helpers that ship with games and are never the game: installers, crash reporters,
    /// anti-cheat services, redistributable setups.
    pub fn is_helper(&self) -> bool {
        is_helper_name(&self.file.name)
    }
}

fn is_helper_name(name: &str) -> bool {
    const HELPERS: &[&str] = &[
        "unins", "setup", "install", "redist", "vcredist", "vc_redist", "dxsetup", "dxwebsetup", "crash", "report",
        "easyanticheat", "beservice", "battleye", "uplay", "upc", "ubisoftconnect", "steamerrorreporter", "dotnet",
        "physx", "oalinst", "touchup", "cleanup", "uninstall", "updater", "update", "helper", "cefprocess", "subprocess",
        "unitycrashhandler", "ue4prereq", "prereq", "dxwebsetup", "quicksfv",
    ];
    HELPERS.iter().any(|h| name.contains(h))
}

fn simplify(s: &str) -> String {
    s.chars().filter(|c| c.is_ascii_alphanumeric()).collect::<String>().to_ascii_lowercase()
}

/// Higher is more likely the game: shipping builds of engines, names that match the folder,
/// big binaries, short paths; helpers sink to the bottom.
fn score(f: &FileEntry, root_name: &str) -> i64 {
    let mut s: i64 = 0;
    let stem = f.name.trim_end_matches(".exe");
    if is_helper_name(&f.name) {
        s -= 1000;
    }
    if stem.ends_with("-shipping") || stem.ends_with("_shipping") {
        s += 400;
    }
    let simple = simplify(stem);
    if !simple.is_empty() && !root_name.is_empty() && (root_name.contains(&simple) || simple.contains(root_name)) {
        s += 300;
    }
    if stem.contains("launcher") {
        s -= 150;
    }
    // size: a log scale, so a 60 MB game beats a 2 MB launcher without size dominating everything
    s += ((f.size.max(1) as f64).log2() * 12.0) as i64;
    s -= 25 * f.rel.matches('/').count() as i64;
    s
}

#[cfg(test)]
mod tests {
    use super::*;

    fn entry(rel: &str, size: u64) -> FileEntry {
        let name = rel.rsplit('/').next().unwrap().to_ascii_lowercase();
        FileEntry {
            path: PathBuf::from(rel),
            rel: rel.into(),
            name,
            kind: Kind::Exe,
            size,
            machine: Some(Machine::X64),
            pe_is_dll: false,
        }
    }

    #[test]
    fn ranks_the_game_above_helpers() {
        let root = "farcry5";
        let game = score(&entry("bin/FarCry5.exe", 300_000), root);
        let eac = score(&entry("bin/EasyAntiCheat/EasyAntiCheat_Setup.exe", 800_000), root);
        let redist = score(&entry("_CommonRedist/vc_redist.x64.exe", 15_000_000), root);
        assert!(game > eac && game > redist);
        let ue = score(&entry("Game/Binaries/Win64/Game-Win64-Shipping.exe", 90_000_000), "mygame");
        let stub = score(&entry("MyGame.exe", 300_000), "mygame");
        assert!(ue > stub);
    }
}
