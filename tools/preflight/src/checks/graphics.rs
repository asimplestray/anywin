//! Which graphics API the game draws with, and whether what that API needs is in place:
//! DXVK's DLLs for Direct3D, the host's Vulkan or OpenGL libraries.

use std::path::Path;

use super::{Check, Context, Module, Output, Use, join_and};
use crate::host::package_hint;
use crate::model::{Finding, Fix};
use crate::names::dll_file_name;
use crate::pe::{self, Machine};

pub struct Graphics;

pub const DXVK_RELEASES: &str = "https://github.com/doitsujin/dxvk/releases";

/// A Direct3D version: the DLL names a game uses for it, and the DLLs DXVK must provide.
struct Api {
    label: &'static str,
    uses: &'static [&'static str],
    dxvk: &'static [&'static str],
}

/// In order of preference when a game only names its renderers as text and imports none.
const APIS: &[Api] = &[
    Api { label: "Direct3D 11", uses: &["d3d11.dll", "dxgi.dll"], dxvk: &["d3d11.dll", "dxgi.dll"] },
    Api { label: "Direct3D 9", uses: &["d3d9.dll"], dxvk: &["d3d9.dll"] },
    Api { label: "Direct3D 10", uses: &["d3d10.dll", "d3d10_1.dll", "d3d10core.dll"], dxvk: &["d3d10core.dll", "d3d11.dll", "dxgi.dll"] },
    Api { label: "Direct3D 8", uses: &["d3d8.dll"], dxvk: &["d3d8.dll", "d3d9.dll"] },
];

/// Every DLL a DXVK release can provide.
pub const DXVK_DLLS: &[&str] = &["d3d8.dll", "d3d9.dll", "d3d10core.dll", "d3d11.dll", "dxgi.dll"];

/// Windowing libraries that a game ships and that name several renderers: SDL2 names Direct3D 9, 11,
/// Vulkan and OpenGL, and which one it draws with is set up at run time, not by the game's code. For
/// Direct3D and Vulkan only their imports count; their text does not. For OpenGL the text counts:
/// SDL2 loads opengl32.dll by name (it does not import it), and that is the game's OpenGL use.
const MIDDLEWARE: &[&str] = &["sdl2.dll", "sdl3.dll", "glfw3.dll", "glfw.dll"];

/// How the program uses a DLL: through its modules (the exe, its DLLs, the ones anywin embeds) and
/// its managed code, which is the game's own. `middleware_text`: whether a name in the text of a
/// middleware library counts (see `MIDDLEWARE`).
fn game_use(cx: &Context, dll: &str, middleware_text: bool) -> Option<Use> {
    let dll = dll_file_name(dll);
    let from_modules = cx.modules.iter().filter(|m| !is_dxvk(m)).filter_map(|m| {
        let u = m.uses(&dll)?;
        let middleware = MIDDLEWARE.contains(&m.file_name().as_str());
        (u == Use::Import || middleware_text || !middleware).then_some(u)
    });
    let from_managed = cx.loose.iter().filter(|l| l.managed && l.refs.contains(&dll)).map(|_| Use::Text);
    from_modules.chain(from_managed).max()
}

/// DXVK's DLLs translate to Vulkan (or sit on another DXVK DLL that does); a Microsoft copy, or a
/// wrapper like an overlay or a post-processing injector, does not.
fn is_dxvk(m: &Module) -> bool {
    DXVK_DLLS.contains(&m.file_name().as_str()) && m.dxvk
}

enum State {
    Ok,
    Missing,
    WrongMachine(Machine),
    NotDxvk,
}

fn state_of(dir: &Path, cx: &Context, dll: &str) -> State {
    let Some(f) = cx.files.find_in(dir, dll) else { return State::Missing };
    match f.machine {
        Some(m) if m != cx.machine => return State::WrongMachine(m),
        None => return State::NotDxvk,
        _ => {}
    }
    // the DLL is in the module list when anywin will embed it; otherwise read it here
    let dxvk = match cx.module(dll) {
        Some(m) if m.path.as_deref() == Some(f.path.as_path()) => m.dxvk,
        _ => std::fs::read(&f.path).map(|b| pe::is_dxvk_build(dll, &pe::dll_refs(&b), &b)).unwrap_or(false),
    };
    if dxvk { State::Ok } else { State::NotDxvk }
}

