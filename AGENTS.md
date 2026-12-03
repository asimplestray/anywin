# AGENTS.md

Instructions for AI agents and contributors working on anywin. Read this before changing code.

## What anywin is

A Windows → Linux static relinker. It takes an x86-64 PE executable and the DLLs it ships with and
produces one native Linux ELF that calls Linux implementations of the Win32 functions it imports.
See `README.md` for the architecture and the current program list.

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
- **Do not add new runtime dependencies** (libraries linked, dlopened or required from the host)
  without an entry in the exceptions table below.

## Dynamic exceptions

Each exception must have: what is dynamic, why no static option is acceptable, its measured cost,
and whether a plan exists to remove it. Adding one requires measurements showing that the static
alternative was tried and is unsuitable for performance.

| Exception | What is dynamic | Why | Status |
|---|---|---|---|
| OpenGL programs | libc (glibc), libGL, libX11, libpulse-simple via `dlopen` at run time | The GPU driver exists only as a host shared library. `--static` makes GL fail cleanly. | Open. See below. |
| Vulkan programs, incl. Direct3D through DXVK's DLLs (any module that refers to `vulkan-1.dll`) | libc (glibc), `libvulkan.so.1` and `libxcb.so.1` via `dlopen` at run time; the host loader then loads the host's Vulkan drivers | The GPU driver exists only as a host shared library (a Vulkan ICD behind the host loader). The static alternative was tried: a `--static` relink has no Vulkan at all (`VK_ERROR_INITIALIZATION_FAILED`, D3D11 device creation fails, 0 frames; checked by `tests/vulkan_1.sh`). Measured cost of the dynamic part (glibc, ld.so, libm, libvulkan, libxcb + libXau/libXdmcp): 3.4 MB RSS, 0.8 MB PSS; `tests/bench_d3d11.py` shows the whole program still below Wine on memory, CPU, size and startup. | Open. See below. |
| GUI programs on a Wayland session (`runtime/wayland.c`) | `libwayland-client.so.0` (and `libffi.so.8`, which it needs) plus `libxkbcommon.so.0`, via `dlopen` at run time | There is no static libwayland: the client library is a thin marshaller over a socket, and the compositor's protocol objects live behind it. The static alternative is the runtime's own wire client, which is what the X11 backend does and what this backend would need to reimplement for the Wayland protocol (wl_shm, xdg-shell, cursor-shape, data-device). That is not done yet. libxkbcommon is the same case: its keymap compiler is 440 KB of tables that the compositor's keymap needs, and the alternative is to parse the XKB text ourselves. The dynamic part is loaded only on a Wayland session and only when a compositor answers; the X11 backend and every console program never touch it. Measured cost (`/proc/<pid>/smaps` of `todo.exe` relinked with this backend, running against a compositor): `libwayland-client` 68 kB RSS / 13 kB PSS, `libffi` 60 kB / 8 kB, `libxkbcommon` 436 kB / 36 kB -- 564 kB RSS and 57 kB PSS together, loaded only when the Wayland backend is selected. On disk the three are 538 kB, and a program on an X11 session never opens them. | Open. See below. |

Known work to keep the exception minimal:
- Find out whether GL programs can be linked against a static libc without a second libc in the
  process, or whether the host libc is unavoidable.
- Find out whether the X11 and audio dlopens (`libX11`, `libpulse-simple`) can be replaced by the
  runtime's own X11 wire client and a static audio path. Both audio APIs (winmm `waveOut` and
  Core Audio/WASAPI in `mmdevapi.c`) share the `libpulse-simple` dlopen and never make a program
  dynamic by themselves: a static program has no audio device.
- Measure GL programs against Wine. No GL benchmark exists yet, so the GL performance goal is
  unverified.
- Vulkan: the same libc question as for GL (the host's Vulkan drivers link against the host libc).
  `libxcb` is only the connection the driver presents through; it could go if the drivers accepted the
  runtime's own X11 wire client, which they do not.
- Wayland: replace the `libwayland-client` dlopen with the runtime's own Wayland wire client, the way
  the X11 backend talks the X11 protocol directly. The protocol is small (wl_display/wl_registry plus
  wl_shm, xdg-shell, cursor-shape and data-device) and the generated bindings already describe the
  wire format; only the marshalling layer would have to be written. `libxkbcommon` is the harder half
  (an XKB keymap compiler); the fallback is to read the compositor's evdev keycodes and translate
  them with the runtime's own tables, losing layout-specific text.

## Build, test and measure

```sh
make                                      # build/anywin and build/libanywin.o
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
