# AGENTS.md

Instructions for AI agents and contributors working on anywin. Read this before changing code.

## What anywin is

A Windows → Linux static relinker. It takes an x86-64 PE executable and the DLLs it ships with and
produces one native Linux ELF that calls Linux implementations of the Win32 functions it imports.
See `README.md` for an overview and `docs/ARCHITECTURE.md` for the architecture; the program list is in `docs/COMPATIBILITY.md`.

## Goals, in priority order

1. **Strictly static.** Every output must be a single static ELF with no Wine, no wineserver, no
   prefix and no runtime loader of our own. Static is the default everywhere.
2. **Better than Wine on performance.** anywin must beat Wine on:
   - **memory usage** (RSS and PSS of all processes),
   - **CPU** (idle CPU, startup CPU, runtime CPU on the CPU micro-benchmark),
   - **size** (on-disk size of the program and everything it needs at run time).
   Startup latency is also tracked. Wine comparisons (`tests/bench.py`) are run when a change is
   likely to affect these numbers, when a performance claim is made, and at milestones. Not every
   change needs a Wine benchmark. Do not add one to routine fixes that clearly cannot affect
   performance. If a change is suspected of making a number worse, measure that number.
3. **Dynamic only as a last resort.** Dynamic linking is an exception. It is allowed only when no
   other option is suitable for performance. When it cannot be avoided, keep the dynamic part as
   close to static as possible: the smallest set of host libraries, loaded the fewest ways, with
   nothing else pulled in.

The runtime is compiled with `-ffunction-sections -fdata-sections` and the relinker links every
program with `--gc-sections` (the generated assembly roots each PE image section with an `awroot`
label, since the runtime reaches the images only through computed addresses). Code the program never
reaches is therefore dropped at relink time, per program: the Wayland protocol interfaces the
backend never binds (`runtime/wayland_proto.c` is generated complete; the unused part is dead weight
unless the GC drops it) and the other unreached, unexported code. The `aw_exports` GetProcAddress
table roots every exported function and the init chains keep the display backends reachable, so the
exported Win32 handlers all stay; what the GC removes is the code that is neither exported nor
reached (about 12 kB per ELF today).

Correctness comes first within each goal. A faster program that runs wrongly is not a win.

## Rules for the code

- **General Win32 mechanisms only.** Runtime code (`runtime/`) must never contain behavior specific to
  one application. `tests/no_overfit.sh` enforces this for the example apps. Respect the spirit of it
  for every app, not only the ones the script names.
- **No app names in new files.** New runtime files are named after the Win32 area they implement
  (`user32_*.c`, `k32_*.c`, `gdi_*.c`), not after the program that first needed them. Existing
  `stk_*.c` files are a known exception to clean up, not a pattern to copy.
- **Each new capability gets a regression test** under `tests/` (see the existing `core_*.sh` and
  `*_probe.c` pairs).
- **Keep the static path working.** Any change to the runtime must still build and run the static
  ELF path. A feature that only works through a dynamic exception must say so explicitly.
- **Keep both runtimes building.** The runtime is compiled twice: x86-64 and x86 (`-m32`). Win32
  structures that hold pointers, handles, `WPARAM`/`LPARAM`/`SIZE_T` or 64-bit members have a
  different layout on x86: use real struct definitions or pointer-sized offsets, never raw x64
  offsets, and give stdcall exports their exact Win32 argument sizes. Files that are x64-only are
  listed in `runtime/SCOPED_SRCS32_EXCLUDE`, x86-only ones in `runtime/SCOPED_SRCS32`.
- **Do not add new runtime dependencies** (libraries linked, dlopened or required from the host)
  without an entry in the exceptions table below.

## Dynamic exceptions

Each exception must have: what is dynamic, why no static option is acceptable, its measured cost,
and whether a plan exists to remove it. Adding one requires measurements showing that the static
alternative was tried and is unsuitable for performance.

