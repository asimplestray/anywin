//! DLLs in the game folder that the relinker will not embed by itself, and the options that add them.
//!
//! The relinker embeds what the program's own file names (imports, names in its text). Two kinds
//! are left out of that:
//! - a DLL that another file of the game names: a managed assembly that calls it through
//!   P/Invoke (`SDL2`), a deps.json that lists it, or another DLL that imports it. These are the
//!   ones the user needs to act on: `--bundle FILE` for a few, `--bundle-all` for many or for a .NET
//!   apphost, whose managed code names its native libraries only while it runs;
//! - a DLL nothing names: listed for information, since a game may load a plugin by a path it builds.
//! Python's .pyd modules are loaded by path too, so a folder with them gets `--bundle-all` at once.

use super::{Check, Context, Loose, Output, join_and, plural, relative_to};
use crate::dotnet;
use crate::model::{Finding, Fix};
use crate::names::is_windows_dll;
use crate::scan::Kind;

pub struct Bundle;

/// More named DLLs than this and `--bundle-all` is suggested instead of one `--bundle` each.
const BUNDLE_EACH_UP_TO: usize = 3;

/// A DLL the game names and the relinker does not embed.
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct Named {
    /// The path as `--bundle` takes it, relative to the exe's folder.
    pub rel: String,
    /// Inside the exe's folder: `--bundle-all` reaches it. Outside, only `--bundle FILE` does.
    pub below_exe: bool,
}

/// The relinker options that embed the named DLLs. `--bundle-all` when there are many DLLs or the
/// game is a .NET apphost (and some of them are inside the exe's folder), plus one `--bundle FILE`
/// for each DLL that `--bundle-all` does not reach. `all_given`: another check already suggests
/// `--bundle-all`, so it is not repeated.
pub fn options_for(named: &[Named], apphost: bool, all_given: bool) -> Vec<Vec<String>> {
    let below = named.iter().any(|n| n.below_exe);
    let bundle_all = all_given || (below && (apphost || named.len() > BUNDLE_EACH_UP_TO));
    let mut out = Vec::new();
    if bundle_all && !all_given {
        out.push(vec!["--bundle-all".to_string()]);
    }
    for n in named {
        if bundle_all && n.below_exe {
            continue; // --bundle-all already embeds it
        }
        out.push(vec!["--bundle".to_string(), n.rel.clone()]);
    }
    out
}

/// A DLL that is a candidate for `--bundle`: a native DLL of the program's word size that the
/// relinker does not embed, that anywin does not implement itself, and that is not part of Windows,
/// of the .NET runtime, or of a set a check already explained (DXVK, anti-cheat).
fn candidate(cx: &Context, out: &Output, l: &Loose) -> bool {
    !l.managed
        && l.machine == Some(cx.machine)
        && l.name.ends_with(".dll")
        && !dotnet::is_runtime_file(&l.name)
        && !is_windows_dll(&l.name)
        && !out.claimed.contains(&l.name)
        && cx.runtime_provides(&l.name) != Some(true)
        && !cx.found_by_relinker(&l.name)
}

