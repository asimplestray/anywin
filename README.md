# anywin

[![CI](https://github.com/gringoestrangeiro/anywin/actions/workflows/ci.yml/badge.svg)](https://github.com/gringoestrangeiro/anywin/actions/workflows/ci.yml)
[![License: Apache-2.0](https://img.shields.io/badge/license-Apache--2.0-blue.svg)](LICENSE)

**anywin turns a Windows program into a native Linux program.** Give it a Windows `.exe` (64-bit or
32-bit) and the DLLs next to it, and you get a single Linux executable. You don't need Wine, a prefix
or a loader to run it.

```sh
build/anywin game.exe -o game
./game
```

In a Direct3D 11 test against Wine on the same machine, it started about 4× faster, used about half
the memory, ran as one process instead of nine, and took 17 MB on disk instead of about 1 GB
([numbers](#performance)).

> **Experimental.** The games below run, but most Windows programs will still stop at a Win32 function
> that is not implemented yet. About 11% of the Win32 API is there ([coverage](#api-coverage)).

## What runs

| Program | Status | Notes |
|---|---|---|
| **Far Cry 5** | Playable (single-player) | 64-bit, Direct3D 11 through DXVK, sound, mouse look |
| **Grand Theft Auto: San Andreas** (Steam) | Playable | 32-bit, Direct3D 9 through DXVK, keyboard and mouse, new game and gameplay |
| **Geometry Dash 2.2** | Playable | OpenGL, FMOD sound, online levels |
| **Stardew Valley 1.6** | Playable | .NET 6 (CoreCLR) with MonoGame, SDL2 and OpenGL; fullscreen and borderless fullscreen |
| **ULTRAKILL** (Unity) | Runs | 64-bit, Direct3D 11 through DXVK, menu with sound and raw input. Reported by the contributor who wrote the code to run it; not tested by the maintainers, gameplay not reported yet |
| **Fogo Cruzado** | Playable | Nuitka/pygame, sound |
| **SuperTuxKart 1.5** | Partial | OpenGL; no game controllers |
| **PuTTY** | Partial | Config dialog and SSH sessions |

- x86-64 Linux with an X server (Xorg, or XWayland on a Wayland desktop) or a Wayland compositor
  for GUI programs. On a Wayland session the program is a native Wayland client; on X11 it talks the
  X11 protocol directly. `ANYWIN_BACKEND=x11|wayland` forces one.
- To build anywin and relink programs: a C compiler (gcc; `CC` selects another), GNU make,
  binutils, and the static C library (`libc.a`: part of `glibc` on Arch, `libc6-dev` on
  Debian/Ubuntu, `glibc-static` on Fedora).
- To run a relinked program: nothing for an ordinary program, which is a static ELF. Programs that
  use OpenGL, Vulkan (including Direct3D through DXVK) or sound load the host's `libGL`,
  `libvulkan`, `libX11` / `libxcb` and `libpulse-simple`.
- To run the tests: MinGW-w64 (`x86_64-w64-mingw32-gcc`), Xvfb and xdotool; some tests also use
  clang, ImageMagick 7 (`magick`), metacity and Mesa's lavapipe. A test whose tools are missing is
  skipped.

Setup steps for each program, what works, and what is known to be broken:
**[docs/COMPATIBILITY.md](docs/COMPATIBILITY.md)**.

Not supported yet: anti-cheat, game controllers, XAudio2, IME.

## Quick start

```sh
git clone https://github.com/gringoestrangeiro/anywin && cd anywin
make                       # build/anywin (the relinker) and the runtime
build/anywin todo.exe -o todo
./todo                     # a to-do list with a ListView, menus and a tray icon, now a Linux program
```

With your own program:

```sh
build/anywin --list app.exe            # which imports (and managed P/Invokes) are implemented, which DLLs get bundled
build/anywin app.exe -o app            # relink (DLLs next to the exe are bundled automatically)
./app                                  # a native X11 or Wayland program, whichever the session has
build/anywin --bundle-all app.exe      # also every .dll/.pyd in the exe's folder tree (plugins,
                                       # Python extension modules: loaded by computed path)
ANYWIN_DEBUG=1 ./app                   # also log failed GetProcAddress / LoadLibrary lookups
ANYWIN_STRICT=1 ./app                  # exit at the first unimplemented function instead
```

For a game, [`tools/preflight`](tools/preflight/README.md) does this in a window: point it at the game
folder and it says whether the game needs DXVK or `--steam`, which functions are missing (on a map,
one square per function), and gives you the relink command (`cd tools/preflight && cargo run --release`).

The output contains the program's own code, so it is for your own use. You can share a relinked
commercial program no more than you can share the original.

## Games

- **Direct3D needs DXVK.** Put DXVK's DLLs next to the exe **before relinking**: `d3d11.dll` and
  `dxgi.dll` for Direct3D 11, `d3d9.dll` for Direct3D 9 (`d3d8.dll` for Direct3D 8 is not tested yet). Use the `x64` DLLs
  for a 64-bit game and the `x32` ones for a 32-bit game. They get embedded in the output. Without
  them, the game finds no renderer and usually exits without saying why.
- **Steam:** relink with `--steam` so the game talks to your running Steam client. Without it, the
  game is told Steam is not running.
- **Lower resolutions** work without changing your screen. The game's image is scaled to fill the
  screen, keeping its proportions.

## If a program does not start

```sh
ANYWIN_DEBUG=1 ./app      # logs failed LoadLibrary / GetProcAddress lookups and more
ANYWIN_STRICT=1 ./app     # stop at the first unimplemented Win32 function
```

- **`[anywin] unimplemented function called: ...`**: the program needs a function that anywin does not
  have yet. That call returns 0. Some programs survive it, most don't.
- **It exits silently**, even with status 0: a `LoadLibrary` usually failed. `ANYWIN_DEBUG=1` shows
  `LoadLibrary: module not found: ...`. If that DLL is in the game folder, the program builds its name
  at run time, so the relinker missed it. Add it and relink:
  `build/anywin --bundle EasyAntiCheat/EasyAntiCheat_x64.dll FarCry5.exe -o FarCry5`.
  `--bundle-all` adds every DLL in the folder tree.
- **A Direct3D game exits right away**: the DXVK DLLs were not there at relink time (see [Games](#games)).

If a program you care about fails, open an issue with the `--list` output and the log
([CONTRIBUTING.md](CONTRIBUTING.md)).

## Requirements

- x86-64 Linux with an X server (Xorg, or XWayland on a Wayland desktop).
- **To build anywin and relink:** gcc (or `CC=...`), GNU make, binutils, and the static C library
  (`libc.a`: `glibc` on Arch, `libc6-dev` on Debian/Ubuntu, `glibc-static` on Fedora). For 32-bit
  programs you also need the 32-bit static C library (`lib32-glibc`, `libc6-dev-i386`, `glibc-static.i686`).
- **To run a relinked program:** nothing for an ordinary program, which is a static ELF. Programs that
  use OpenGL, Vulkan/DXVK or sound load the host's `libGL`, `libvulkan`, `libX11`/`libxcb` and
  `libpulse-simple` (their 32-bit builds for a 32-bit program).
- **To run the tests:** MinGW-w64, Xvfb and xdotool. Some tests also use clang, ImageMagick 7,
  metacity and Mesa's lavapipe. A test whose tools are missing is skipped.

## Performance

Direct3D 11 through DXVK, the path games take: the same program and DLLs under both, medians of 5 runs
on an i5-11400H with a GeForce GTX 1650 (2026-12-02).

| | anywin | Wine 11.23 |
|---|---|---|
| Time to first frame | **242 ms** | 987 ms |
| CPU per frame (1000 draws) | **0.82 ms** | 0.97 ms |
| CPU at vsync | **3.2 %** | 5.5 % |
| Memory (PSS, all processes) | **186 MB** | 359 MB |
| Processes | **1** | 9 |
| On disk | **16.6 MB**, one file | 13.5 MB + Wine 560 MB + prefix 395 MB |

Geometry Dash 2.2 at its menu: 240 MB vs 443 MB memory (PSS) and 2.2 % vs 9.0 % idle CPU. Methods,
caveats, what was not measured, and how to reproduce: [docs/BENCHMARK.md](docs/BENCHMARK.md).
Plain computation is the same native code either way. The gains are in startup, memory, idle CPU and
disk.

## How it works

1. `anywin` reads the PE and follows its imports (regular and delay-load) into the DLLs in the
   exe's folder, each module's imports searched in its own folder first (Windows' altered
   search path). Every import is bound at relink time either to another bundled module or to
   `__aw_<dll>_<function>` in the runtime. Image bases are assigned and relocations applied
   at relink time, and the result is linked into one ELF together with `libanywin.o`. The runtime
   is compiled with `-ffunction-sections -fdata-sections` and the link runs `--gc-sections`, so the
   ELF keeps only the runtime code the program reaches: the Wayland protocol interfaces the backend
   never binds and the other unreached, unexported code are dropped at relink time. The
   `aw_exports` GetProcAddress table keeps every exported function. Modules
   from subfolders keep their relative path, so `LoadLibrary("...\\sub\\x.pyd")` and
   `GetModuleFileName` see the same files as on Windows.
2. The runtime (`runtime/`) implements Win32 in C, using the Windows calling convention
   (`ms_abi`) at the boundary. It covers kernel32, msvcrt/UCRT, user32, gdi32, advapi32 (a
   file-backed registry), ws2_32, shell32, winmm, setupapi, opengl32 (WGL over GLX), vulkan-1,
   the MSVC C++ standard library (`msvcp140`: iostreams, library exceptions, threads,
   `std::exception_ptr`), structured exception handling, and MSVC C++ exception handling
   (`__CxxFrameHandler3`/`4` catch blocks and destructors, RTTI, `/EHa`, translators), all on x86-64
   and x86, and hosts .NET apphosts (CoreCLR). MinGW C++ exceptions work through the same SEH.
3. Windows, input, clipboard and the system tray go through a hand-written wire-protocol client
   (X11, and the Wayland one in `runtime/wayland.c`), and text through a small TrueType rasterizer,
   so ordinary programs need no X11, Wayland or font libraries and the output is a static ELF. The
   backend is chosen at run time: Wayland when a compositor answers, X11 otherwise, and
   `ANYWIN_BACKEND=x11` or `ANYWIN_BACKEND=wayland` forces one. On Wayland the X11 client is not
   involved at all: the compositor's own XKB keymap text is compiled by the runtime's static keymap
   parser (`runtime/wayland_xkb.c`), so a Wayland GUI program opens no host library. Input reaches
   programs as window messages, raw input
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

Details (the 32-bit Vulkan conversion, display modes, Steam, HTTPS, profiling) are in
[docs/ARCHITECTURE.md](docs/ARCHITECTURE.md). Common questions (Wine, Proton, static linking,
Wayland, anti-cheat) are in the [FAQ](FAQ.md).

## API coverage

[![Windows APIs implemented](docs/img/badge-api-54d47f8413.svg)](docs/COVERAGE.md)
[![sample imports](docs/img/badge-imports-54d47f8413.svg)](docs/COVERAGE.md)
[![sample programs](docs/img/badge-programs-54d47f8413.svg)](docs/COVERAGE.md)
[![runtime exports](docs/img/badge-apis-54d47f8413.svg)](docs/COVERAGE.md)

[![coverage map](docs/img/progress-54d47f8413.svg)](docs/COVERAGE.md)

<!-- coverage-text:start -->
**Windows APIs implemented: 2,255 / 18,319 (12.31%).** Started modules: 2,255 / 9,082 (24.83%). Sample-program imports: 2,389 / 2,389 (100.00%). Runtime exports: 3,984.
<!-- coverage-text:end -->

<sub>One square per API. The denominator is Microsoft's Win32 metadata
(`Microsoft.Windows.SDK.Win32Metadata`, 18,319 entry points across 368 DLLs): green is
implemented, grey is known but not implemented. The second section zooms in on modules where work
has started; the third is the union of imports across the sample programs (SuperTuxKart counted
with all its DLLs; Far Cry 5 only with the imports its files declare, since its main DLL resolves
the rest at run time). C runtime names and COM methods are outside the Win32 denominator.
Regenerate with `make coverage`; the per-module table is in [`docs/COVERAGE.md`](docs/COVERAGE.md).</sub>

## Contributing

See [CONTRIBUTING.md](CONTRIBUTING.md) and the rules in [AGENTS.md](AGENTS.md): only general Win32
mechanisms, never behavior specific to one program, and a regression test for each new capability.
`make test` runs the suite.

## License

anywin is licensed under the [Apache License, Version 2.0](LICENSE). You may use, modify and
redistribute it, including commercially, as long as you keep the copyright and license notices and
the attribution in [`NOTICE`](NOTICE): a work that contains or is derived from anywin's code must
show that notice. Every program relinked with anywin contains its runtime, so distributing a relinked
program also means including `NOTICE`. The license covers anywin's own code only; the Windows
programs and DLLs you relink keep their own licenses.
