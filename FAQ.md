# FAQ

Short answers to the questions that come up most. Each one is explained in more depth in the
[README](README.md).

## Is anywin a Wine wrapper?

No. Wine is a PE loader and a compatibility layer: at run time it loads the `.exe`, maps Windows
DLLs and reimplements Windows behavior while the program runs. anywin does that work once, at build
time. It reads the PE, places and relocates the program's code and the DLLs next to it, binds every
import to `__aw_<dll>_<function>` in the runtime, and links the result into one ELF together with
`libanywin.o`.

Nothing from Wine is used or required: no Wine code, no `wineserver`, no `WINEPREFIX`, no PE loader
at run time. The Win32 implementation in `runtime/` is anywin's own C code, talking to Linux and X11
directly. The only DLLs bundled are the ones that ship with the program.

## When should I use this over Wine?

Use anywin when:

- you want one self-contained ELF: no prefix, no setup, no install, instant startup;
- memory, idle CPU or disk space matter (low-end machines, handhelds, several instances at once);
- you already have the program's `.exe` and DLLs and just want to run them natively.

Check `build/anywin --list app.exe` first: it reports which imports are implemented. Coverage is
about 10.6% of Win32 ([details](docs/COVERAGE.md)), so most programs will still stop at an
unimplemented function.

Stay on Wine or Proton when:

- the program's imports are not covered yet;
- it needs something that is not there yet: game controllers, XAudio2, IME, anti-cheat, Direct3D 9
  or 10 without DXVK, installers or a full Windows desktop;
- you want a drop-in launcher with no per-program step: anywin is one relink per program, and you
  relink again when the program or its DLLs change.

## It runs but nothing happens. What should I check?

