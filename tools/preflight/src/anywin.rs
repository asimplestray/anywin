//! Everything that talks to the relinker: finding it, reading which functions its runtime
//! provides, and running `anywin --list`, which is the authority on how each import is bound.

use std::env;
use std::path::{Path, PathBuf};
use std::process::Command;

use crate::names::runtime_namespace;
use crate::pe::Machine;

#[derive(Clone, Debug)]
pub struct Anywin {
    pub bin: PathBuf,
    pub rt64: Option<PathBuf>,
    pub rt32: Option<PathBuf>,
    pub steam_bridge: Option<PathBuf>,
}

impl Anywin {
    fn at(bin: PathBuf) -> Option<Anywin> {
        if !bin.is_file() {
            return None;
        }
        // absolute: the relinker is started from the game's folder
        let bin = bin.canonicalize().unwrap_or(bin);
        let dir = bin.parent()?.to_path_buf();
        let opt = |n: &str| Some(dir.join(n)).filter(|p| p.is_file());
        Some(Anywin {
            rt64: opt("libanywin.o"),
            rt32: opt("libanywin32.o"),
            steam_bridge: opt("libanywin_steam.o"),
            bin,
        })
    }

    /// The runtime object the relinker would pick for a program of this machine.
    pub fn runtime_for(&self, m: Machine) -> Option<&Path> {
        match m {
            Machine::X86 => self.rt32.as_deref(),
            _ => self.rt64.as_deref(),
        }
    }

    /// Finds the relinker: an explicit path, $ANYWIN, `anywin` or `build/anywin` in any folder above
    /// this program, this crate's source or the working directory, then `anywin` on PATH.
    pub fn locate(explicit: Option<&Path>) -> Option<Anywin> {
        if let Some(p) = explicit {
            let p = if p.is_dir() { p.join("anywin") } else { p.to_path_buf() };
            return Anywin::at(p);
        }
        if let Some(p) = env::var_os("ANYWIN")
            && let Some(a) = Anywin::at(PathBuf::from(p)) {
                return Some(a);
            }
        // next to this program first (an unpacked release), then this crate's source folder
        // (tools/preflight inside the anywin tree), then the working directory
        let mut starts = Vec::new();
        if let Ok(exe) = env::current_exe() {
            starts.push(exe);
        }
        starts.push(PathBuf::from(env!("CARGO_MANIFEST_DIR")));
        if let Ok(cwd) = env::current_dir() {
            starts.push(cwd);
        }
        for start in starts {
            for dir in start.ancestors() {
                for cand in [dir.join("build/anywin"), dir.join("anywin")] {
                    if cand.is_file() && cand.parent().is_some_and(|d| d.join("libanywin.o").is_file()) {
                        return Anywin::at(cand);
                    }
                }
            }
        }
        let path = env::var_os("PATH")?;
        env::split_paths(&path).find_map(|d| Anywin::at(d.join("anywin")))
    }
}

/// The `__aw_<namespace>_<function>` symbols a runtime object defines.
pub struct Runtime {
    symbols: Vec<String>,
}

impl Runtime {
    pub fn load(path: &Path) -> Result<Runtime, String> {
        use object::{Object, ObjectSymbol};
        let data = std::fs::read(path).map_err(|e| format!("{}: {e}", path.display()))?;
        let file = object::File::parse(&*data).map_err(|e| format!("{}: {e}", path.display()))?;
        let mut symbols: Vec<String> = file
            .symbols()
            .filter(|s| s.is_definition() && s.is_global())
            .filter_map(|s| s.name().ok())
            .filter(|n| n.starts_with("__aw_"))
            .map(str::to_owned)
            .collect();
        symbols.sort();
        symbols.dedup();
        Ok(Runtime { symbols })
    }

    /// Whether the runtime implements this DLL at all (the relinker's "system DLL" test).
    pub fn provides_dll(&self, dll: &str) -> bool {
        let prefix = format!("__aw_{}_", runtime_namespace(dll));
        let i = self.symbols.partition_point(|s| s.as_str() < prefix.as_str());
        self.symbols.get(i).is_some_and(|s| s.starts_with(&prefix))
    }
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum Why {
    Exe,
    Import,
    String,
    Bundle,
    BundleAll,
    Unknown,
}

impl Why {
    fn parse(s: &str) -> Why {
        match s {
            "exe" => Why::Exe,
            "import" => Why::Import,
            "string" => Why::String,
            "bundle" => Why::Bundle,
            "bundle-all" => Why::BundleAll,
            _ => Why::Unknown,
        }
    }

