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
| **Geometry Dash 2.2** | Playable | Menus and levels, mouse and keyboard, fullscreen, FMOD sound through Core Audio, raw input, online levels over HTTPS | Steam (account, achievements) needs `--steam` and a running Steam client | 2026-12-02, `267e9fa` |
| **Fogo Cruzado** | Playable | Menus and games with sound; system fonts through the registry | Nuitka/pygame tree: relink with `--bundle-all` to include the 63 `.pyd` modules | — |
| **SuperTuxKart 1.5** | Partial | Menus, kart selection and races with keyboard and mouse; OpenGL 4.x, C++ exceptions | No game controllers | — |
| **PuTTY** | Partial | Config dialog (TreeView, combos, ListBox), SSH sessions over async Winsock | None known | — |
| `todo.exe` | Playable | ListView, menus, dialogs, tray icon, persistence | None known | 2026-11-26, `75294b7` |
| `StartupSentinel.exe` | Runs | Registry, systemd-backed services, shell folders, COM basics | None known | — |
| `Calculator.exe`, `hello_*`, `nethello`, `winsocktest` | Runs | Console and small GUI samples | — | — |
| D3D11 probe with **DXVK 3.2** | Test passes | D3D11 device, flip-model DXGI swap chain, shaders, buffers, `ResizeBuffers`; presents on the host GPU (NVIDIA, Intel) and on lavapipe | `tests/d3d11_dxvk.sh` | 2026-12-02, `874cc6a` plus the change |

Rows without a commit are the reports this project grew from; re-verify them at HEAD before
relying on them. Corrections with a commit and date are welcome as a PR to this table.

## Not supported yet

- On 32-bit (x86) programs: Vulkan and Direct3D through DXVK and MSVC C++ exception handling. The MSVC C++
  standard library (`msvcp140`) works on 32-bit as on 64-bit. Other 32-bit programs are relinked into
  i386 ELFs.
- Anti-cheat and protected multiplayer. Kernel-level checks expect a real Windows kernel.
- Game controllers and haptics. DirectInput sees only the system keyboard and mouse.
- XAudio2.
- IME.
- Overlapped I/O.
- COM beyond the basics.
- Direct3D without DXVK. With DXVK only D3D11 is tested; shared resources, GDI interop on DXGI
  surfaces and exclusive fullscreen are missing.
- Steam without `--steam` (the game is told Steam is not running). With it, function pointers inside
  `SteamNetworkingConfigValue_t` option arrays are passed to the client unconverted.
- Certificate revocation checks in Schannel.
- Catch blocks in MSVC-compiled C++ (`__CxxFrameHandler3/4` let exceptions pass; MinGW C++ works).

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
