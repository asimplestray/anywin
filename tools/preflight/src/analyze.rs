//! Runs a full analysis of one program and collects everything into a [`Report`].

use std::collections::{BTreeSet, VecDeque};
use std::fs::File;
use std::path::{Path, PathBuf};
use std::time::{Duration, Instant};

use crate::anywin::{self, Anywin, ListOutput, Runtime, Why};
use crate::checks::{self, Context, Loose, Module};
use crate::coverage::Coverage;
use crate::dotnet;
use crate::host::Host;
use crate::model::{Finding, Fix, Severity};
use crate::pe::{self, Machine, PeInfo};
use crate::scan::{FileEntry, GameFiles, Kind};

pub struct Request {
    pub exe: PathBuf,
    /// The game folder; the exe's folder when None.
    pub root: Option<PathBuf>,
    /// Where the relinker is; searched for when None.
    pub anywin: Option<PathBuf>,
}

#[derive(Clone, Debug)]
pub enum Verdict {
    /// Problems anywin cannot work around.
    Blocked(usize),
    /// Steps the user has to take before relinking.
    Setup(usize),
    /// Ready to relink; some imported functions are missing.
    MayStop { missing: usize, total: usize },
    /// Ready to relink, nothing missing.
    Ready { total: usize },
}

impl Verdict {
    pub fn title(&self) -> &'static str {
        match self {
            Verdict::Blocked(_) => "Not expected to run",
            Verdict::Setup(_) => "Needs setup before relinking",
            Verdict::MayStop { .. } => "Can be relinked, may stop on a missing function",
            Verdict::Ready { .. } => "Ready to relink",
        }
    }

    pub fn summary(&self) -> String {
        use checks::{fmt_count, plural};
        match self {
            Verdict::Blocked(n) => format!("{} that anywin cannot work around yet. Details below.", plural(*n, "problem", "problems")),
            Verdict::Setup(n) => format!(
                "{} below. Do {} first, then check again.",
                plural(*n, "step", "steps"),
                if *n == 1 { "it" } else { "them" }
            ),
            Verdict::MayStop { missing, total } => format!(
                "{} of the {} functions it imports {} not implemented yet. A call to one returns 0: some games carry on, \
                 most stop there.",
                fmt_count(*missing),
                fmt_count(*total),
                if *missing == 1 { "is" } else { "are" }
            ),
            Verdict::Ready { total } => format!(
                "All {} imported functions are available. It can still stop on something it looks up while running, which \
                 only a test run shows.",
                fmt_count(*total)
            ),
        }
    }

    pub fn severity(&self) -> Severity {
        match self {
            Verdict::Blocked(_) => Severity::Blocker,
            Verdict::Setup(_) => Severity::Action,
            Verdict::MayStop { .. } => Severity::Warning,
            Verdict::Ready { .. } => Severity::Ok,
        }
    }
}

/// The relink command the findings add up to.
#[derive(Clone, Debug)]
pub struct RelinkCommand {
    pub program: PathBuf,
    /// Run from the exe's folder, so relative --bundle paths and the output land there.
    pub cwd: PathBuf,
    pub args: Vec<String>,
    pub output: PathBuf,
}

impl RelinkCommand {
    pub fn shell(&self) -> String {
        let mut s = format!("cd {} && {}", quote(&self.cwd.to_string_lossy()), quote(&self.program.to_string_lossy()));
        for a in &self.args {
            s.push(' ');
            s.push_str(&quote(a));
        }
        s
    }
}

/// Quotes for a POSIX shell when needed.
pub fn quote(s: &str) -> String {
    if !s.is_empty() && s.bytes().all(|c| c.is_ascii_alphanumeric() || b"-_./=+,:@%".contains(&c)) {
        s.to_string()
    } else {
        format!("'{}'", s.replace('\'', "'\\''"))
    }
}

#[derive(Clone, Debug)]
pub struct ModuleRow {
    pub name: String,
    pub why: Why,
    pub path: Option<PathBuf>,
    pub size: u64,
    pub machine: Option<Machine>,
}

