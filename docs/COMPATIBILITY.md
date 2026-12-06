# Compatibility

What runs, how far it gets, and what blocks the rest. This is a report tracker, not a benchmark:
performance claims belong in [BENCHMARK.md](BENCHMARK.md) with numbers from `tests/bench.py`.

**Last verified** is the anywin commit and date a report was reproduced at. `—` means the result
was reported during development but has not been re-checked at a recorded commit. "Playable" only
covers what the notes say: a game without anti-cheat support is not playable online, for example.

## Status

- **Playable** — the main workflow or game works end to end.
- **Partial** — menus or some features work, a core part does not.
- **Runs** — starts and does something useful, not close to complete.
- **Blocked** — crashes or exits before it can be used.
- **Not supported** — known to need something anywin does not provide (anti-cheat, ...).

## Programs

| Program | Status | What works | Known blockers / workarounds | Last verified |
|---|---|---|---|---|
| **Far Cry 5** | Playable (single-player) | Menus, cutscenes and gameplay, voices and sound effects through Core Audio, keyboard and mouse look, fullscreen on a real desktop | Put DXVK's `d3d11.dll` and `dxgi.dll` in the game folder **before relinking**; add `--bundle EasyAntiCheat/EasyAntiCheat_x64.dll` (the path is built at run time, so it is not detected). Anti-cheat and multiplayer are not supported. | 2026-12-03, `6fd5fe3` |
| **Grand Theft Auto: San Andreas** (Steam, 32-bit) | Playable | Main menu, settings, starting a new game and gameplay; Direct3D 9 through DXVK on the host GPU; keyboard and mouse (DirectInput 8); the game's 800x600 mode shown scaled to the full screen, centred | Put DXVK's **x32** `d3d9.dll` and `d3d8.dll` next to `gta-sa.exe` **before relinking** (the game's DirectX check loads `d3d8.dll` by name; it renders with D3D9). Sound not verified: it needs the host's 32-bit `libpulse-simple`. | 2026-12-05, `b5d4879` |
| **Geometry Dash 2.2** | Playable | Menus and levels, mouse and keyboard, fullscreen, FMOD sound through Core Audio, raw input, online levels over HTTPS | Steam (account, achievements) needs `--steam` and a running Steam client | 2026-12-02, `267e9fa` |
| **Stardew Valley 1.6.15** (64-bit, .NET 6) | Playable | The game runs in full: the .NET 6 runtime (CoreCLR) that ships with it, MonoGame on SDL2 and OpenGL, mouse and keyboard, fullscreen and borderless fullscreen at the desktop resolution. Checked under Xvfb: a new game with its intro, sleeping (the save), the load menu and loading a save, and quitting to the desktop | Relink `Stardew Valley.exe` with no options (the .NET assemblies stay on disk, the native DLLs are embedded). OpenGL makes the ELF dynamic (see the exceptions in AGENTS.md). Steam is not running for the game unless it is relinked with `--steam`; it plays without it. | 2026-12-05, `bae84e6` plus the change |
| **ULTRAKILL** (Unity 2022.3, 64-bit) | Playable | Tested by the maintainers: the menu and gameplay with video, sound and input (raw input); Direct3D 11 through DXVK on the host GPU | Put DXVK's `d3d11.dll` and `dxgi.dll` next to `ULTRAKILL.exe` before relinking, and relink with `--bundle-all` (Unity loads its plugins by computed path). Vulkan makes the ELF dynamic (see the exceptions in AGENTS.md). Steam is not running for the game unless it is relinked with `--steam`. | 2026-12-05, `f22adef` plus the change |
| **Fogo Cruzado** | Playable | Menus and games with sound; system fonts through the registry | Nuitka/pygame tree: relink with `--bundle-all` to include the 63 `.pyd` modules | — |
| **SuperTuxKart 1.5** | Partial | Menus, kart selection and races with keyboard and mouse; OpenGL 4.x, C++ exceptions | No game controllers | — |
| **PuTTY** | Partial | Config dialog (TreeView, combos, ListBox), SSH sessions over async Winsock | None known | — |
| `todo.exe` | Playable | ListView, menus, dialogs, tray icon, persistence | None known | 2026-11-26, `75294b7` |
| `StartupSentinel.exe` | Runs | Registry, systemd-backed services, shell folders, COM basics | None known | — |
| `Calculator.exe`, `hello_*`, `nethello`, `winsocktest` | Runs | Console and small GUI samples | — | — |
| D3D11 probe with **DXVK 3.2** | Test passes | D3D11 device, flip-model DXGI swap chain, shaders, buffers, `ResizeBuffers`; presents on the host GPU (NVIDIA, Intel) and on lavapipe | `tests/d3d11_dxvk.sh` | 2026-12-02, `874cc6a` plus the change |
| D3D11 probe with **DXVK 3.2, 32-bit** (x32 DLLs, PE32 program) | Test passes | The same probe relinked as an i386 ELF: Vulkan through the structure conversion of the x86 runtime; renders on NVIDIA and Intel (32-bit drivers), presents and is captured on a real display | `tests/d3d11_dxvk.sh` (x86: private Xvfb with a 32-bit hardware driver checks rendering and read-back only; `ANYWIN_VK_DISPLAY=:0` presents) | 2026-12-04, `55267ac` |
| D3D9 probe with **DXVK 3.2**, 64-bit and 32-bit | Test passes | Windowed D3D9 device, Gouraud triangle and textured quad read back from the render target, Present; NVIDIA, Intel, lavapipe (64-bit) | `tests/d3d9_dxvk.sh` | 2026-12-04, `55267ac` |
| Vulkan probes, 32-bit (`vulkan-1.dll`) | Test passes | Instance / device / swap chain, structure conversion (pNext chains, 64-bit members, timeline semaphores, compute with descriptor sets and templates, debug callbacks, allocation callbacks) | `tests/vulkan_1.sh` | 2026-12-04, `55267ac` |

Rows without a commit are the reports this project grew from; re-verify them at HEAD before
relying on them. Corrections with a commit and date are welcome as a PR to this table.

## Not supported yet

- On 32-bit (x86) programs: the Vulkan extensions whose structures cannot be converted (ray tracing and
  acceleration structures, `VK_EXT_descriptor_buffer`, `VK_EXT_descriptor_heap`, device generated
  commands). Everything else is relinked into i386 ELFs: the MSVC C++ standard library, MSVC C++
  exception handling, and Vulkan and Direct3D 11 / 9 through DXVK (x32 DLLs) work on 32-bit as on 64-bit.
- Anti-cheat and protected multiplayer. Kernel-level checks expect a real Windows kernel.
- Game controllers and haptics. DirectInput sees only the system keyboard and mouse.
- XAudio2.
- IME.
- Overlapped I/O.
- COM beyond the basics.
- Direct3D without DXVK. With DXVK, D3D11 and D3D9 are tested (D3D10 and D3D8 are not); shared
  resources, GDI interop on DXGI surfaces and exclusive fullscreen are missing (display mode changes are
  virtual: the image is scaled).
- Steam without `--steam` (the game is told Steam is not running). With it, function pointers inside
  `SteamNetworkingConfigValue_t` option arrays are passed to the client unconverted.
- Certificate revocation checks in Schannel.

## Reporting a program

Open one [compatibility report](https://github.com/gringoestrangeiro/anywin/discussions/new?category=compatibility-reports)
per program. Rules and the index of reports: [Compatibility reports: rules and
index](https://github.com/gringoestrangeiro/anywin/discussions/6). The form asks for the anywin
commit, relink command, `--list` summary, the `ANYWIN_DEBUG=1` log around the failure, what works,
the system, and workarounds tried.

- No game files, DLLs, executables, cracks, keys or download links. Screenshots and text only.
- One thread per program; edit the first post when the status changes.
- No performance claims without `tests/bench.py` numbers (see [BENCHMARK.md](BENCHMARK.md)).
- Redact personal paths and usernames from logs.
- A report says how far a program gets. The fix must be a general Win32 mechanism, never
  program-specific behavior (see [AGENTS.md](../AGENTS.md)); isolating the missing function is what
  turns a report into coverage and a regression test.
