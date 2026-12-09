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
> that is not implemented yet. About 12% of the Win32 API is there ([coverage](#api-coverage)).

## What runs

| Program | Status | Notes |
|---|---|---|
| **Far Cry 5** | Playable (single-player) | 64-bit, Direct3D 11 through DXVK, sound, mouse look |
| **Grand Theft Auto: San Andreas** (Steam) | Playable | 32-bit, Direct3D 9 through DXVK, keyboard and mouse, new game and gameplay |
| **Geometry Dash 2.2** | Playable | OpenGL, FMOD sound, online levels |
| **Stardew Valley 1.6** | Playable | .NET 6 (CoreCLR) with MonoGame, SDL2 and OpenGL; fullscreen and borderless fullscreen |
| **ULTRAKILL** (Unity) | Playable | 64-bit, Direct3D 11 through DXVK, sound, raw input; menu and gameplay tested by the maintainers |
| **Fogo Cruzado** | Playable | Nuitka/pygame, sound |
| **SuperTuxKart 1.5** | Partial | OpenGL; no game controllers |
| **PuTTY** | Partial | Config dialog and SSH sessions |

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
build/anywin --list app.exe       # which imports (and managed P/Invokes) are implemented, which DLLs get bundled
build/anywin app.exe -o app       # relink; DLLs next to the exe are bundled automatically
./app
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

## Kernel drivers (ultra-experimental)

`anywin --sys-to-ko` translates an x86-64 Windows kernel driver (`.sys`) into a Linux module project
(the image copied into ELF sections, memory references the kernel resolves at `insmod`,
`DriverEntry`/`DriverUnload` as `init_module`/`cleanup_module`). It is a static
translation: nothing is interpreted or built at run time. The runtime kernel shim (`runtime/ntk/`)
provides the ntoskrnl functions a driver may call; anything the shim does not provide, and anything the
decoder cannot vouch for (segment prefixes, port/MSR/HLT-class privileged instructions, non-standard
encodings), stops the translation loudly instead of guessing. Ordinary ring-0 instructions such as
CLI/STI are accepted: they are within the privilege the translated driver already runs with.

The emitted module is layered, not one flat copy of the image: `.aw_img` (R+X) carries the
read-only bytes, `.aw_data` (R+W) carries the writable sections merged into one symbol, and the
emitter rewrites import slots and base-relocated (`DIR64`) pointers to `.quad <symbol>`
expressions. Image-internal RIP-relative references to read-only memory keep their original
displacement and need no ELF relocation; those into writable memory become `R_X86_64_PC32` sites.

This is deliberately hard to run: every invocation requires
`--i-am-fully-aware-that-i-could-compromise-the-kernel`, because a translated driver runs with full
kernel privilege and a bug in it can crash the host. Test it only inside a virtual machine, never on
the running host: `tests/sysko.sh` verifies everything verifiable on the host (the shim/API/deffile
agreement, the guard, the translation and `--check`, which simulates the kernel's module loader and
re-sweeps the code with capstone), and `tests/sysko_vm.sh` boots a 4-CPU QEMU/KVM microVM with a
kernel image it picks from the running host's own kernel first (`/boot/vmlinuz-$(uname -r)`) and then
the distribution names (`/boot/vmlinuz-linux`, `-cachyos`, `-generic`, `-lts`, ...); a host with no
readable image under `/boot` skips the test instead of failing it. The initramfs PID 1 is a static C
helper; inside it the driver and the shim are loaded, run and unloaded repeatedly, two translated
drivers race one shim (the loser is refused with -EBUSY, a duplicate shim load with -EEXIST) and every
dmesg marker is verified per stage against a freshly drained kernel log (this gate currently passes).
The refusal path is fuzzed on the host by `tests/sysko_fuzz.sh`: mutated driver binaries must either be
refused or still pass `--check`; the translator never hangs or crashes.

The ring-0 counterpart of the user-mode API coverage map is
[`docs/KCOVERAGE.md`](docs/KCOVERAGE.md), generated by `make kcoverage` from the shim's
exports, the translator's accepted set and the exports a Windows 11 24H2 kernel actually
ships (Microsoft's own WDK import libraries). Only its test driver `probe.sys` is verified by the
microVM gate; of the linked corpus, `WinRing0x64.sys` is the one verified on real hardware. Its
aggregate counts provided names that exist in the Windows denominator, with the documented
DDIs that have no ntoskrnl x64 export (`KeQuerySystemTime`) reported separately.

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

1. **At relink time**, `anywin` reads the PE, follows its imports into the DLLs next to it, binds each
   import to another bundled module or to anywin's own implementation, applies relocations, and links
   everything into one ELF.
2. **The runtime** implements Win32 in C: kernel32, user32, gdi32, the C and C++ runtimes, exception
   handling, the registry, sockets, DirectInput, DirectSound, Vulkan and more, for both 64-bit and
   32-bit programs.
3. **Windows and input** go through anywin's own X11 client, and text through its own font rasterizer,
   so an ordinary program needs no host libraries: the result is a static ELF.
4. **GPU and sound** are the exception. The drivers exist only as host shared libraries, so programs
   that use OpenGL, Vulkan (DXVK) or audio load them at run time.

Details (the 32-bit Vulkan conversion, display modes, Steam, HTTPS, profiling) are in
[docs/ARCHITECTURE.md](docs/ARCHITECTURE.md). Common questions (Wine, Proton, static linking,
Wayland, anti-cheat) are in the [FAQ](FAQ.md).

## API coverage

[![Windows APIs implemented](docs/img/badge-api-417d422ebd.svg)](docs/COVERAGE.md)
[![sample imports](docs/img/badge-imports-417d422ebd.svg)](docs/COVERAGE.md)
[![sample programs](docs/img/badge-programs-417d422ebd.svg)](docs/COVERAGE.md)
[![runtime exports](docs/img/badge-apis-417d422ebd.svg)](docs/COVERAGE.md)

[![coverage map](docs/img/progress-417d422ebd.svg)](docs/COVERAGE.md)

<!-- coverage-text:start -->
**Windows APIs implemented: 2,269 / 18,319 (12.39%).** Started modules: 2,269 / 9,082 (24.98%). Sample-program imports: 2,403 / 2,403 (100.00%). Runtime exports: 3,998.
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