pub struct Report {
    pub exe: PathBuf,
    pub root: PathBuf,
    pub findings: Vec<Finding>,
    pub facts: Vec<String>,
    pub coverage: Option<Coverage>,
    pub modules: Vec<ModuleRow>,
    /// DLLs and .pyd files of the program's word size below the exe that are not embedded.
    pub left_out: Vec<FileEntry>,
    /// What the relinker said on stderr.
    pub notes: Vec<String>,
    pub command: Option<RelinkCommand>,
    pub verdict: Verdict,
    pub anywin: Option<Anywin>,
    pub took: Duration,
}

pub fn analyze(req: &Request, progress: &dyn Fn(&str)) -> Report {
    let t0 = Instant::now();
    let exe = req.exe.canonicalize().unwrap_or_else(|_| req.exe.clone());
    let exe_dir = exe.parent().map(Path::to_path_buf).unwrap_or_default();
    let root = req
        .root
        .as_ref()
        .and_then(|r| r.canonicalize().ok())
        .filter(|r| exe.starts_with(r))
        .unwrap_or_else(|| exe_dir.clone());
    let anywin = Anywin::locate(req.anywin.as_deref());

    progress("Reading the program");
    let exe_pe = match map(&exe).and_then(|b| pe::parse(&b)) {
        Ok(p) => p,
        Err(e) => {
            let f = Finding::blocker("Not a Windows program anywin can read").body(e);
            return finish(exe, root, vec![f], Vec::new(), None, Vec::new(), Vec::new(), Vec::new(), None, anywin, t0);
        }
    };
    let machine = exe_pe.machine;

    progress("Looking through the game folder");
    let files = GameFiles::scan(&root);

    let runtime = anywin.as_ref().and_then(|a| a.runtime_for(machine)).and_then(|p| Runtime::load(p).ok());
    let host = Host::probe();
    progress("Reading the names in the game's other files");
    let apphost = dotnet::AppHost::find(&exe_dir);
    let loose = load_loose(&exe, machine, &files, apphost.as_ref());
    let can_list = anywin.is_some() && runtime.is_some() && matches!(machine, Machine::X64 | Machine::X86) && !exe_pe.is_dll && !exe_pe.is_dotnet;

    // The first pass asks the relinker with no options. When the checks then suggest options
    // (--bundle-all, --steam, ...), a second pass asks again with them, so that the modules and
    // functions shown are those of the command preflight hands out.
    let mut extra: Vec<String> = Vec::new();
    let mut pass = 0;
    let (list, list_error, modules, coverage, out) = loop {
        pass += 1;
        let mut list = None;
        let mut list_error = None;
        if let (true, Some(a)) = (can_list, &anywin) {
            progress(if pass == 1 { "Asking anywin how each import is bound" } else { "Asking again with the suggested options" });
            match anywin::run_list(a, &exe, &extra) {
                Ok(l) => list = Some(l),
                Err(e) => list_error = Some(e),
            }
        }
        progress("Reading the program's DLLs");
        let modules = load_modules(&exe, &exe_pe, &exe_dir, &files, list.as_ref(), runtime.as_ref());
        let coverage = list.as_ref().map(|l| Coverage::build(l, runtime.as_ref()));

        progress("Running checks");
        let cx = Context {
            exe_path: &exe,
            exe_dir: &exe_dir,
            exe: &exe_pe,
            machine,
            files: &files,
            modules: &modules,
            loose: &loose,
            apphost: apphost.is_some(),
            anywin: anywin.as_ref(),
            runtime: runtime.as_ref(),
            list: list.as_ref(),
            list_error: list_error.as_deref(),
            coverage: coverage.as_ref(),
            host: &host,
        };
        let out = checks::run_all(&cx);
        let opts = suggested_options(&out.findings);
        if pass == 2 || list.is_none() || opts == extra {
            break (list, list_error, modules, coverage, out);
        }
        extra = opts;
    };
    let _ = list_error;

    let rows = modules
        .iter()
        .map(|m| ModuleRow { name: m.name.clone(), why: m.why, path: m.path.clone(), size: m.size, machine: m.pe.as_ref().map(|p| p.machine) })
        .collect();
    let left_out = if list.is_some() {
        files
            .files
            .iter()
            .filter(|f| f.path.starts_with(&exe_dir) && f.machine == Some(machine) && modules.iter().all(|m| !m.name.eq_ignore_ascii_case(&f.name)))
            .filter(|f| f.kind != Kind::Exe && !loose.iter().any(|l| l.managed && l.path == f.path))
            .cloned()
            .collect()
    } else {
        Vec::new()
    };
    let notes = list.as_ref().map(|l| l.notes.clone()).unwrap_or_default();
    let command = anywin.as_ref().map(|a| relink_command(a, &exe, &out.findings));
    finish(exe, root, out.findings, out.facts, coverage, rows, left_out, notes, command, anywin, t0)
}