impl Check for Bundle {
    fn id(&self) -> &'static str {
        "bundle"
    }

    fn run(&self, cx: &Context, out: &mut Output) {
        if cx.list.is_none() {
            return;
        }
        // --bundle-all covers the exe's folder and everything below it
        let pyd: Vec<String> = cx
            .files
            .files
            .iter()
            .filter(|f| f.kind == Kind::Pyd && f.path.starts_with(cx.exe_dir) && f.machine == Some(cx.machine) && !cx.found_by_relinker(&f.name))
            .map(|f| relative_to(cx.exe_dir, &f.path))
            .collect();
        if !pyd.is_empty() {
            out.add(
                Finding::action("Relink with --bundle-all")
                    .body(format!(
                        "The folder holds {}. Python programs load them by path while running, so anywin cannot find \
                         them by reading the program; --bundle-all builds every DLL and .pyd below the exe into the output.",
                        plural(pyd.len(), "Python extension module (.pyd)", "Python extension modules (.pyd)")
                    ))
                    .items(pyd)
                    .option(&["--bundle-all"]),
            );
            return;
        }

        let all_given = Context::suggested(out, "--bundle-all");
        let named: Vec<(Named, Vec<String>)> = cx
            .loose
            .iter()
            .filter(|l| candidate(cx, out, l))
            .filter_map(|l| {
                let by = cx.named_by(&l.name);
                (!by.is_empty()).then(|| {
                    (Named { rel: relative_to(cx.exe_dir, &l.path), below_exe: l.path.starts_with(cx.exe_dir) }, by)
                })
            })
            .collect();
        let named_only: Vec<Named> = named.iter().map(|(n, _)| n.clone()).collect();
        let opts = options_for(&named_only, cx.apphost, all_given);
        if !opts.is_empty() {
            let bulk = opts.iter().any(|o| o.len() == 1 && o[0] == "--bundle-all");
            let names: Vec<String> = named.iter().map(|(n, _)| n.rel.rsplit('/').next().unwrap_or(&n.rel).to_string()).collect();
            let title = if bulk {
                "Relink with --bundle-all".to_string()
            } else {
                format!("Relink with --bundle for {}", join_and(&names))
            };
            let body = if cx.apphost {
                "This is a .NET (Core) game. Its managed code calls native libraries by name while it runs, and \
                 anywin does not embed those DLLs by itself. The names are in the managed assemblies and the \
                 deps.json next to the exe. --bundle-all embeds every native DLL below the exe into the program; the \
                 .NET assemblies stay on disk for the .NET runtime."
            } else if bulk {
                "Other files of the game name these DLLs (managed assemblies or a deps.json), and the \
                 program itself does not, so anywin leaves them out. There are many, so --bundle-all embeds every \
                 native DLL below the exe into the program."
            } else {
                "Other files of the game name these DLLs (a managed assembly or a deps.json), and the \
                 program itself does not, so anywin leaves them out. Without them the game can stop when it first \
                 uses one."
            };
            let mut f = Finding::action(title).body(body).items(named.iter().map(|(n, by)| {
                format!("{}  (named by {})", n.rel, join_and(&by.iter().take(2).cloned().collect::<Vec<_>>()))
            }));
            for o in opts {
                f = f.fix(Fix::Options(o));
            }
            out.add(f);
        }

        // DLLs nothing names: most are unused; some games load plugins by a path built at run time
        if all_given {
            return; // --bundle-all already builds every DLL below the exe in
        }
        let unused: Vec<String> = cx
            .loose
            .iter()
            .filter(|l| candidate(cx, out, l) && l.path.starts_with(cx.exe_dir) && cx.named_by(&l.name).is_empty())
            .map(|l| relative_to(cx.exe_dir, &l.path))
            .collect();
        if !unused.is_empty() {
            out.add(
                Finding::info(format!("{} not built in", plural(unused.len(), "DLL", "DLLs")))
                    .body(
                        "Nothing in the game names these, so anywin leaves them out. Most are unused; some games load \
                         plugins by a path they build while running. If the relinked game stops and ANYWIN_DEBUG=1 shows \
                         \"LoadLibrary: module not found\" for one of them, relink with --bundle FILE, or --bundle-all.",
                    )
                    .items(unused),
            );
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    fn n(rel: &str, below: bool) -> Named {
        Named { rel: rel.to_string(), below_exe: below }
    }

    fn s(v: &[&str]) -> Vec<String> {
        v.iter().map(|x| x.to_string()).collect()
    }

    #[test]
    fn nothing_named_nothing_to_suggest() {
        assert!(options_for(&[], false, false).is_empty());
        assert!(options_for(&[], true, false).is_empty());
    }

    #[test]
    fn a_few_native_dlls_get_one_bundle_each() {
        let named = [n("SDL2.dll", true), n("libSkiaSharp.dll", true)];
        assert_eq!(options_for(&named, false, false), vec![s(&["--bundle", "SDL2.dll"]), s(&["--bundle", "libSkiaSharp.dll"])]);
    }

    #[test]
    fn many_dlls_get_bundle_all() {
        let named = [n("a.dll", true), n("b.dll", true), n("c.dll", true), n("d.dll", true)];
        assert_eq!(options_for(&named, false, false), vec![s(&["--bundle-all"])]);
    }

    #[test]
    fn a_dotnet_apphost_gets_bundle_all_even_for_one_dll() {
        assert_eq!(options_for(&[n("SDL2.dll", true)], true, false), vec![s(&["--bundle-all"])]);
    }

    #[test]
    fn dlls_outside_the_exe_folder_still_need_bundle() {
        let named = [n("SDL2.dll", true), n("../shared/Galaxy64.dll", false)];
        assert_eq!(
            options_for(&named, true, false),
            vec![s(&["--bundle-all"]), s(&["--bundle", "../shared/Galaxy64.dll"])]
        );
        // only outside: --bundle-all would add nothing, so each file is named
        assert_eq!(
            options_for(&[n("../shared/a.dll", false), n("../shared/b.dll", false)], true, false),
            vec![s(&["--bundle", "../shared/a.dll"]), s(&["--bundle", "../shared/b.dll"])]
        );
    }

    #[test]
    fn an_option_already_suggested_is_not_repeated() {
        let named = [n("SDL2.dll", true), n("../x/Y.dll", false)];
        assert_eq!(options_for(&named, true, true), vec![s(&["--bundle", "../x/Y.dll"])]);
        assert!(options_for(&[n("SDL2.dll", true)], true, true).is_empty());
    }
}
