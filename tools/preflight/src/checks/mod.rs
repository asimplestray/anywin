//! The checks. Each one looks at the program from one angle and reports findings.
//!
//! To add a check: write a type that implements [`Check`] in a new file of this folder and list it
//! in [`registry`]. A check reads the [`Context`] (the program, its modules, the game folder, the
//! relinker's report, the host) and writes to the [`Output`]. Checks run in the order of the
//! registry; `functions` runs last so that DLLs an earlier check already explained (for example
//! the Direct3D DLLs DXVK provides) are not reported twice.

use std::collections::{BTreeSet, HashSet};
use std::path::{Path, PathBuf};

use crate::anywin::{Anywin, ListOutput, Runtime, Why};
use crate::coverage::Coverage;
use crate::host::Host;
use crate::model::Finding;
use crate::names::dll_file_name;
use crate::pe::{Machine, PeInfo};
use crate::scan::GameFiles;

mod anticheat;
mod audio;
mod bundle;
mod engine;
mod functions;
mod graphics;
pub use graphics::DXVK_DLLS;
mod input;
mod program;
mod steam;
mod toolchain;

pub trait Check: Send + Sync {
    /// Short stable id, shown next to findings in the text report.
    fn id(&self) -> &'static str;
    fn run(&self, cx: &Context, out: &mut Output);
}

pub fn registry() -> Vec<Box<dyn Check>> {
    vec![
        Box::new(program::Program),
        Box::new(toolchain::Toolchain),
        Box::new(graphics::Graphics),
        Box::new(steam::Steam),
        Box::new(anticheat::AntiCheat),
        Box::new(audio::Audio),
        Box::new(input::Input),
        Box::new(engine::Engine),
        Box::new(bundle::Bundle),
        Box::new(functions::Functions),
    ]
}

/// A DLL of the game folder that is not one of the modules: a managed assembly, another DLL of the
/// program's word size, or the native assets a .NET deps.json lists. It is read for the names it
/// writes (DLLs it imports, names in its text, the libraries a managed assembly calls by name). A
/// managed assembly or a deps.json names what the game loads; another native DLL only names what it
/// might load (see `Context::named_by`).
#[derive(Clone, Debug)]
pub struct Loose {
    /// Lower-case file name.
    pub name: String,
    /// The file name as it is on disk.
    pub display: String,
    pub path: PathBuf,
    /// None for a deps.json, which is not a PE image.
    pub machine: Option<Machine>,
    pub managed: bool,
    /// Lower-case DLL names the file refers to (see `pe::image_refs`).
    pub refs: BTreeSet<String>,
}

/// One module of the program: the exe, or a DLL that will be embedded in the output.
#[derive(Clone, Debug)]
pub struct Module {
    pub name: String,
    pub path: Option<PathBuf>,
    pub why: Why,
    pub size: u64,
    pub pe: Option<PeInfo>,
    /// DLL names written as text inside it (lower case).
    pub refs: BTreeSet<String>,
    /// One of DXVK's DLLs (see `pe::is_dxvk_build`).
    pub dxvk: bool,
}

#[derive(Clone, Copy, Debug, PartialEq, Eq, PartialOrd, Ord)]
pub enum Use {
    /// The DLL is only named as text: the module may load it at run time.
    Text,
    /// The module imports from the DLL.
    Import,
}

impl Module {
    pub fn file_name(&self) -> String {
        self.name.to_ascii_lowercase()
    }

    /// How this module uses a DLL, if at all.
    pub fn uses(&self, dll: &str) -> Option<Use> {
        let dll = dll_file_name(dll);
        if self.pe.as_ref().is_some_and(|pe| pe.imports.iter().any(|i| i.dll.eq_ignore_ascii_case(&dll))) {
            Some(Use::Import)
        } else if self.refs.contains(&dll) {
            Some(Use::Text)
        } else {
            None
        }
    }
}

pub struct Context<'a> {
    pub exe_path: &'a Path,
    pub exe_dir: &'a Path,
    pub exe: &'a PeInfo,
    pub machine: Machine,
    pub files: &'a GameFiles,
    /// The exe first, then every DLL that goes into the output.
    pub modules: &'a [Module],
    /// The other files of the game folder (see `Loose`).
    pub loose: &'a [Loose],
    /// The folder is a .NET (Core) game: a native apphost with its runtime files next to it.
    pub apphost: bool,
    pub anywin: Option<&'a Anywin>,
    pub runtime: Option<&'a Runtime>,
    pub list: Option<&'a ListOutput>,
    /// Why `anywin --list` could not run, when it could not.
    pub list_error: Option<&'a str>,
    pub coverage: Option<&'a Coverage>,
    pub host: &'a Host,
}

