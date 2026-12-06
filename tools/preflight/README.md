# anywin preflight

A window for people who would rather not read relinker output. Point it at a game folder and pick
the game's `.exe`. It tells you, before you relink:

- whether the game needs **DXVK**, which DLLs, which build (x64 or x32), and whether the ones in the
  folder are right. "Download DXVK…" fetches a release from DXVK's GitHub page (2.4.1, the
  recommended one, and the latest are offered first; any other release can be picked) and copies the
  DLLs the game needs. "Copy from a folder…" does the same from a release you extracted yourself.
  Once they are in place, the command names them with `--bundle`.
- whether to relink with **`--steam`**, `--bundle-all` or `--bundle FILE`, and gives you the full
  command. It can also run the command and then the game, with the game's output in a Log tab.
- whether the game is expected to run, and if not, why: Direct3D 12, .NET Framework, anti-cheat, a
  missing DLL, the 32-bit runtime not built. A .NET (Core) game, with a native launcher, is reported
  as experimental rather than blocked.
- which DLLs the game needs that the relinker would not embed by itself: those its managed code or
  its deps.json names (a `SDL2.dll` that MonoGame calls through P/Invoke, say), with the
  `--bundle FILE` or `--bundle-all` that adds them.
- which Windows functions the game imports that anywin does not implement yet, on a **function map**:
  one square per function, grouped by DLL. It holds the game's own imports and the P/Invoke calls of
  its .NET assemblies (listed under the assembly's name). Filled green comes from anywin, grey from
  the game's own DLLs, outlined red is missing. Hover a square for its name, click a DLL to list its
  functions.

It changes nothing in the game folder unless you press one of the DXVK buttons, and even then a
file it replaces is kept as `<name>.orig`. Downloaded releases are kept in
`~/.cache/anywin-preflight/dxvk/<version>/` (only their x64 and x32 DLLs), so the next game does not
download them again. The only network access is that download and the release list from
`api.github.com`, both on request, with the client name `anywin-preflight` and nothing else.

## Build and run

You need the anywin relinker built (`make` in the repository root) and a Rust toolchain.

```sh
cd tools/preflight
cargo run --release                            # the window
cargo run --release -- ~/Games/SomeGame        # the window, checking this folder at once
cargo run --release -- --report ~/Games/SomeGame/Game.exe   # a text report, no window
```

The binary is `target/release/anywin-preflight` (or under `$CARGO_TARGET_DIR`). It finds the
relinker by itself when it lives in this tree. Otherwise pass `--anywin path/to/build/anywin`, set
`$ANYWIN`, or set it under Settings in the window.

Without the window, `--dxvk-releases` lists the releases and `--fetch-dxvk VERSION` (default 2.4.1,
or `latest`) downloads one into the cache and prints its folder.

`--report` exits with 0 when the game is ready to relink, 1 when something has to be done first,
2 when it is not expected to run. You can also drop a folder or an `.exe` onto the window, and F5
checks again.

## Where the answers come from

- **The relinker.** preflight runs `anywin --list` on the game, the same discovery a real relink
  does: which DLLs get embedded, and how each imported function is bound (anywin's runtime, one of
  the game's DLLs, or a stub). The function map shows this output as it is. When the checks suggest
  options, preflight runs `--list` again with those options, so the map and the counts match the
  command it gives you. For a .NET program, `--list` also reads the P/Invoke methods of the managed
  assemblies in the game folder (ECMA-335 ImplMap rows): one `pinv` line each, `ok` or `MISS`.
- **The runtime object.** Which DLLs anywin implements at all is read from the symbols of
  `libanywin.o` / `libanywin32.o`. This is how it tells "a function anywin lacks" from "a DLL that
  is not there".
- **The game's files.** A small PE reader gets each module's machine, imports, delay-load imports,
  sections and the .NET header. It also finds DLL names written as text, which is how a game names a
  DLL it loads by itself (`d3d8.dll`, `steam_api64.dll`, `xinput1_3.dll`).
  For a .NET assembly it reads the metadata (the ModuleRef and ImplMap tables) to get the libraries
  its P/Invoke methods call, `SDL2` or `libSkiaSharp` for instance, with `.dll` added where the name
  has no extension. A .NET (Core) game's `*.deps.json` lists its native assets. Every DLL of the
  game folder is read this way, managed or not, but only the managed assemblies and the deps.json
  count as evidence that the game loads a DLL: a native DLL that names another one (a plugin, a tool
  build) does not. A native DLL the program's own files name is found by the relinker anyway.
- **The host.** `ldconfig -p` and the usual library folders show whether the libraries a relinked
  game loads at run time are installed for its word size: Vulkan, OpenGL, X11/xcb, PulseAudio.
  It also looks for the Steam client and a Vulkan driver.
- **Windows DLL names.** `build.rs` takes the list from `tools/coverage/data/win32api.json`, which
  this repository already keeps. A DLL on that list is part of Windows, so anywin has to provide it.
  Any other DLL belongs to the game, so the user has to copy it.

A file check cannot see what a game looks up while it runs (GetProcAddress, COM objects), so
"ready to relink" means "nothing missing that can be seen in the files". Only running the game shows
the rest. The Log tab with "debug log" checked shows that run.

## Checks

| Id | Looks at |
|---|---|
| `program` | 64-bit or 32-bit, GUI or console; blocks on DLLs, ARM64 and .NET Framework programs; warns that a .NET (Core) game is experimental |
| `toolchain` | the relinker, the runtime for the game's word size, a display |
| `graphics` | Direct3D 8/9/10/11 and the DXVK DLLs they need (present, right build, really DXVK), Direct3D 12, Vulkan and OpenGL with their host libraries. A windowing library such as SDL2 names several renderers: its text does not pick Direct3D or Vulkan, but its OpenGL name counts, and so does managed code's |
| `steam` | `steam_api64.dll` / `steam_api.dll` (named by the program, a DLL or managed code) and `--steam`, the Steam client, Steam's DRM wrapper |
| `anticheat` | Easy Anti-Cheat, BattlEye and others; bundles the client DLL a game loads by path |
| `audio` | XAudio2 (not implemented yet), PulseAudio for winmm, DirectSound and Core Audio |
| `input` | controller APIs (XInput, GameInput) |
| `engine` | engines that load their own parts by path (Unity's Mono or IL2CPP runtime) |
| `bundle` | `.pyd` modules (`--bundle-all`); DLLs that managed code or a deps.json names but the relinker leaves out (`--bundle FILE` each, or `--bundle-all` for more than three, or for a .NET apphost, whose managed code names its native libraries only while it runs); DLLs in the folder that nothing names |
| `functions` | everything else that is missing: absent DLLs, unimplemented functions, game DLLs from another version |

## Adding a check

A check is one type in `src/checks/`. It reads a `Context` (the exe, every module that goes into
the output with its imports and text references, the other DLLs of the folder with the names they
write, the game folder, the relinker's report, the host) and writes `Finding`s:

```rust
// src/checks/example.rs
use super::{Check, Context, Output};
use crate::model::Finding;

pub struct Example;

impl Check for Example {
    fn id(&self) -> &'static str {
        "example"
    }

    fn run(&self, cx: &Context, out: &mut Output) {
        if cx.use_of("some.dll", |_| false).is_some() {
            out.add(
                Finding::action("Relink with --some-option")
                    .body("Why, in words a player understands.")
                    .option(&["--some-option"]), // goes into the suggested command
            );
            out.claim("some.dll"); // the functions check will not report it again
        }
    }
}
```

Then add `mod example;` and `Box::new(example::Example)` to `registry()` in `src/checks/mod.rs`.
The window and the text report show the new findings without other changes. A finding has a
severity (`blocker`, `action`, `warning`, `info`, `ok`), a title, a body, optional items (file or
function names), and fixes: relinker options, manual steps, links, or the DXVK download and copy
buttons (`Fix::CopyDxvk`).

Facts about what anywin supports (signatures of anti-cheat systems, the DLLs a Direct3D version
needs, engine markers) sit in tables at the top of each check file. When anywin gains a feature,
the table is what to update. Checks that can ask the runtime instead do so (`cx.runtime_provides`),
so they follow the runtime with no edit: XAudio2 stops being reported once the runtime implements
it.

Keep the wording plain, for a player rather than a developer. Never name a specific game in a
check: describe the mechanism ("loads its client DLL from a path it builds while running"), as the
runtime does.

## Source

```
src/main.rs        command line: window or --report
src/analyze.rs     one full analysis -> Report (verdict, findings, coverage, relink command)
src/anywin.rs      finding the relinker, reading the runtime's symbols, parsing --list
src/pe.rs          PE reader and the DLL-name scan
src/scan.rs        walking the game folder, ranking the .exe candidates
src/coverage.rs    imports grouped by the DLL that answers them
src/host.rs        host libraries, Steam client, display
src/names.rs       DLL name rules shared with runtime/modmap.h, Windows DLL list
src/dotnet.rs      .NET metadata (P/Invoke library names), the apphost, deps.json
src/dxvk.rs        DXVK releases: list, download and cache, copy into a game folder
src/checks/        the checks (see above)
src/text.rs        the --report output
src/ui/            the window: theme, jobs (threads, child processes, dialogs), views
```

`names.rs` ports `aw_normalize_module` from `runtime/modmap.h`. Change both together.

Tests: `cargo test` for the parsers, and `tests/preflight.sh` (run by `make test`) for the whole
tool against `todo.exe` and a MinGW probe that uses Direct3D 9, Steam and XInput.