    pub fn describe(self) -> &'static str {
        match self {
            Why::Exe => "the program",
            Why::Import => "imported",
            Why::String => "named in code",
            Why::Bundle => "added with --bundle",
            Why::BundleAll => "added with --bundle-all",
            Why::Unknown => "",
        }
    }
}

#[derive(Clone, Debug)]
pub struct ListModule {
    pub name: String,
    pub why: Why,
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum Binding {
    /// Implemented by the anywin runtime.
    Runtime,
    /// Resolved to one of the program's own DLLs, embedded in the output.
    Embedded,
    /// Not implemented: linked to a stub that reports the call.
    Missing,
}

#[derive(Clone, Debug)]
pub struct ListImport {
    pub importer: String,
    pub dll: String,
    pub func: String,
    pub binding: Binding,
    /// Set when the import could not be resolved at all (a missing export, a broken forwarder).
    pub error: Option<String>,
}

#[derive(Clone, Debug, Default)]
pub struct ListOutput {
    pub modules: Vec<ListModule>,
    pub imports: Vec<ListImport>,
    /// What the relinker printed on stderr (notes about skipped files and so on).
    pub notes: Vec<String>,
}

/// Runs `anywin --list` on the program and parses its report.
pub fn run_list(anywin: &Anywin, exe: &Path, extra: &[String]) -> Result<ListOutput, String> {
    // from the exe's folder, where relative --bundle paths start
    let out = Command::new(&anywin.bin)
        .current_dir(exe.parent().unwrap_or(Path::new(".")))
        .arg("--list")
        .args(extra)
        .arg(exe)
        .output()
        .map_err(|e| format!("could not start {}: {e}", anywin.bin.display()))?;
    let stderr = String::from_utf8_lossy(&out.stderr);
    if !out.status.success() {
        let msg = stderr.trim().trim_start_matches("anywin: ");
        return Err(if msg.is_empty() { format!("anywin --list failed ({})", out.status) } else { msg.to_string() });
    }
    let mut list = parse_list(&String::from_utf8_lossy(&out.stdout));
    list.notes = stderr.lines().map(|l| l.trim_start_matches("anywin: ").to_string()).filter(|l| !l.is_empty()).collect();
    Ok(list)
}

/// The `--list` format (tool/anywin.c, print_list):
///   `exe  NAME  WHY  base=0x.. size=0x..[ static]` and `dll  ...` for modules,
///   `# imports of NAME` before each module's imports (only when there are DLLs),
///   `ok|emb|MISS  DLL  FUNC[  (error)]` for each import,
///   `pinv ok|MISS  ASSEMBLY  DLL  FUNC` for each P/Invoke of a managed assembly (the assembly is
///   the importer; it may contain spaces, DLL and FUNC never do), then `# managed P/Invokes: ...`.
pub fn parse_list(text: &str) -> ListOutput {
    let mut out = ListOutput::default();
    let mut importer = String::new();
    for line in text.lines() {
        if let Some(name) = line.strip_prefix("# imports of ") {
            importer = name.trim().to_string();
            continue;
        }
        let (tag, rest) = match line.split_once(' ') {
            Some(p) => p,
            None => continue,
        };
        match tag {
            "exe" | "dll" => {
                // the name may contain spaces: take WHY as the last word before " base="
                let Some(b) = rest.rfind(" base=") else { continue };
                let head = rest[..b].trim();
                let (name, why) = match head.rsplit_once(char::is_whitespace) {
                    Some((n, w)) => (n.trim(), w),
                    None => (head, ""),
                };
                if tag == "exe" && importer.is_empty() {
                    importer = name.to_string();
                }
                out.modules.push(ListModule { name: name.to_string(), why: Why::parse(why) });
            }
            "pinv" => out.imports.extend(parse_pinvoke(rest)),
            "ok" | "emb" | "MISS" => {
                let mut words = rest.split_whitespace();
                let (Some(dll), Some(func)) = (words.next(), words.next()) else { continue };
                let tail = words.collect::<Vec<_>>().join(" ");
                let error = tail.strip_prefix('(').and_then(|t| t.strip_suffix(')')).map(str::to_string);
                out.imports.push(ListImport {
                    importer: importer.clone(),
                    dll: dll.to_string(),
                    func: func.to_string(),
                    binding: match tag {
                        "ok" => Binding::Runtime,
                        "emb" => Binding::Embedded,
                        _ => Binding::Missing,
                    },
                    error,
                });
            }
            _ => {}
        }
    }
    out
}

/// The rest of a `pinv STATUS ASSEMBLY DLL FUNC` line: the last two words are the DLL and the
/// function, what precedes them (after the status) is the assembly's name.
fn parse_pinvoke(rest: &str) -> Option<ListImport> {
    let (status, rest) = rest.trim_start().split_once(char::is_whitespace)?;
    let (head, func) = rest.trim().rsplit_once(char::is_whitespace)?;
    let (assembly, dll) = head.trim_end().rsplit_once(char::is_whitespace)?;
    Some(ListImport {
        importer: assembly.trim().to_string(),
        dll: dll.to_string(),
        func: func.to_string(),
        binding: if status == "ok" { Binding::Runtime } else { Binding::Missing },
        error: None,
    })
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn parses_modules_and_imports() {
        let text = "\
exe  My Game.exe                  exe         base=0x140000000 size=0x39000
dll  d3d11.dll                    string      base=0x359050000 size=0x755000 static
# imports of My Game.exe
ok   KERNEL32.dll                 GetLastError
MISS d3d9.dll                     Direct3DCreate9
# imports of d3d11.dll
emb  dxgi.dll                     CreateDXGIFactory
MISS foo.dll                      Bar  (no export Bar in foo.dll)
";
        let l = parse_list(text);
        assert_eq!(l.modules.len(), 2);
        assert_eq!(l.modules[0].name, "My Game.exe");
        assert_eq!(l.modules[1].why, Why::String);
        assert_eq!(l.imports.len(), 4);
        assert_eq!(l.imports[0].importer, "My Game.exe");
        assert_eq!(l.imports[1].binding, Binding::Missing);
        assert_eq!(l.imports[2].importer, "d3d11.dll");
        assert_eq!(l.imports[3].error.as_deref(), Some("no export Bar in foo.dll"));
    }

    #[test]
    fn single_module_has_no_header() {
        let l = parse_list("exe  todo.exe  exe  base=0x1 size=0x2\nok   USER32.dll  MessageBoxA\n");
        assert_eq!(l.imports[0].importer, "todo.exe");
    }

    #[test]
    fn parses_managed_pinvokes_as_imports_of_their_assembly() {
        let text = "\
exe  Game.exe                     exe         base=0x140000000 size=0x39000
# imports of Game.exe
ok   KERNEL32.dll                 GetLastError
pinv ok   System.Private.CoreLib.dll   kernel32.dll   GetThreadIOPendingFlag
pinv MISS System.Private.CoreLib.dll   ntdll.dll      NtQueryDirectoryFile
pinv MISS My Managed Lib.dll           advapi32.dll   LsaClose
# managed P/Invokes: 3 (2 not implemented), from 2 managed assemblies
";
        let l = parse_list(text);
        assert_eq!(l.modules.len(), 1);
        assert_eq!(l.imports.len(), 4);
        let p = &l.imports[1];
        let want = ("System.Private.CoreLib.dll", "kernel32.dll", "GetThreadIOPendingFlag");
        assert_eq!((p.importer.as_str(), p.dll.as_str(), p.func.as_str()), want);
        assert_eq!(p.binding, Binding::Runtime);
        assert_eq!(l.imports[2].binding, Binding::Missing);
        assert_eq!(l.imports[2].func, "NtQueryDirectoryFile");
        assert_eq!(l.imports[3].importer, "My Managed Lib.dll");
        assert_eq!(l.imports[3].dll, "advapi32.dll");
        assert_eq!(l.imports[3].func, "LsaClose");
        // the native import keeps its own importer
        assert_eq!(l.imports[0].importer, "Game.exe");
    }

    #[test]
    fn damaged_pinvoke_line_is_skipped() {
        let l = parse_list("pinv ok   Lib.dll\npinv\n");
        assert!(l.imports.is_empty());
    }
}