Run it with `ANYWIN_DEBUG=1`: a failed `LoadLibrary` is the usual reason for a silent exit. A DLL
the program loads by a path it builds at run time is not bundled automatically; add it with
`--bundle` (do not reach for `--bundle-all` first, it stops at non-relinkable DLLs). Direct3D 11
games also need DXVK's `d3d11.dll` and `dxgi.dll` next to the exe before relinking. The step-by-step
is in [If a program does not start](README.md#if-a-program-does-not-start).

## Is it faster than Wine or Proton?

**Against Wine: yes for startup, memory, CPU at idle and disk size.** There is no wineserver, no
prefix, no system Windows DLLs loaded and usually a single process. Plain compute is about the same:
the program is the same native x86-64 code either way, though the runtime's `malloc` (glibc's) and
`%f` formatting beat Wine's. D3D11 through DXVK, medians of 5 runs (details in the
[README](README.md#performance)); the general `todo.exe` and CPU baseline is in
[BENCHMARK.md](docs/BENCHMARK.md):

| | anywin | Wine 11.23 |
|---|---|---|
| Time to first frame | **242 ms** | 987 ms |
| CPU per 1000-draw frame | **0.82 ms** | 0.97 ms |
| CPU at vsync | **3.2 %** | 5.5 % |
| RSS / PSS | **276 / 186 MB** | 714 / 359 MB |
| Processes | **1** | 9 |
| On disk | **16.6 MB**, one ELF | ~968 MB (Wine + prefix + files) |

Wine's on-disk side is exe + DLLs (13.5 MB) + Wine (560 MB) + 395 MB prefix. Frame rate is the same
in the D3D11 test (display-capped on both sides); the difference is the CPU and memory spent getting
there. Not measured: a real game, D3D9/D3D10, other GPUs and drivers.

**Against Proton: no benchmark yet, so no claim.** Proton is Wine plus DXVK/VKD3D and Steam
plumbing. Direct3D through DXVK uses the same rendering stack on both sides, so any gain would come
from the same place as against Wine (no loader, no prefix, fewer processes), but this has not been
measured and no number is claimed. There is also no Steam integration: a relinked program is a normal
Linux program you launch yourself.

## Is it really 100% static?

Almost. **Ordinary console and GUI programs: yes**, the output is a single static ELF. No libc at
run time, no `dlopen`, no X11 or font libraries: X11 goes through a hand-written wire-protocol
client and text through a small TrueType rasterizer.

**The exceptions are graphics and sound**, because the GPU driver and the audio server exist only as
host shared libraries:

- **OpenGL programs** link against the system glibc and `dlopen` `libGL`, `libX11` and
  `libpulse-simple` at run time.
- **Vulkan programs**, including Direct3D 9/10/11 through DXVK, `dlopen` `libvulkan.so.1` and
  `libxcb.so.1`.
- **Sound** goes through `libpulse-simple`, so audio exists only in a dynamically linked program.
  A `--static` relink has no audio device.

`--static` still forces a pure static ELF; OpenGL then fails cleanly. Making everything except
graphics static is an explicit project goal; the current exceptions, their measured cost and the
plan to shrink them are in [AGENTS.md](AGENTS.md#dynamic-exceptions).

## Does it run 32-bit programs?

Yes. A 32-bit (PE32) exe and its 32-bit DLLs are relinked into a 32-bit (i386) Linux ELF, linked with
a second build of the runtime (`build/libanywin32.o`). It is still a static ELF: nothing else is
needed to run it, not even 32-bit libraries on the host (the kernel must run 32-bit programs:
`CONFIG_IA32_EMULATION`, on by default in the common distributions). To build the x86 runtime, install the
32-bit static C library (see the README's requirements); `make` builds it when it finds it.

Vulkan and Direct3D through DXVK work for 32-bit programs too (DXVK's unmodified `x32` DLLs): a 32-bit
program lays out 64-bit structure members differently from the host's 32-bit libvulkan, so the runtime
converts the structures it passes (and wraps the callbacks), which is why those programs are linked
dynamically like the 64-bit ones, with the host's 32-bit `libvulkan.so.1`, `libxcb.so.1` and glibc. Not offered
to a 32-bit program: the ray tracing extensions, `VK_EXT_descriptor_buffer` and a few others whose
structures the converter does not handle (DXVK falls back to descriptor sets).

MSVC C++ exception handling (`__CxxFrameHandler3` catch blocks and destructors, RTTI,
`std::exception_ptr`, `/EHa`) works on 32-bit as on 64-bit (`tests/cxx_eh_msvc.sh` runs the same checks
on both). The MSVC C++ standard library (`msvcp140`: narrow iostreams, the exceptions it
throws, mutexes, condition variables, threads) is there for 32-bit programs too, with the x86 decorated
names and `__thiscall` members, checked against real 32-bit DLLs (`tests/x86_cxx_names.sh`) and against
the Microsoft C++ ABI as clang compiles it (`tests/msvcp_abi.sh`). Structured exception handling
(`__try`/`__except`), MinGW C++ exceptions, DLLs, threads, TLS, GUI, sound and Winsock work. A
mixed process (a 32-bit exe loading a 64-bit DLL) is refused at relink time, as on Windows.

## Does it work on Wayland?

Today it speaks the X11 wire protocol directly, so on a Wayland desktop it goes through XWayland.
Native Wayland support is coming soon; this FAQ will be updated when it lands.

## Does it need Wine installed?

No. To run an ordinary relinked program you need nothing beyond Linux and an X server. Programs
using OpenGL, Vulkan or sound load the host's graphics and audio libraries, which a normal desktop
already has. Building anywin and relinking needs a C compiler, GNU make, binutils and the static C
library; see [Requirements](README.md#requirements).

## What about anti-cheat and online games?

Not supported. Kernel-level anti-cheat expects a real Windows kernel and checks its own environment;
anywin runs the game as a Linux process. Bundling the DLL (Far Cry 5 loads its EasyAntiCheat DLL this
way) does not make the protection work. Assume multiplayer games protected by anti-cheat will not run.

## Can I share a relinked program?

Not a commercial one. The output contains the program's own code, so a relinked commercial program
cannot be shared any more than the original can. You can share and distribute programs you have the
right to distribute; every relinked program contains anywin's runtime, so distributing it also means
including [NOTICE](NOTICE). The Apache-2.0 [license](LICENSE) covers anywin's own code only; the
Windows program and its DLLs keep their own licenses.

## Why relink instead of loading the PE at run time?

Because it turns the program into an ordinary Linux program instead of a guest inside a compatibility
layer. Imports are resolved at link time, so there is no PE import loader and no runtime lookup for
anything the linker could bind; `LoadLibrary`/`GetProcAddress` only exist for the lookups the program
does itself. All code sits in one ELF with no loader. The cost is that relinking is a per-program
step, and it must be repeated when the program or its DLLs are updated.