#[allow(clippy::too_many_arguments)]
fn finish(
    exe: PathBuf,
    root: PathBuf,
    mut findings: Vec<Finding>,
    facts: Vec<String>,
    coverage: Option<Coverage>,
    modules: Vec<ModuleRow>,
    left_out: Vec<FileEntry>,
    notes: Vec<String>,
    command: Option<RelinkCommand>,
    anywin: Option<Anywin>,
    t0: Instant,
) -> Report {
    findings.sort_by_key(|f| f.severity); // stable: checks keep their order within a severity
    let count = |s: Severity| findings.iter().filter(|f| f.severity == s).count();
    let verdict = if count(Severity::Blocker) > 0 {
        Verdict::Blocked(count(Severity::Blocker))
    } else if count(Severity::Action) > 0 {
        Verdict::Setup(count(Severity::Action))
    } else {
        let (missing, total) = coverage.as_ref().map(|c| (c.missing, c.total)).unwrap_or((0, 0));
        if missing > 0 { Verdict::MayStop { missing, total } } else { Verdict::Ready { total } }
    };
    Report { exe, root, findings, facts, coverage, modules, left_out, notes, command, verdict, anywin, took: t0.elapsed() }
}

/// The relinker options the findings ask for, each once, in the order the findings give them.
fn suggested_options(findings: &[Finding]) -> Vec<String> {
    let mut args: Vec<String> = Vec::new();
    for f in findings {
        for fix in &f.fixes {
            if let Fix::Options(opts) = fix {
                // an option with its value counts as one unit: "--bundle X" twice is one bundle
                let present = args.windows(opts.len()).any(|w| w == opts.as_slice());
                if !present {
                    args.extend(opts.iter().cloned());
                }
            }
        }
    }
    args
}

fn relink_command(anywin: &Anywin, exe: &Path, findings: &[Finding]) -> RelinkCommand {
    let mut args = suggested_options(findings);
    let name = exe.file_name().map(|n| n.to_string_lossy().into_owned()).unwrap_or_default();
    // the relinker's default output: the input without ".exe", or with ".elf" added
    let out_name = match name.len().checked_sub(4) {
        Some(n) if name[n..].eq_ignore_ascii_case(".exe") => name[..n].to_string(),
        _ => format!("{name}.elf"),
    };
    args.push(name);
    let cwd = exe.parent().map(Path::to_path_buf).unwrap_or_default();
    RelinkCommand { program: anywin.bin.clone(), output: cwd.join(out_name), cwd, args }
}

fn map(path: &Path) -> Result<memmap2::Mmap, String> {
    let f = File::open(path).map_err(|e| format!("{}: {e}", path.display()))?;
    // SAFETY: read-only map of a file nobody is expected to change while it is read
    unsafe { memmap2::Mmap::map(&f) }.map_err(|e| format!("{}: {e}", path.display()))
}

/// Files bigger than this are not read for names: no DLL of a game is that large.
const MAX_LOOSE_BYTES: u64 = 512 << 20;