impl Check for Graphics {
    fn id(&self) -> &'static str {
        "graphics"
    }

    fn run(&self, cx: &Context, out: &mut Output) {
        for d in DXVK_DLLS.iter().chain(&["d3d12.dll", "d3d10.dll", "d3d10_1.dll"]) {
            out.claim(d);
        }
        let renderer = |dll: &str| game_use(cx, dll, false);
        let api_use = |api: &Api| api.uses.iter().filter_map(|d| renderer(d)).max();

        // Direct3D 12: a game that only has a D3D12 renderer cannot run; one that also has a
        // D3D11 renderer only names d3d12.dll as an option
        let d3d12 = renderer("d3d12.dll");
        let d3d11_import = renderer("d3d11.dll") == Some(Use::Import);
        if d3d12 == Some(Use::Import) && !d3d11_import {
            out.add(
                Finding::blocker("Draws with Direct3D 12")
                    .body("anywin runs Direct3D through DXVK, which covers Direct3D 8 to 11. Direct3D 12 is not supported yet."),
            );
            out.fact("Direct3D 12");
            return;
        }

        let mut required: Vec<&Api> = APIS.iter().filter(|a| api_use(a) == Some(Use::Import)).collect();
        let mut optional: Vec<&Api> = Vec::new();
        let named: Vec<&Api> = APIS.iter().filter(|a| api_use(a) == Some(Use::Text)).collect();
        if required.is_empty() {
            // only names as text, as engines with several renderers do: the first one is the default
            if let Some((first, rest)) = named.split_first() {
                required.push(first);
                optional.extend(rest);
            }
        } else {
            optional = named;
        }
        if d3d12.is_some() {
            out.add(Finding::info("Can also use Direct3D 12").body(
                "The game names d3d12.dll as well. anywin does not support Direct3D 12: if the game has a renderer setting, \
                 keep it on Direct3D 11.",
            ));
        }

        if !required.is_empty() {
            self.direct3d(cx, out, &required, &optional);
        }

        // Vulkan, directly or through DXVK
        let vulkan_direct = renderer("vulkan-1.dll") == Some(Use::Import);
        if vulkan_direct || !required.is_empty() {
            if vulkan_direct {
                out.fact("Vulkan");
            }
            self.host_libs(cx, out, "Vulkan", &["libvulkan.so.1", "libxcb.so.1"]);
            if !vulkan_driver_present() {
                out.add(Finding::warning("No Vulkan driver found").body(
                    "No Vulkan driver description was found in /usr/share/vulkan/icd.d or /etc/vulkan/icd.d. Install the \
                     Vulkan driver for your GPU (Mesa's RADV or ANV, or the NVIDIA driver).",
                ));
            }
        }

        // OpenGL: imported by the game itself (an engine that only names opengl32.dll as one of
        // several renderers does not count when it draws with Direct3D)
        let gl = game_use(cx, "opengl32.dll", true);
        if gl == Some(Use::Import) || (gl.is_some() && required.is_empty()) {
            let f = if required.is_empty() {
                out.fact("OpenGL");
                Finding::info("Draws with OpenGL")
            } else {
                Finding::info("Links OpenGL as well")
            };
            out.add(f.body(
                "A module of the game imports or names opengl32.dll (a windowing library such as SDL2 names it and loads \
                 it by name), so the relinked game uses the system's OpenGL library (libGL). It is then not a fully \
                 static file, and needs the GPU driver installed on the machine it runs on.",
            ));
            self.host_libs(cx, out, "OpenGL", &["libGL.so.1", "libX11.so.6"]);
        }
    }
}

