# How anywin works

The short version is in the [README](../README.md#how-it-works). This page has the details.

## The relink

`anywin` reads the PE and follows its imports (regular and delay-load) into the DLLs in the exe's
folder, each module's imports searched in its own folder first (Windows' altered search path). Every
import is bound at relink time either to another bundled module or to `__aw_<dll>_<function>` in the
runtime. Image bases are assigned and relocations applied at relink time, and the result is linked into
one ELF together with `libanywin.o` (x86-64) or `libanywin32.o` (x86). Modules from subfolders keep their
relative path, so `LoadLibrary("...\\sub\\x.pyd")` and `GetModuleFileName` see the same files as on
Windows.

A DLL whose name the program builds at run time is invisible to the relinker: add it with `--bundle`
(a path, or a DLL name searched like an import). `--bundle-all` embeds every `*.dll`/`*.pyd` in the exe's
folder tree, but stops at a file it cannot relink.

.NET assemblies (a CLR header with `COMIMAGE_FLAGS_ILONLY`, or `COMIMAGE_FLAGS_IL_LIBRARY` for ReadyToRun
images) are never embedded: the CLR opens and maps them from disk itself, without `LoadLibrary`
(`CreateFileMapping` with `SEC_IMAGE`, which maps the file as the Windows memory manager maps an image),
so they stay next to the program as data files. The native DLLs that managed code names (P/Invoke
targets: names in the assemblies' metadata and user strings) are found by scanning the assemblies of the
exe's folder for the names of the DLLs there, and embedded like imports. A DLL whose preferred base is
taken is rebased with its `.reloc` fixups; one with no `.reloc` directory is moved without fixups, as the
Windows loader does, unless its COFF header says `IMAGE_FILE_RELOCS_STRIPPED`.

## The runtime

`runtime/` implements Win32 in C, with the Windows calling convention (`ms_abi`, or stdcall on x86) at
the boundary. It covers kernel32, msvcrt/UCRT, user32, gdi32, advapi32 (a file-backed registry),
ws2_32, shell32, winmm, DirectSound (`dsound`), DirectInput 8, a minimal DirectDraw (`ddraw`: video
memory, display mode), setupapi, opengl32 (WGL over GLX), vulkan-1, the MSVC C++ standard library
(`msvcp140`: iostreams, library exceptions, threads, `std::exception_ptr`), structured exception handling,
and MSVC C++ exception handling (`__CxxFrameHandler3`/`4` catch blocks and destructors, RTTI, `/EHa`,
translators), all on x86-64 and x86. MinGW C++ exceptions work through the same SEH.

On x86-64 a fault is dispatched as Windows dispatches it, on the stack of the thread that faulted: the
signal handler copies the context and the exception record below the faulting stack pointer and returns
into a trampoline that runs the handlers there. A handler that leaves the dispatch by restoring a context
on its own (a managed runtime resuming after a catch block) therefore lands on the stack it left, and a
fault inside a handler is dispatched too. Only a stack overflow, or a fault on a stack that is not a
Win32 thread's, is dispatched on the signal stack. The context that `RaiseException` hands to handlers
starts inside `RaiseException` rather than in the calling module, and the frame that calls each handler
carries Windows unwind data that leads back to the context the dispatch started from, so code that walks
its own stack from inside a handler gets through the dispatcher as it gets through `ntdll` on Windows.
`RtlUnwindEx` and `RtlRestoreContext` with a `STATUS_UNWIND_CONSOLIDATE` record (how the MSVC C++ runtime
of a DLL that links it statically runs a catch block) call the record's callback once the target frame
is reached and continue at the address it returns. `ExitThread` drops the frames of the thread's stack
without unwinding them, as Windows does, and ends the thread from the host stack.

The TLS block of a DLL loaded at run time is allocated in every thread that already exists, not only in
the threads created afterwards.

Every Win32 thread, the main thread included, runs on a stack laid out as Windows lays it out
(`runtime/k32_stack.c`): a reservation sized by the PE header or by CreateThread, its committed top,
and a `PAGE_GUARD` page between them. The TEB's StackBase, StackLimit and DeallocationStack name it, and
VirtualQuery reports it page by page. The fault handler grows the stack through the guard page and raises
`STATUS_STACK_OVERFLOW` the way Windows does. `PAGE_GUARD` works on any memory: the first touch raises
`STATUS_GUARD_PAGE_VIOLATION`. Below each reservation is address space reserved only for the runtime's
own code, which is compiled for Linux and does not probe its stack frames. Program code never uses it.

The runtime is compiled twice, for x86-64 and for x86 (`-m32`). A 32-bit (PE32) program becomes an
i386 ELF linked against the x86 build.

## Windows, input and display

Windows, input, clipboard and the system tray go through a hand-written X11 wire-protocol client, and
text through a small TrueType rasterizer, so ordinary programs need no X11 or font libraries and the
output is a static ELF. Input reaches programs as window messages, raw input (`WM_INPUT`) and
DirectInput 8; relative mouse motion is the device's own (XInput 2 raw motion), so mouse look works
when a game recenters the pointer every frame.

Display modes are virtual: `EnumDisplaySettings` lists the standard modes that fit the X screen, and
`ChangeDisplaySettings` to a smaller one changes what the program sees (screen metrics, monitor, work
area, `WM_DISPLAYCHANGE`) without touching the real display. A full-screen window in such a mode covers
the X screen; its image is scaled to fit, centred, with black bars, and pointer positions are converted
both ways. Vulkan swap chains (and so Direct3D through DXVK) get images of the program's size, which
the runtime scales into the real swap chain on present.

## The dynamic exceptions

Every output is a static ELF unless the program needs something that exists only as a host shared
library. The exceptions, their measured cost and the plans to shrink them are in
[AGENTS.md](../AGENTS.md#dynamic-exceptions).

- **OpenGL.** The GPU driver exists only as a shared library, so the program is linked against the
  system libc and `dlopen`s `libGL`, `libX11` and `libpulse-simple` at run time. `--static` forces a
  static link (then OpenGL fails cleanly).
- **Sound.** winmm `waveOut`, Core Audio/WASAPI and DirectSound share that `libpulse-simple`, so audio
  exists only in a dynamically linked program. A static one sees no audio device (DirectSound then runs
  silently: play cursors and notifications still advance in real time).
- **Vulkan, and Direct3D through DXVK.** The runtime's `vulkan-1.dll` hands every Vulkan command to the
  host's `libvulkan.so.1` through generated thunks (`tools/gen_vk_thunks.py` from the Khronos
  registry). `VK_KHR_win32_surface` is backed by the host's xcb surface: the HWND gets an X child window
  over its client area that follows moves, resizes and show/hide. DXVK's unmodified DLLs placed next to
  the exe are bundled like any DLL and render on the host GPU.
  - For a 64-bit program, Vulkan structures have the same layout on both sides and a thunk only
    converts ms_abi → SysV.
  - For a 32-bit program, Win32 x86 aligns 64-bit members (`VkDeviceSize`, non-dispatchable handles) to
    8 and the host's i386 libvulkan to 4, and Win32 calls are stdcall. The generator computes both
    layouts and emits, per command, either a stdcall → cdecl pass-through or a thunk that converts the
    structures (`runtime/vulkan_conv32.c` interprets generated descriptors: `pNext` chains, nested
    arrays, results copied back). The program's allocation and debug callbacks are wrapped
    (`runtime/vulkan_x86.c`).
- **Steam** (opt-in: `build/anywin --steam game.exe`). The game keeps its own `steam_api64.dll`; the
  runtime provides the `steamclient64.dll` that DLL loads, which forwards every interface call to the
  running native Steam client (`steamclient.so`), converting between the Windows and Linux C++ ABIs with
  tables generated from every public Steamworks SDK (`tools/steam/gen_steam_abi.py`). Nothing is
  synthesized: ownership, identity and language come from the client. Without `--steam` the program
  stays static and Steam is "not running" for it. `tests/steam_api.sh` checks the forwarding against a
  fake client with the real GCC class layouts.

## HTTPS

Schannel runs on the OpenSSL DLLs the program itself ships, embedded at relink time
(`--bundle libssl-3-x64.dll --bundle libcrypto-3-x64.dll`), so no host OpenSSL is involved and the result
is still one static ELF. Without those DLLs the package reports `SEC_E_SECPKG_NOT_FOUND` and HTTPS fails
cleanly. Certificate revocation is not checked.

## Profiling

```sh
ANYWIN_KEEP_SYMBOLS=1 build/anywin --count-calls app.exe -o app   # keep symbols, count runtime calls
tools/prof/record.sh -n run1 ./app                                # perf + LBR call stacks, compressed
tools/prof/attribute.py build/prof/run1                           # program vs anywin vs GL driver
tools/prof/report.sh build/prof/run1 --stdio                      # perf report with names for the PE code
```

`record.sh` writes `build/prof/NAME/`: `perf.data`, `calls.txt` (calls per runtime function) and a copy
of the program with function names for the exe and DLLs, taken from their PDBs, exports and `.pdata`
(`tools/prof/pe_syms.py`). For kernel time too, run `sudo sysctl kernel.perf_event_paranoid=1` first.

Input and frame pacing can be traced with `ANYWIN_INPUT_TRACE=1`: every line is timestamped and names
its thread (X events, the message pump, DirectInput reads, waits over 2 ms, presents).

## Rules

Only general Win32 mechanisms, never application-specific behavior (`tests/no_overfit.sh` checks
this); each new capability gets a regression test. See [AGENTS.md](../AGENTS.md).