/// The game folder's other DLLs, read for the names they write: every managed assembly, every other
/// DLL of the program's word size, and, for a .NET apphost, the native assets its deps.json lists. A
/// DLL that only one of these names (a managed assembly calling SDL2 by name, say) is found this
/// way, though the relinker never reads these files itself. Other EXEs are left out: each is a
/// separate program, so what it names is not what the game loads.
fn load_loose(exe: &Path, machine: Machine, files: &GameFiles, apphost: Option<&dotnet::AppHost>) -> Vec<Loose> {
    let todo: Vec<&FileEntry> = files
        .files
        .iter()
        .filter(|f| f.kind == Kind::Dll && f.machine.is_some() && f.path != exe && f.size <= MAX_LOOSE_BYTES)
        .collect();
    let read = |f: &FileEntry| -> Option<Loose> {
        let bytes = map(&f.path).ok()?;
        let info = pe::parse(&bytes).ok()?;
        if !info.is_dotnet && info.machine != machine {
            return None;
        }
        Some(Loose {
            name: f.name.clone(),
            display: f.path.file_name().map(|n| n.to_string_lossy().into_owned()).unwrap_or_default(),
            path: f.path.clone(),
            machine: Some(info.machine),
            managed: info.is_dotnet,
            refs: pe::image_refs(&bytes, Some(&info)),
        })
    };
    let threads = std::thread::available_parallelism().map(|n| n.get()).unwrap_or(4);
    let chunk = todo.len().div_ceil(threads).max(1);
    let mut out: Vec<Loose> = std::thread::scope(|s| {
        let handles: Vec<_> = todo
            .chunks(chunk)
            .map(|c| s.spawn(|| c.iter().filter_map(|&f| read(f)).collect::<Vec<_>>()))
            .collect();
        handles.into_iter().flat_map(|h| h.join().expect("file reader panicked")).collect()
    });
    if let Some(app) = apphost {
        for p in &app.deps {
            let Ok(bytes) = std::fs::read(p) else { continue };
            let display = p.file_name().map(|n| n.to_string_lossy().into_owned()).unwrap_or_default();
            out.push(Loose {
                name: display.to_ascii_lowercase(),
                display,
                path: p.clone(),
                machine: None,
                managed: false,
                refs: dotnet::deps_native_names(&bytes).into_iter().collect(),
            });
        }
    }
    out.sort_by(|a, b| a.name.cmp(&b.name).then(a.path.cmp(&b.path)));
    out
}

/// Where the relinker would take a DLL from: the exe's folder first, then anywhere below the root,
/// with the program's word size.
fn find_dll<'a>(files: &'a GameFiles, exe_dir: &Path, name: &str, machine: Machine) -> Option<&'a FileEntry> {
    files.find_in(exe_dir, name).filter(|f| f.machine == Some(machine)).or_else(|| files.find_all(name).find(|f| f.machine == Some(machine)))
}

fn load_modules(
    exe: &Path,
    exe_pe: &PeInfo,
    exe_dir: &Path,
    files: &GameFiles,
    list: Option<&ListOutput>,
    runtime: Option<&Runtime>,
) -> Vec<Module> {
    let machine = exe_pe.machine;
    let exe_name = exe.file_name().map(|n| n.to_string_lossy().into_owned()).unwrap_or_default();

    // (name, path, why) of every module, the exe first
    let mut wanted: Vec<(String, Option<PathBuf>, Why)> = vec![(exe_name, Some(exe.to_path_buf()), Why::Exe)];
    match list {
        Some(l) => {
            for m in l.modules.iter().skip(1) {
                let path = find_dll(files, exe_dir, &m.name, machine).map(|f| f.path.clone());
                wanted.push((m.name.clone(), path, m.why));
            }
        }
        None => {
            // no relinker: follow the imports through the folder
            let mut seen = BTreeSet::new();
            let mut queue: VecDeque<PeInfo> = VecDeque::from([exe_pe.clone()]);
            while let Some(pe) = queue.pop_front() {
                for dll in pe.imported_dlls() {
                    if !seen.insert(dll.clone()) || runtime.is_some_and(|r| r.provides_dll(&dll)) {
                        continue;
                    }
                    if let Some(f) = find_dll(files, exe_dir, &dll, machine) {
                        if let Ok(p) = map(&f.path).and_then(|b| pe::parse(&b)) {
                            queue.push_back(p);
                        }
                        wanted.push((f.name.clone(), Some(f.path.clone()), Why::Import));
                    }
                }
            }
        }
    }

    // parse and scan in parallel: a large game DLL takes a moment to search for names
    std::thread::scope(|s| {
        let handles: Vec<_> = wanted
            .into_iter()
            .map(|(name, path, why)| {
                s.spawn(move || {
                    let mut m = Module { name, path: path.clone(), why, size: 0, pe: None, refs: BTreeSet::new(), dxvk: false };
                    if let Some(p) = &path
                        && let Ok(bytes) = map(p) {
                            m.size = bytes.len() as u64;
                            m.pe = pe::parse(&bytes).ok();
                            m.refs = pe::image_refs(&bytes, m.pe.as_ref());
                            m.dxvk = pe::is_dxvk_build(&m.name, &m.refs, &bytes);
                        }
                    m
                })
            })
            .collect();
        handles.into_iter().map(|h| h.join().expect("module reader panicked")).collect()
    })
}