| Exception | What is dynamic | Why | Status |
|---|---|---|---|
| OpenGL programs (any module importing `opengl32`) | libc (glibc), `libGL.so.1` and `libX11.so.6` via `dlopen` at run time; `libGL` then loads the host GPU driver | The GPU driver exists only as a host shared library, and GLX needs a real Xlib connection. `--static` makes GL fail cleanly. This exception's own cost is not measured separately; the Geometry Dash figures in README include it. | Open. See below. |
| Vulkan programs, incl. Direct3D through DXVK's DLLs (any module that refers to `vulkan-1.dll`), x86-64 and x86 (PE32, i386 ELF) | libc (glibc), `libvulkan.so.1` and `libxcb.so.1` via `dlopen` at run time (the 32-bit builds of the same libraries for an x86 program); the host loader then loads the host's Vulkan drivers | The GPU driver exists only as a host shared library (a Vulkan ICD behind the host loader). The static alternative was tried: a `--static` relink has no Vulkan at all, on x86-64 and on x86 (`VK_ERROR_INITIALIZATION_FAILED`, D3D11 device creation fails, 0 frames; checked by `tests/vulkan_1.sh`). Measured cost of the dynamic part on x86-64 (glibc, ld.so, libm, libvulkan, libxcb + libXau/libXdmcp): 3.4 MB RSS, 0.8 MB PSS; `tests/bench_d3d11.py` shows the whole program still below Wine on memory, CPU, size and startup. The x86 path adds nothing to the exception: the same libraries, 32-bit, and a structure conversion in the runtime (Win32 x86 aligns 64-bit members to 8, the host's i386 libvulkan to 4; `runtime/vulkan_conv32.c`). Measured once on x86 (DXVK 3.2 D3D11 probe, GeForce GTX 1650, real display, 3 s after the first frame): 127 MB RSS / 127 MB PSS, one process, 16.9 MB ELF, against 256 MB RSS / 173 MB PSS for the x86-64 build of the same probe. Not measured on x86: a Wine comparison, the dynamic part alone, other GPUs. The generated x86 thunks and structure descriptors add about 200 kB to every x86 program (x86-64: 80 kB), also those that never use Vulkan. | Open. See below. |
| Steam API programs (relinked with `--steam`) | libc (glibc), plus `steamclient.so` and the host libraries it pulls in, via `dlopen` at run time | The Steam client exists only as the host `steamclient.so`. The game keeps its own `steam_api64.dll` (embedded like any DLL); `--steam` links `build/libanywin_steam.o`, the `steamclient64.dll` that DLL loads, which converts each interface call between the MSVC and SysV C++ ABIs (tables generated from every public Steamworks SDK by `tools/steam/gen_steam_abi.py`) and forwards it to the client, so authentication and every ownership, identity and language answer are the client's. Calling `dlopen` from the static-libc runtime would load a second libc (and the client's own host C++ runtime) into the process, which this project rejects; a `--static` build tells the game that Steam is not running. Without `--steam` nothing of the bridge is linked, the program stays static and Steam is not running for it. | Open. The bridge object adds about 135 kB of code and tables to a `--steam` program and nothing to any other. Measured with the earlier bridge and the same client (GD 2.2 + Geode, 5 runs, AMD Radeon under Xvfb): the real `steamclient.so` adds 27,488 kB RSS / 15,782 kB PSS and the client's init adds 26-35 ms to startup; all Steam client threads are idle at the menu. Not measured: the current bridge with a real client, other GPUs/drivers, and a Wine comparison of the `--steam` path. |
| GUI programs on a Wayland session (`runtime/wayland.c`) | `libxkbcommon.so.0` via `dlopen` at run time | The compositor sends its keymap as XKB text and xkbcommon compiles it into the keycode → keysym/UTF-8 tables a key event is translated with; there is no static libxkbcommon, and writing an XKB compiler is the alternative (it would still run at run time, the keymap is runtime data). Everything else the backend needs it does itself: the Wayland wire protocol (`runtime/wayland_proto.c`, generated by `tools/gen_wayland_proto.py`) and the shared-memory frame buffers. Measured cost: `libxkbcommon` 436 kB RSS / 36 kB PSS on a relinked `todo.exe` against a compositor; the X11 backend and every console program never open it. Without it keys still work by evdev position (`aw_vk_from_evdev`), only layout-specific text is lost. | Open. See below. |

