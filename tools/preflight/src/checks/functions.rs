//! The functions the program imports: how many anywin provides, and what is missing.

use super::{Check, Context, Output, fmt_count, plural};
use crate::anywin::Binding;
use crate::coverage::{Group, GroupKind};
use crate::model::Finding;
use crate::names::{dll_file_name, is_redistributable, is_windows_dll};

pub struct Functions;

impl Check for Functions {
    fn id(&self) -> &'static str {
        "functions"
    }

    fn run(&self, cx: &Context, out: &mut Output) {
        let Some(cov) = cx.coverage else { return };
        let claimed = |g: &Group| out.claimed.contains(&g.key) || g.imported_as.iter().any(|d| out.claimed.contains(&dll_file_name(d)));

        let mut findings = Vec::new();
        let explained: usize = cov.groups.iter().filter(|g| claimed(g)).map(|g| g.missing).sum();
        let mut stray_missing = 0;
        let mut stray_items = Vec::new();
        for g in cov.groups.iter().filter(|g| g.missing > 0) {
            if claimed(g) {
                continue;
            }
            match g.kind {
                GroupKind::Absent if !is_windows_dll(&g.key) => findings.push(
                    Finding::action(format!("{} is missing", g.key))
                        .body(format!(
                            "The game imports {} from {}, but the file is not in the game folder. It is a part of the game, \
                             not of Windows: copy it from the original installation, next to {} ({} build).",
                            plural(g.funcs.len(), "function", "functions"),
                            g.key,
                            cx.exe_name(),
                            cx.machine.bits()
                        ))
                        .items(importers(g)),
                ),
                GroupKind::Absent if is_redistributable(&g.key) => findings.push(
                    Finding::warning(format!("{} is not available", g.key))
                        .body(format!(
                            "A DirectX or Visual C++ redistributable part that anywin does not implement. Games usually \
                             install it with a setup program; a copy of the {} build next to the exe may work.",
                            cx.machine.bits()
                        ))
                        .items(missing_names(g, 12)),
                ),
                GroupKind::Absent => findings.push(
                    Finding::warning(format!("{} is not implemented", g.label()))
                        .body(format!(
                            "A part of Windows that anywin does not implement yet. The game imports {} from it; each call \
                             returns 0, which most programs do not survive.",
                            plural(g.funcs.len(), "function", "functions")
                        ))
                        .items(missing_names(g, 12)),
                ),
                GroupKind::Game => findings.push(
                    Finding::warning(format!("{} does not match what the game expects", g.key))
                        .body("The game's own DLL lacks functions the game imports from it, usually because a file comes \
                               from another version of the game.")
                        .items(g.funcs.iter().filter(|f| f.binding == Binding::Missing).take(12).map(|f| {
                            f.error.clone().unwrap_or_else(|| f.name.clone())
                        })),
                ),
                GroupKind::Runtime => {
                    stray_missing += g.missing;
                    stray_items.extend(
                        g.funcs.iter().filter(|f| f.binding == Binding::Missing).map(|f| format!("{}!{}", g.key, f.name)),
                    );
                }
            }
        }
        if stray_missing > 0 {
            findings.push(
                Finding::warning(format!("{} not implemented yet", plural(stray_missing, "function", "functions")))
                    .body(
                        "anywin implements these DLLs, but not every function the game takes from them. A call to a missing \
                         one returns 0: some programs carry on, most stop there. ANYWIN_DEBUG=1 shows which one was \
                         called. The Functions tab has the full list.",
                    )
                    .items(stray_items),
            );
        }

        if findings.is_empty() {
            let (title, lead) = if explained > 0 {
                (
                    "Every other imported function is available",
                    format!("Apart from {} covered above: ", plural(explained, "function", "functions")),
                )
            } else {
                ("Every imported function is available", String::new())
            };
            let split = if cov.embedded == 0 {
                "all from anywin".to_string()
            } else {
                format!("{} from anywin and {} from the game's own DLLs", fmt_count(cov.runtime), fmt_count(cov.embedded))
            };
            out.add(Finding::ok(title).body(format!(
                "{lead}{} functions, {split}. The game can still stop on something it looks up while running \
                 (GetProcAddress, COM objects), which no file check can see.",
                fmt_count(cov.total - explained),
            )));
        }
        for f in findings {
            out.add(f);
        }
    }
}

fn importers(g: &Group) -> Vec<String> {
    let mut v: Vec<String> = g.funcs.iter().flat_map(|f| f.importers.iter().cloned()).collect();
    v.sort();
    v.dedup();
    v.into_iter().map(|m| format!("imported by {m}")).collect()
}

fn missing_names(g: &Group, n: usize) -> Vec<String> {
    let mut v: Vec<String> = g.funcs.iter().filter(|f| f.binding == Binding::Missing).take(n).map(|f| f.name.clone()).collect();
    if g.missing > n {
        v.push(format!("and {} more", g.missing - n));
    }
    v
}