impl Context<'_> {
    pub fn exe_name(&self) -> String {
        self.exe_path.file_name().map(|n| n.to_string_lossy().into_owned()).unwrap_or_default()
    }

    /// The exe's folder relative to the game folder, for messages ("next to the exe, in bin/").
    pub fn exe_dir_rel(&self) -> String {
        match self.exe_dir.strip_prefix(&self.files.root) {
            Ok(p) if p.as_os_str().is_empty() => "the game folder".to_string(),
            Ok(p) => format!("{}/", p.display()),
            Err(_) => self.exe_dir.display().to_string(),
        }
    }

    /// The strongest use any module makes of a DLL, skipping modules for which `skip` is true.
    pub fn use_of(&self, dll: &str, skip: impl Fn(&Module) -> bool) -> Option<Use> {
        self.modules.iter().filter(|m| !skip(m)).filter_map(|m| m.uses(dll)).max()
    }

    /// The files that name this DLL, besides itself: the modules (an import, a name in the text), and
    /// the managed assemblies and deps.json of the game folder (a P/Invoke library, a native asset).
    /// Native DLLs of the folder that are not modules are not evidence: a DLL that names another is
    /// often a plugin or a tool's build, not part of what the program loads.
    pub fn named_by(&self, dll: &str) -> Vec<String> {
        let dll = dll_file_name(dll);
        let mut v: Vec<String> = self
            .modules
            .iter()
            .filter(|m| m.file_name() != dll && m.uses(&dll).is_some())
            .map(|m| m.name.clone())
            .chain(
                self.loose
                    .iter()
                    .filter(|l| l.name != dll && (l.managed || l.machine.is_none()) && l.refs.contains(&dll))
                    .map(|l| l.display.clone()),
            )
            .collect();
        v.sort();
        v.dedup();
        v
    }

    /// Whether the anywin runtime implements this DLL; None when the runtime could not be read.
    pub fn runtime_provides(&self, dll: &str) -> Option<bool> {
        self.runtime.map(|r| r.provides_dll(dll))
    }

    pub fn module(&self, name: &str) -> Option<&Module> {
        self.modules.iter().find(|m| m.name.eq_ignore_ascii_case(name))
    }

    /// Whether the relinker embeds this DLL on its own, because the program names it: true for an
    /// imported or named module, false for one only there through --bundle or --bundle-all. Checks
    /// that suggest those options test this, so that their advice holds on the pass that already
    /// uses them.
    pub fn found_by_relinker(&self, name: &str) -> bool {
        self.module(name).is_some_and(|m| !matches!(m.why, Why::Bundle | Why::BundleAll))
    }

    /// Whether some finding so far asks for this relinker option.
    pub fn suggested(out: &Output, option: &str) -> bool {
        out.findings.iter().flat_map(|f| &f.fixes).any(|x| matches!(x, crate::model::Fix::Options(o) if o.iter().any(|a| a == option)))
    }
}

#[derive(Default)]
pub struct Output {
    pub findings: Vec<Finding>,
    /// DLL file names (lower case) a check has explained; `functions` leaves them out.
    pub claimed: HashSet<String>,
    /// Short facts for the summary line: "Direct3D 11 via DXVK", "Steam".
    pub facts: Vec<String>,
    current: &'static str,
}

impl Output {
    pub fn add(&mut self, mut f: Finding) {
        f.check = self.current;
        self.findings.push(f);
    }

    pub fn claim(&mut self, dll: &str) {
        self.claimed.insert(dll_file_name(dll));
    }

    pub fn fact(&mut self, fact: impl Into<String>) {
        let fact = fact.into();
        if !self.facts.contains(&fact) {
            self.facts.push(fact);
        }
    }
}

pub fn run_all(cx: &Context) -> Output {
    let mut out = Output::default();
    for check in registry() {
        out.current = check.id();
        check.run(cx, &mut out);
    }
    out
}

/// "a, b and c"
pub fn join_and(items: &[String]) -> String {
    match items.len() {
        0 => String::new(),
        1 => items[0].clone(),
        n => format!("{} and {}", items[..n - 1].join(", "), items[n - 1]),
    }
}

/// "1 function" / "3 functions"
pub fn plural(n: usize, one: &str, many: &str) -> String {
    format!("{} {}", fmt_count(n), if n == 1 { one } else { many })
}

pub fn fmt_count(n: usize) -> String {
    let s = n.to_string();
    let mut out = String::new();
    for (i, c) in s.chars().enumerate() {
        if i > 0 && (s.len() - i).is_multiple_of(3) {
            out.push(',');
        }
        out.push(c);
    }
    out
}

/// `path` as seen from `dir` ("EasyAntiCheat/x.dll", "../EasyAntiCheat/x.dll"), the form
/// `--bundle` takes when the relinker runs in `dir`.
pub fn relative_to(dir: &Path, path: &Path) -> String {
    let a: Vec<_> = dir.components().collect();
    let b: Vec<_> = path.components().collect();
    let common = a.iter().zip(&b).take_while(|(x, y)| x == y).count();
    if common == 0 {
        return path.display().to_string();
    }
    let mut parts: Vec<String> = vec!["..".to_string(); a.len() - common];
    parts.extend(b[common..].iter().map(|c| c.as_os_str().to_string_lossy().into_owned()));
    parts.join("/")
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn relative_paths() {
        let d = Path::new("/g/gamedata/bin");
        assert_eq!(relative_to(d, Path::new("/g/gamedata/bin/EAC/x.dll")), "EAC/x.dll");
        assert_eq!(relative_to(d, Path::new("/g/gamedata/EAC/x.dll")), "../EAC/x.dll");
        assert_eq!(join_and(&["a".into(), "b".into(), "c".into()]), "a, b and c");
        assert_eq!(fmt_count(1234567), "1,234,567");
    }
}
