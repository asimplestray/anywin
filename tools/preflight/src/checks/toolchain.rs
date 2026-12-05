//! Whether the relinker and the runtime this program needs are there, and whether there is a
//! display to run it on.

use super::{Check, Context, Output};
use crate::model::Finding;
use crate::pe::Machine;

pub struct Toolchain;

impl Check for Toolchain {
    fn id(&self) -> &'static str {
        "toolchain"
    }

    fn run(&self, cx: &Context, out: &mut Output) {
        let Some(anywin) = cx.anywin else {
            out.add(
                Finding::blocker("anywin was not found")
                    .body("preflight needs the relinker to see how each function the game uses would be handled. \
                           Build it with make in the anywin folder, or point preflight at it (Settings, or --anywin PATH).")
                    .step("In the anywin folder, run: make"),
            );
            return;
        };
        if cx.anywin.is_some() && cx.runtime.is_none() {
            if cx.machine == Machine::X86 {
                out.add(
                    Finding::blocker("The 32-bit runtime is not built")
                        .body("32-bit games are linked with libanywin32.o, which make builds only when the 32-bit static C \
                               library is installed.")
                        .item(format!("missing: {}", anywin.bin.with_file_name("libanywin32.o").display()))
                        .step("Install the 32-bit C library (Arch: lib32-glibc · Debian/Ubuntu: libc6-dev-i386 · Fedora: glibc-static.i686), then run make again"),
                );
            } else {
                out.add(
                    Finding::blocker("The anywin runtime is not built")
                        .body("libanywin.o, the Windows functions anywin links into every program, is missing next to the relinker.")
                        .item(format!("missing: {}", anywin.bin.with_file_name("libanywin.o").display()))
                        .step("In the anywin folder, run: make"),
                );
            }
            return;
        }
        if let Some(err) = cx.list_error {
            out.add(
                Finding::blocker("anywin could not read the program")
                    .body("The relinker stopped while it collected the program's DLLs and imports.")
                    .item(err.to_string()),
            );
        }
        if !cx.host.display {
            out.add(Finding::info("No display found").body(
                "Neither DISPLAY nor WAYLAND_DISPLAY is set. Relinking works without one, but the game needs an X server \
                 (Xorg, or XWayland on a Wayland desktop) to open its window.",
            ));
        }
    }
}
