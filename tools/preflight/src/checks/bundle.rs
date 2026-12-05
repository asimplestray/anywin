//! DLLs in the game folder that the relinker will not embed because nothing names them: the
//! modules a program loads by a path it builds at run time.

use super::{Check, Context, Output, plural};
use crate::model::Finding;
use crate::scan::Kind;

pub struct Bundle;

impl Check for Bundle {
    fn id(&self) -> &'static str {
        "bundle"
    }

    fn run(&self, cx: &Context, out: &mut Output) {
        if cx.list.is_none() {
            return;
        }
        // --bundle-all covers the exe's folder and everything below it
        let below = cx
            .files
            .files
            .iter()
            .filter(|f| f.path.starts_with(cx.exe_dir) && f.machine == Some(cx.machine) && !cx.found_by_relinker(&f.name));
        let (pyd, dll): (Vec<_>, Vec<_>) = below.partition(|f| f.kind == Kind::Pyd);
        let rel = |f: &crate::scan::FileEntry| super::relative_to(cx.exe_dir, &f.path);

        if !pyd.is_empty() {
            out.add(
                Finding::action("Relink with --bundle-all")
                    .body(format!(
                        "The folder holds {}. Python programs load them by path while running, so anywin cannot find \
                         them by reading the program; --bundle-all builds every DLL and .pyd below the exe into the output.",
                        plural(pyd.len(), "Python extension module (.pyd)", "Python extension modules (.pyd)")
                    ))
                    .items(pyd.iter().map(|f| rel(f)))
                    .option(&["--bundle-all"]),
            );
            return;
        }

        if Context::suggested(out, "--bundle-all") {
            return; // another check already builds every DLL in
        }
        let unused: Vec<String> = dll
            .iter()
            .filter(|f| f.kind == Kind::Dll && !out.claimed.contains(&f.name))
            .map(|f| rel(f))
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