Known work to keep the exception minimal:
- Find out whether GL programs can be linked against a static libc without a second libc in the
  process, or whether the host libc is unavoidable.
- Find out whether the X11 and audio dlopens (`libX11`, `libpulse-simple`) can be replaced by the
  runtime's own X11 wire client and a static audio path. The audio APIs (winmm `waveOut`, Core
  Audio/WASAPI in `mmdevapi.c` and DirectSound in `dsound.c`, which uses winmm.c's output) share the
  `libpulse-simple` dlopen and never make a program dynamic by themselves: a static program has no
  audio device.
- Measure GL programs against Wine. No GL benchmark exists yet, so the GL performance goal is
  unverified.
- Vulkan: the same libc question as for GL (the host's Vulkan drivers link against the host libc).
  `libxcb` is only the connection the driver presents through; it could go if the drivers accepted the
  runtime's own X11 wire client, which they do not.
- Vulkan on x86: not offered are the extensions whose structures the converter cannot handle (unions that
  need a selector: `VK_KHR_acceleration_structure` and the ray tracing extensions built on it,
  `VK_EXT_descriptor_buffer`, `VK_EXT_descriptor_heap`, `VK_EXT_device_generated_commands`, the NV cluster
  and partitioned acceleration structures; `tools/gen_vk_thunks.py` lists them). DXVK falls back to descriptor
  sets. `tests/vulkan_1.sh` and `tests/d3d11_dxvk.sh` need a real display (`ANYWIN_VK_DISPLAY`) to present
  from an x86 program: lavapipe has no 32-bit build and the 32-bit hardware drivers need DRI3, which a private
  Xvfb lacks.
- Steam: `steamclient.so` is mandatory, Valve ships only a host shared object. The libc dynamic
  link is required to `dlopen` the client (a program that uses OpenGL is dynamic already). A
  static-libc + `dlopen` experiment remains; the client `dlopen` itself has no static alternative.
- Wayland: only `libxkbcommon` is left in this exception. `libwayland-client` and the `libffi` it needs were removed by writing the wire protocol client in the runtime, generated from the protocol XMLs at build time (`tools/gen_wayland_proto.py`), the same way the X11 backend talks X11 directly.

## Build, test and measure

```sh
make                                      # build/anywin, build/libanywin.o (x86-64 runtime) and,
                                          # when a 32-bit libc.a exists, build/libanywin32.o (x86)
make test                                 # relink and run every tests/*.exe
tests/no_overfit.sh                       # app-specific audit of runtime/
make coverage                             # regenerate docs/COVERAGE.md and badges
python3 -I tests/bench.py [runs]          # anywin vs Wine: startup, RSS/PSS, idle CPU, size
```

Profiling: `tools/prof/record.sh`, `tools/prof/attribute.py`, `tools/prof/report.sh` (see README).

When a performance result is reported:
- Compare against Wine on the same machine, with the same binaries.
- Report medians of several runs and state the machine and commit.
- Include memory, CPU, size and startup, not only the metric that improved.
- State what was not measured. Do not claim a win on a program that was not benchmarked.

## Working with the tree

- `build*/` directories are scratch output. Do not commit them. `.gitignore` already excludes them.
- Do not commit `.exe` files except `todo.exe`, which is tracked on purpose.
- Keep `README.md` and `docs/COVERAGE.md` in sync with the code when coverage or the program list
  changes.
