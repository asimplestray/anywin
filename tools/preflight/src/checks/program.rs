//! What kind of program this is: word size, GUI or console, native or .NET.

use super::{Check, Context, Output};
use crate::model::Finding;
use crate::pe::Machine;

pub struct Program;

impl Check for Program {
    fn id(&self) -> &'static str {
        "program"
    }

    fn run(&self, cx: &Context, out: &mut Output) {
        let pe = cx.exe;
        if pe.is_dll {
            out.add(
                Finding::blocker("This file is a DLL, not the game")
                    .body("Pick the game's .exe. A DLL is a part the game loads; anywin finds those by itself."),
            );
            return;
        }
        match pe.machine {
            Machine::X64 | Machine::X86 => {}
            m => {
                out.add(
                    Finding::blocker(format!("Built for {m}"))
                        .body("anywin relinks x86 programs, 64-bit (x86-64) and 32-bit (x86). This one is built for another processor."),
                );
                return;
            }
        }
        if pe.is_dotnet {
            out.add(
                Finding::blocker("A .NET program")
                    .body("This exe holds .NET code (C#, XNA, MonoGame, FNA and similar), which runs on a virtual machine \
                           instead of the processor. anywin relinks native machine code only, so it cannot run it."),
            );
            return;
        }
        let kind = match pe.subsystem {
            3 => "console",
            2 => "windowed",
            _ => "native",
        };
        out.fact(pe.machine.bits());
        out.add(Finding::ok(format!("{} Windows program", pe.machine.bits())).body(format!(
            "A {kind} program for {} processors. anywin relinks it into a Linux program of the same kind{}.",
            pe.machine,
            if pe.machine == Machine::X86 { " (an i386 ELF)" } else { "" }
        )));
    }
}