impl Graphics {
    fn direct3d(&self, cx: &Context, out: &mut Output, required: &[&Api], optional: &[&Api]) {
        let exe_dir = cx.exe_dir;
        let mut need: Vec<&str> = Vec::new();
        for api in required {
            for d in api.dxvk {
                if !need.contains(d) {
                    need.push(d);
                }
            }
        }
        let mut extra: Vec<&str> = Vec::new();
        for api in optional {
            for d in api.dxvk {
                if !need.contains(d) && !extra.contains(d) {
                    extra.push(d);
                }
            }
        }

        let mut extra_missing = Vec::new();
        let mut extra_items = Vec::new();
        for d in &extra {
            let why = match state_of(exe_dir, cx, d) {
                State::Ok => continue,
                State::Missing => format!("{d}: not in {}", cx.exe_dir_rel()),
                State::WrongMachine(m) => format!("{d}: the {} build is there, this game needs the {} one", m.bits(), cx.machine.bits()),
                State::NotDxvk => format!("{d}: not a DXVK build"),
            };
            extra_missing.push(d.to_string());
            extra_items.push(why);
        }
        let labels: Vec<String> = required.iter().map(|a| a.label.to_string()).collect();
        let api_text = join_and(&labels);
        let mut problems = Vec::new();
        let mut to_copy = Vec::new();
        let mut not_dxvk = Vec::new();
        for d in &need {
            match state_of(exe_dir, cx, d) {
                State::Ok => {}
                State::Missing => {
                    problems.push(format!("{d}: not in {}", cx.exe_dir_rel()));
                    to_copy.push(d.to_string());
                }
                State::WrongMachine(m) => {
                    problems.push(format!("{d}: the {} build is there, this game needs the {} one", m.bits(), cx.machine.bits()));
                    to_copy.push(d.to_string());
                }
                State::NotDxvk => not_dxvk.push(d.to_string()),
            }
        }

        let folder = cx.machine.dxvk_folder();
        let names: Vec<String> = need.iter().map(|s| s.to_string()).collect();
        if problems.is_empty() && not_dxvk.is_empty() {
            for api in required {
                out.fact(format!("{} via DXVK", api.label));
            }
            // name every DXVK DLL in place with --bundle: anywin usually finds them by itself (by
            // import, or by the name written in the code), but a name built at run time escapes
            // that, and an extra --bundle of an embedded DLL changes nothing
            let mut bundle: Vec<String> = need.iter().map(|d| d.to_string()).collect();
            bundle.extend(extra.iter().filter(|d| matches!(state_of(exe_dir, cx, d), State::Ok)).map(|d| d.to_string()));
            bundle.retain(|d| cx.runtime_provides(d) != Some(true));
            let mut f = Finding::ok(format!("{api_text} goes through DXVK")).body(format!(
                "DXVK's {} ({}) {} next to the exe. anywin builds {} into the program, named with --bundle, and the \
                 game draws through Vulkan.",
                join_and(&bundle),
                cx.machine.bits(),
                if bundle.len() == 1 { "is" } else { "are" },
                if bundle.len() == 1 { "it" } else { "them" },
            ));
            for d in &bundle {
                f = f.option(&["--bundle", d]);
            }
            out.add(f);
        } else {
            for api in required {
                out.fact(api.label);
            }
            if !problems.is_empty() {
                out.add(
                    Finding::action(format!("Needs DXVK for {api_text}"))
                        .body(format!(
                            "anywin runs Direct3D through DXVK, which turns it into Vulkan. Put DXVK's {} next to {} before \
                             relinking: {} built into the program. Without {} the game finds no renderer and usually \
                             closes without a message.",
                            join_and(&names),
                            cx.exe_name(),
                            if names.len() == 1 { "it is" } else { "they are" },
                            if names.len() == 1 { "it" } else { "them" },
                        ))
                        .items(problems)
                        .link("DXVK releases", DXVK_RELEASES)
                        .step(format!(
                            "From the DXVK archive, copy {} from its {folder} folder into {}",
                            join_and(&to_copy),
                            cx.exe_dir_rel()
                        ))
                        .fix(Fix::CopyDxvk {
                            // the recommended extras come along: one download, one copy
                            dlls: to_copy.iter().chain(&extra_missing).cloned().collect(),
                            machine: cx.machine,
                            dest: exe_dir.to_path_buf(),
                        }),
                );
            }
            if !not_dxvk.is_empty() {
                out.add(
                    Finding::warning("A Direct3D DLL next to the game is not DXVK")
                        .body("These files do not use Vulkan, so they are not DXVK: they may be Microsoft's own copies, an \
                               overlay or a post-processing injector. anywin needs DXVK's build here.")
                        .items(not_dxvk.iter().map(|d| format!("{d}: not a DXVK build")))
                        .fix(Fix::CopyDxvk { dlls: not_dxvk.clone(), machine: cx.machine, dest: exe_dir.to_path_buf() }),
                );
            }
        }

        // DLLs the game names as text but does not import: recommended, since a game can probe
        // them at start-up and stop when the load fails
        if !extra_missing.is_empty() {
            let labels: Vec<String> = optional.iter().map(|a| a.label.to_string()).collect();
            out.add(
                Finding::warning(format!("DXVK's {} recommended too", join_and(&extra_missing)))
                    .body(format!(
                        "The game also names {} in its code ({}). Games often load these at start-up to check the system, \
                         and stop when the load fails. The files come in the same DXVK archive.",
                        join_and(&extra_missing),
                        join_and(&labels)
                    ))
                    .items(extra_items)
                    .fix(Fix::CopyDxvk { dlls: extra_missing, machine: cx.machine, dest: exe_dir.to_path_buf() }),
            );
        }
    }

    fn host_libs(&self, cx: &Context, out: &mut Output, what: &str, libs: &[&str]) {
        let missing: Vec<&str> = libs.iter().copied().filter(|l| !cx.host.has(l, cx.machine)).collect();
        if missing.is_empty() {
            return;
        }
        let mut f = Finding::action(format!("{what} libraries missing on this system")).body(format!(
            "The relinked game loads {} from the system when it starts ({}). Install them for {} programs.",
            join_and(&missing.iter().map(|s| s.to_string()).collect::<Vec<_>>()),
            what,
            cx.machine.bits()
        ));
        for l in &missing {
            f = f.item(format!("{l}  ({})", package_hint(l, cx.machine)));
        }
        out.add(f);
    }
}

fn vulkan_driver_present() -> bool {
    ["/usr/share/vulkan/icd.d", "/etc/vulkan/icd.d"]
        .iter()
        .any(|d| std::fs::read_dir(d).is_ok_and(|mut r| r.next().is_some()))
}
