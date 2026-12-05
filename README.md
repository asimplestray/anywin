# anywin

[![CI](https://github.com/gringoestrangeiro/anywin/actions/workflows/ci.yml/badge.svg)](https://github.com/gringoestrangeiro/anywin/actions/workflows/ci.yml)
[![License: Apache-2.0](https://img.shields.io/badge/license-Apache--2.0-blue.svg)](LICENSE)

A Windows → Linux relinker. It takes an x86-64 PE executable (and the DLLs it ships with) and
produces one native Linux ELF that calls Linux implementations of the Win32 functions it imports.
No Wine, no PE loader and no compatibility layer at run time: the Windows code is placed, relocated
and bound to the runtime when the ELF is built.

Questions about Wine, speed, static linking or 32-bit support are answered in the [FAQ](FAQ.md).

## Status

Experimental, and growing one program at a time. It runs real programs, games included (see
[What it runs](#what-it-runs)), but most Windows programs will still stop at a Win32 function that
is not implemented yet: about 10% of the Win32 API is there ([coverage](docs/COVERAGE.md)).

- **x86-64 and x86 programs.** A 64-bit program becomes an x86-64 ELF, a 32-bit (PE32) one an i386
  ELF with a second build of the runtime (see the [FAQ](FAQ.md#does-it-run-32-bit-programs)).
- **One relink per program.** The output contains the program's own code, so it is for your own
  use: a relinked commercial program cannot be shared any more than the original can.

## Requirements

- x86-64 Linux with an X server (Xorg, or XWayland on a Wayland desktop) or a Wayland compositor
  for GUI programs. On a Wayland session the program is a native Wayland client; on X11 it talks the
  X11 protocol directly. `ANYWIN_BACKEND=x11|wayland` forces one.
- To build anywin and relink programs: a C compiler (gcc; `CC` selects another), GNU make,
  binutils, and the static C library (`libc.a`: part of `glibc` on Arch, `libc6-dev` on
  Debian/Ubuntu, `glibc-static` on Fedora).
- To run a relinked program: nothing for an ordinary program, which is a static ELF. Programs that
  use OpenGL, Vulkan (including Direct3D through DXVK) or sound load the host's `libGL`,
  `libvulkan`, `libX11` / `libxcb` and `libpulse-simple`; a GUI program on a Wayland session loads
  the host's `libwayland-client` and `libxkbcommon` (see [How it works](#how-it-works)).
- To run the tests: MinGW-w64 (`x86_64-w64-mingw32-gcc`), Xvfb and xdotool; some tests also use
  clang, ImageMagick 7 (`magick`), metacity and Mesa's lavapipe. A test whose tools are missing is
  skipped.

## Quick start

`todo.exe`, a small Win32 GUI program built with MinGW, is in the repository:

```sh
git clone https://github.com/gringoestrangeiro/anywin && cd anywin
make                       # builds build/anywin (the relinker) and build/libanywin.o (the runtime)
build/anywin todo.exe -o todo
./todo                     # a native Linux program: a to-do list with a ListView, menus and a tray icon
```

With your own program:

```sh
build/anywin --list app.exe            # which imports are implemented, which DLLs get bundled
build/anywin app.exe -o app            # relink (DLLs next to the exe are bundled automatically)
./app                                  # a native X11 or Wayland program, whichever the session has
build/anywin --bundle-all app.exe      # also every .dll/.pyd in the exe's folder tree (plugins,
                                       # Python extension modules: loaded by computed path)
ANYWIN_DEBUG=1 ./app                   # also log failed GetProcAddress / LoadLibrary lookups
ANYWIN_STRICT=1 ./app                  # exit at the first unimplemented function instead
```

## If a program does not start

An import that is not implemented is bound to a stub that prints
`[anywin] unimplemented function called: ...` the first time it is called and returns 0, which
some programs survive and most do not. `build/anywin --list app.exe` shows what is covered, and
`ANYWIN_STRICT=1 ./app` stops at the first missing function instead. If a program you care about
fails, open an issue with the `--list` output and the log; see [CONTRIBUTING.md](CONTRIBUTING.md).

A program that exits silently, even with status 0, usually failed a `LoadLibrary`. Run it with
`ANYWIN_DEBUG=1` to see which:

```sh
ANYWIN_DEBUG=1 ./app        # [anywin] LoadLibrary: module not found: ...
```

A name that the program builds at run time is invisible to the relinker, so that module is not
bundled by default. If the file is in the exe's folder, add it with `--bundle` and relink:

```sh
build/anywin --bundle EasyAntiCheat/EasyAntiCheat_x64.dll FarCry5.exe -o FarCry5
```

`--bundle` takes a path (relative to the current directory or absolute), or a DLL name searched like
an import, and can be repeated. `--bundle-all` embeds every x86-64 `*.dll`/`*.pyd` in the exe's
folder tree, but it stops at a file it cannot relink (Far Cry 5 ships .NET/WPF assemblies, e.g.
`IGE.WPF.Core64.dll`), so prefer `--bundle` for the modules a program actually loads.

Games that use Direct3D 11 also need DXVK's `d3d11.dll` and `dxgi.dll` next to the exe **before the
relink**; they are then bundled and D3D renders on the host GPU through the runtime's Vulkan.
Without them the game finds no renderer and usually exits quietly. For a 32-bit game, use DXVK's `x32`
DLLs (Direct3D 9 is what most 32-bit games use). Direct3D 11 and 9 through DXVK are tested, on 64-bit and
32-bit; Direct3D 10 and 8 are not tested yet.

## How it works

1. `anywin` reads the PE and follows its imports (regular and delay-load) into the DLLs in the
   exe's folder, each module's imports searched in its own folder first (Windows' altered
   search path). Every import is bound at relink time either to another bundled module or to
   `__aw_<dll>_<function>` in the runtime. Image bases are assigned and relocations applied
   at relink time, and the result is linked into one ELF together with `libanywin.o`.
   Modules from subfolders keep their relative path, so `LoadLibrary("...\\sub\\x.pyd")` and
   `GetModuleFileName` see the same files as on Windows.
2. The runtime (`runtime/`) implements Win32 in C, using the Windows calling convention
   (`ms_abi`) at the boundary. It covers kernel32, msvcrt/UCRT, user32, gdi32, advapi32 (a
   file-backed registry), ws2_32, shell32, winmm, setupapi, opengl32 (WGL over GLX), vulkan-1,
   the MSVC C++ standard library (`msvcp140`: iostreams, library exceptions, threads,
   `std::exception_ptr`), structured exception handling, and MSVC C++ exception handling
   (`__CxxFrameHandler3`/`4` catch blocks and destructors, RTTI, `/EHa`, translators), all on x86-64
   and x86. MinGW C++ exceptions work through the same SEH.
3. Windows, input, clipboard and the system tray go through a hand-written wire-protocol client
   (X11, and the Wayland one in `runtime/wayland.c`), and text through a small TrueType rasterizer,
   so ordinary programs need no X11, Wayland or font libraries and the output is a static ELF. The
   backend is chosen at run time: Wayland when a compositor answers, X11 otherwise, and
   `ANYWIN_BACKEND=x11` or `ANYWIN_BACKEND=wayland` forces one. On Wayland the X11 client is not
   involved at all; the only host library it opens is `libxkbcommon`, which compiles the
   compositor's own keymap. Input reaches programs as window messages, raw input
   (`WM_INPUT`) and DirectInput 8; relative mouse motion is the device's own (XInput 2 raw motion),
   so mouse look works when a game recenters the pointer every frame.
4. Programs that use OpenGL are the exception: the GPU driver exists only as a shared library,
   so they are linked against the system libc and `dlopen` `libGL`, `libX11` and
   `libpulse-simple` at run time. Everything else is still relinked in at build time;
   `--static` forces a static link (then OpenGL fails cleanly). Sound (winmm `waveOut` and Core
   Audio/WASAPI) goes through that `libpulse-simple` and so exists only in a dynamically linked
   program; a static one sees no audio device.
5. Vulkan is the same kind of exception. The runtime's `vulkan-1.dll` hands every Vulkan command
   to the host's `libvulkan.so.1` through generated thunks (`tools/gen_vk_thunks.py` from the Khronos
   registry). For a 64-bit program Vulkan structures have the same layout on both sides and a thunk
   only converts ms_abi → SysV. A 32-bit program is different: Win32 x86 aligns 64-bit members
   (`VkDeviceSize`, non-dispatchable handles) to 8 and the host's i386 libvulkan to 4, and Win32
   calls are stdcall. The generator computes both layouts from the registry and emits, for each command, either a
   stdcall → cdecl pass-through (the structures it takes are the same) or a thunk that converts the structures
   (`runtime/vulkan_conv32.c` interprets generated descriptors: `pNext` chains, nested arrays, results copied
   back; a structure whose layout is the same is not copied), the program's allocation and debug callbacks
   are wrapped (`runtime/vulkan_x86.c`).
   `VK_KHR_win32_surface` is offered to the program and backed by the host's xcb surface: the
   HWND gets an X child window over its client area that follows moves, resizes and show/hide.
   So Direct3D 9/10/11 programs run with DXVK's unmodified `d3d11.dll` / `dxgi.dll` (etc.) next
   to the exe: they are bundled like any DLL, and DXVK renders on the host GPU. This is the X11
   path: on a Wayland session there is no child window to present into, so a Vulkan or D3D program
   fails cleanly there (run it with `ANYWIN_BACKEND=x11` under XWayland instead).

Rules: only general Win32 mechanisms, never application-specific behavior
(`tests/no_overfit.sh` checks this); each new capability gets a regression test.

## What it runs

It runs real programs, games included: Far Cry 5 (Direct3D 11 through DXVK, Wwise audio,
single-player), Geometry Dash 2.2 (OpenGL, FMOD), SuperTuxKart 1.5 (OpenGL), Fogo Cruzado
(Nuitka/pygame with sound), PuTTY (SSH), plus `todo.exe`, StartupSentinel and the small samples in
this repository. Per-program status, setup notes, known blockers and the commit each was last
verified at are in **[docs/COMPATIBILITY.md](docs/COMPATIBILITY.md)**.

Not there yet: anti-cheat, game controllers, XAudio2, IME, Direct3D 10 and 8 through DXVK (D3D11 and
D3D9 are tested).

Steam is opt-in at relink time: `build/anywin --steam game.exe`. The game keeps its own
`steam_api64.dll`, and the runtime provides the `steamclient64.dll` that DLL loads, which forwards
every interface call to the running native Steam client (`steamclient.so`), converting between the
Windows and Linux C++ ABIs with tables generated from every public Steamworks SDK
(`tools/steam/gen_steam_abi.py`). Nothing is synthesized: ownership, identity and language come
from the client. `--steam` makes the program dynamic (see `AGENTS.md`); without it the program
stays static and Steam is "not running" for it. `tests/steam_api.sh` checks the forwarding against
a fake client with the real GCC class layouts.

HTTPS is static too: the Schannel implementation runs on the OpenSSL DLLs the program itself
ships, embedded in the ELF at relink time (`--bundle libssl-3-x64.dll --bundle libcrypto-3-x64.dll`),
so no host OpenSSL is involved and the result is still one static ELF. Without those DLLs the
package reports `SEC_E_SECPKG_NOT_FOUND` and HTTPS fails cleanly. Certificate revocation is not
checked.

## Profiling

```sh
ANYWIN_KEEP_SYMBOLS=1 build/anywin --count-calls app.exe -o app   # keep symbols, count runtime calls
tools/prof/record.sh -n run1 ./app                                # perf + LBR call stacks, compressed
tools/prof/attribute.py build/prof/run1                           # program vs anywin vs GL driver
tools/prof/report.sh build/prof/run1 --stdio                      # perf report with names for the PE code
```

`record.sh` writes `build/prof/NAME/`: `perf.data`, `calls.txt` (calls per runtime function) and a
copy of the program with function names for the exe and DLLs, taken from their PDBs, exports and
`.pdata` (`tools/prof/pe_syms.py`). For kernel time too, run `sudo sysctl kernel.perf_event_paranoid=1` first.

## Progress

[![Windows APIs implemented](docs/img/badge-api-e04be7f793.svg)](docs/COVERAGE.md)
[![sample imports](docs/img/badge-imports-e04be7f793.svg)](docs/COVERAGE.md)
[![sample programs](docs/img/badge-programs-e04be7f793.svg)](docs/COVERAGE.md)
[![runtime exports](docs/img/badge-apis-e04be7f793.svg)](docs/COVERAGE.md)

[![coverage map](docs/img/progress-e04be7f793.svg)](docs/COVERAGE.md)

<!-- coverage-text:start -->
**Windows APIs implemented: 2,060 / 18,319 (11.25%).** Started modules: 2,060 / 8,977 (22.95%). Sample-program imports: 2,038 / 2,038 (100.00%). Runtime exports: 3,569.
<!-- coverage-text:end -->

<sub>One square per API. The denominator is Microsoft's Win32 metadata
(`Microsoft.Windows.SDK.Win32Metadata`, 18,319 entry points across 368 DLLs): green is
implemented, grey is known but not implemented. The second section zooms in on modules where work
has started; the third is the union of imports across the sample programs (SuperTuxKart counted
with all its DLLs; Far Cry 5 only with the imports its files declare, since its main DLL resolves
the rest at run time). C runtime names and COM methods are outside the Win32 denominator.
Regenerate with `make coverage`; the per-module table is in [`docs/COVERAGE.md`](docs/COVERAGE.md).</sub>

## Performance

The benchmark kept here is Direct3D 11 through DXVK: it exercises startup, CPU, memory and disk on
the path games take. Reproduce with `tests/d3d11_dxvk.sh` (builds the probe, fetches DXVK 3.2), then
`DISPLAY=:0 python3 -I tests/bench_d3d11.py 5` (GPU) or `python3 -I tests/bench_d3d11.py 5 --xvfb`
(lavapipe on a private Xvfb). The same `d3d11_dxvk.exe`, `d3d11.dll` and `dxgi.dll` run under both;
Wine loads DXVK as native `d3d11`/`dxgi` from a fresh prefix, every run starting with no wineserver.
Per run: time to the first presented frame; 600 frames of 1000 constant-buffer updates and draws at
sync interval 0 (CPU of all processes per frame); then 6 s of single-draw frames with vsync (CPU and
memory of all processes). Medians of 5 runs, 2026-12-02, commit `874cc6a` plus this change: i5-11400H
(12 threads), GeForce GTX 1650 (driver 620.73.04, picked by DXVK on both sides), Cinnamon desktop.

| | anywin | Wine 11.23 |
|---|---|---|
| Time to first frame | **242 ms** | 987 ms |
| CPU per frame (1000 draws), all processes | **0.82 ms** | 0.97 ms |
| CPU at vsync (one draw per frame) | **3.2 %** | 5.5 % |
| Memory, RSS (all processes) | **276 MB** | 714 MB |
| Memory, PSS (all processes) | **186 MB** | 359 MB |
| Processes | **1** | 9 |
| On disk | **16.6 MB**, one ELF (exe and DLLs inside) | exe + DLLs (13.5 MB) + Wine (560 MB) + 395 MB prefix |
| Frame rate (sync interval 0) | 120 | 120 |

Frame rate is capped by the display (FIFO presentation on this PRIME setup) on both sides, so the
CPU columns are the comparison. Most of anywin's memory is the host GPU stack Wine maps too (NVIDIA
driver ~180 MB, libLLVM 34 MB); anywin's own part is the 10 MB ELF image and ~20 MB of heap, plus
3.4 MB for the dynamic exception (glibc, libvulkan, libxcb). On lavapipe (`--xvfb`, the CPU renders)
anywin still wins startup (33 vs 489 ms), PSS (75 vs 255 MB) and processes (1 vs 9), while CPU per
frame is within noise (92 vs 90 ms). Not measured: a real game, D3D9/D3D10, other GPUs and drivers.

## Benchmark: Geometry Dash 2.2, anywin vs Wine 11.23 (Staging)

One run each, 2026-12-02, commit `267e9fa` plus the uncommitted changes of that day: i5-11400H
(12 threads), GeForce GTX 1650 through PRIME offload (`prime-run`, driver 620.73.04; the NVIDIA GL
library was checked to be loaded in both), Cinnamon desktop at 1920x1080. Both started from the
same state (throw-away `HOME`, fresh `WINEPREFIX`, no mono or gecko) and were measured on the same
screen (the first-launch notice over the main menu), 20 s after launch. The same
`GeometryDash.exe` and DLLs are used for both.

| | anywin | Wine 11.23 |
|---|---|---|
| Memory, PSS (all processes) | **240 MB** | 443 MB |
| Memory, RSS (all processes) | **300 MB** | 830 MB |
| Processes | **1** | 10 |
| Idle CPU at the menu (5 s) | **2.2 %** | 9.0 % |
| On disk | **42.5 MB**, one ELF (exe and DLLs inside) | exe + DLLs (38.6 MB) + Wine (601 MB) + 382 MB prefix = 1,021 MB |

Wine's memory is the game process (285 MB) plus `explorer.exe` (96 MB), `winedevice.exe`,
`wineserver` and five more service processes. Not counted on either side: the game's `Resources`
folder (307 MB) and the host libraries both need (glibc, libGL, libX11, libpulse). The anywin
ELF is dynamically linked (the OpenGL exception in `AGENTS.md`). Caveats: a single run with a 5 s
CPU window, so the CPU figures are rough; startup was not measured. Steam (`--steam`) was
not enabled for this benchmark.

The general `todo.exe` and CPU baseline is in [docs/BENCHMARK.md](docs/BENCHMARK.md), reproduced with
`python3 -I tests/bench.py`. Plain compute is the same native x86-64 code either way; the wins are
startup, memory, idle CPU and disk.

## License

anywin is licensed under the [Apache License, Version 2.0](LICENSE). You may use, modify and
redistribute it, including commercially, as long as you keep the copyright and license notices and
the attribution in [`NOTICE`](NOTICE): a work that contains or is derived from anywin's code must
show that notice. Every program relinked with anywin contains its runtime, so distributing a relinked
program also means including `NOTICE`. The license covers anywin's own code only; the Windows
programs and DLLs you relink keep their own licenses.
