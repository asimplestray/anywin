//! Game engines whose way of loading their own parts the relinker cannot follow by reading the
//! program. Each entry names the engine's marker DLL and the modules it loads by path.

use super::{Check, Context, Output, join_and};
use crate::model::Finding;

pub struct Engine;

struct Known {
    name: &'static str,
    /// A module of the program that identifies the engine.
    marker: &'static str,
    /// Modules the engine loads by a path it builds while running.
    by_path: &'static [&'static str],
    why: &'static str,
}

const ENGINES: &[Known] = &[Known {
    name: "Unity",
    marker: "unityplayer.dll",
    by_path: &["mono-2.0-bdwgc.dll", "mono-2.0-sgen.dll", "mono.dll", "gameassembly.dll"],
    why: "Unity loads its scripting runtime (Mono, or GameAssembly.dll for IL2CPP builds) and its native plugins from \
          paths it builds while running.",
}];

impl Check for Engine {
    fn id(&self) -> &'static str {
        "engine"
    }

    fn run(&self, cx: &Context, out: &mut Output) {
        if cx.list.is_none() {
            return;
        }
        for e in ENGINES {
            if cx.module(e.marker).is_none() {
                continue;
            }
            out.fact(e.name);
            let left_out: Vec<String> = e
                .by_path
                .iter()
                .filter(|n| !cx.found_by_relinker(n))
                .filter(|n| cx.files.find_all(n).any(|f| f.machine == Some(cx.machine) && f.path.starts_with(cx.exe_dir)))
                .map(|s| s.to_string())
                .collect();
            if left_out.is_empty() {
                continue;
            }
            out.add(
                Finding::action(format!("{} game: relink with --bundle-all", e.name))
                    .body(format!(
                        "{} Nothing in the game names {}, so anywin leaves {} out unless --bundle-all builds every DLL \
                         below the exe into the program.",
                        e.why,
                        join_and(&left_out),
                        if left_out.len() == 1 { "it" } else { "them" }
                    ))
                    .option(&["--bundle-all"]),
            );
        }
    }
}
