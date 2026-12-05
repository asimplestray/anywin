//! Anti-cheat systems: they expect a real Windows kernel, so protected online play does not work.

use super::{Check, Context, Output};
use crate::model::Finding;
use crate::pe::Machine;

pub struct AntiCheat;

struct Signature {
    name: &'static str,
    /// Lower-case folder names or file names that mark it.
    marks: &'static [&'static str],
    /// The client DLL a game loads from a path it builds at run time, which the relinker cannot
    /// see: (64-bit name, 32-bit name).
    client: Option<(&'static str, &'static str)>,
}

const SIGNATURES: &[Signature] = &[
    Signature {
        name: "Easy Anti-Cheat",
        marks: &["easyanticheat", "easyanticheat_x64.dll", "easyanticheat_x86.dll", "easyanticheat_eos_setup.exe"],
        client: Some(("easyanticheat_x64.dll", "easyanticheat_x86.dll")),
    },
    Signature { name: "BattlEye", marks: &["battleye", "beclient_x64.dll", "beclient.dll", "beservice_x64.exe"], client: None },
    Signature { name: "EA Anti-Cheat", marks: &["eaanticheat", "eaanticheat.gameservicelauncher.exe"], client: None },
    Signature { name: "nProtect GameGuard", marks: &["gameguard", "gamemon.des"], client: None },
    Signature { name: "XIGNCODE3", marks: &["xigncode", "x3.xem"], client: None },
    Signature { name: "PunkBuster", marks: &["pbsvc.exe", "pbcl.dll"], client: None },
];

impl Check for AntiCheat {
    fn id(&self) -> &'static str {
        "anticheat"
    }

    fn run(&self, cx: &Context, out: &mut Output) {
        for sig in SIGNATURES {
            let found = cx.files.dirs.iter().any(|d| sig.marks.contains(&d.as_str()))
                || cx.files.files.iter().any(|f| sig.marks.contains(&f.name.as_str()));
            if !found {
                continue;
            }
            out.fact(format!("{} (offline only)", sig.name));
            out.add(Finding::warning(format!("{} found", sig.name)).body(format!(
                "Anti-cheat software expects a real Windows kernel, which anywin does not have. Online modes protected by {} \
                 will not work. Single-player and offline modes can.",
                sig.name
            )));
            let Some((c64, c32)) = sig.client else { continue };
            let client = if cx.machine == Machine::X86 { c32 } else { c64 };
            out.claim(client);
            if cx.found_by_relinker(client) {
                continue;
            }
            let Some(file) = cx.files.find_all(client).find(|f| f.machine == Some(cx.machine)) else { continue };
            let rel = super::relative_to(cx.exe_dir, &file.path);
            out.add(
                Finding::action(format!("Bundle the {} client", sig.name))
                    .body(format!(
                        "Games that ship {} load its client DLL from a path they build while running, so anywin cannot find \
                         it by reading the game. Without it, such games usually close at start. Bundle it explicitly.",
                        sig.name
                    ))
                    .item(rel.clone())
                    .option(&["--bundle", &rel]),
            );
        }
    }
}
