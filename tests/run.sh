#!/bin/bash
# Run the anywin test suite and print a PASS / FAIL / SKIP summary.
# Usage: tests/run.sh [build-dir]        (make test passes build/)
# Per test: exit 0 = PASS, exit 77 = SKIP (test reports a missing prerequisite), else FAIL.
# A test is reported SKIP up front when its toolchain (mingw, Xvfb) is not installed.
# Logs go to <build-dir>/tests/<name>.log.
set -u
root=$(cd "$(dirname "$0")/.." && pwd)
build=${1:-$root/build}
case $build in /*) ;; *) build=$PWD/$build ;; esac
logs=$build/tests
mkdir -p "$logs"

pass=0
fail=0
skip=0

# run NAME [TOOL] -- CMD ARGS...   (TOOL, if given, must be on PATH or the test is SKIPped)
run() {
    local name=$1 tool=
    shift
    if [ "${1:-}" = "--tool" ]; then tool=$2; shift 2; fi
    [ "${1:-}" = "--" ] && shift
    local log=$logs/$name.log st rc
    if [ -n "$tool" ] && ! command -v "$tool" >/dev/null 2>&1; then
        printf '%-20s SKIP (no %s)\n' "$name" "$tool"
        skip=$((skip + 1))
        return
    fi
    "$@" >"$log" 2>&1
    rc=$?
    if [ $rc -eq 0 ]; then
        st=PASS; pass=$((pass + 1))
    elif [ $rc -eq 77 ]; then
        st=SKIP; skip=$((skip + 1))
    else
        st="FAIL(rc=$rc)"; fail=$((fail + 1))
    fi
    printf '%-20s %-12s log: %s\n' "$name" "$st" "$log"
}

# The Wayland backend needs only wayland-scanner + libwayland-server (for the scripted compositor it
# runs itself); the test skips when either is missing, so an X11-only machine still passes.
run wayland          --tool wayland-scanner -- "$root/tests/wayland.sh" "$build"
run wayland_stress   --tool wayland-scanner -- "$root/tests/wayland_stress.sh" "$build"
run no_overfit       -- "$root/tests/no_overfit.sh"
run check_hooks_core -- "$root/tests/check_hooks_core.sh" "$build"
run check_imports    -- "$root/tests/check_imports.sh" "$build"
run managed_pinvoke --tool x86_64-w64-mingw32-gcc -- "$root/tests/managed_pinvoke.sh" "$build"
run preflight        --tool cargo -- "$root/tests/preflight.sh" "$build"
run hello_console    --tool x86_64-w64-mingw32-gcc -- "$root/tests/hello_console.sh" "$build"
run hello_gui        --tool Xvfb -- "$root/tests/hello_gui.sh" "$build"
run todo_smoke       --tool Xvfb -- "$root/tests/todo_smoke.sh" "$build"
run todo_p0          --tool Xvfb -- "$root/tests/todo_p0.sh" "$build"
run core_clip        --tool Xvfb -- "$root/tests/core_clip.sh" "$build"
run winsock          --tool x86_64-w64-mingw32-gcc -- "$root/tests/winsock.sh" "$build"
run net_exclusive    --tool x86_64-w64-mingw32-gcc -- "$root/tests/net_exclusive.sh" "$build"
run schannel         --tool x86_64-w64-mingw32-gcc -- "$root/tests/schannel.sh" "$build"
run core_dialog      --tool x86_64-w64-mingw32-gcc -- "$root/tests/core_dialog.sh" "$build"
run user32_menuinfo  --tool Xvfb -- "$root/tests/user32_menuinfo.sh" "$build"
run user32_wndenum   --tool Xvfb -- "$root/tests/user32_wndenum.sh" "$build"
run user32_minmax    --tool Xvfb -- "$root/tests/user32_minmax.sh" "$build"
run user32_cbt       --tool Xvfb -- "$root/tests/user32_cbt.sh" "$build"
run controls_items   --tool Xvfb -- "$root/tests/controls_items.sh" "$build"
run version_info     --tool Xvfb -- "$root/tests/version_info.sh" "$build"
run shell32_fileop   --tool Xvfb -- "$root/tests/shell32_fileop.sh" "$build"
run winmm_playsound  --tool Xvfb -- "$root/tests/winmm_playsound.sh" "$build"
run core_listbox     --tool x86_64-w64-mingw32-gcc -- "$root/tests/core_listbox.sh" "$build"
run core_treeview    --tool x86_64-w64-mingw32-gcc -- "$root/tests/core_treeview.sh" "$build"
run core_wsa_async --tool Xvfb -- "$root/tests/core_wsa_async.sh" "$build"
run core_keys      --tool Xvfb -- "$root/tests/core_keys.sh" "$build"
run core_postq     --tool Xvfb -- "$root/tests/core_postq.sh" "$build"
run core_wsize     --tool x86_64-w64-mingw32-gcc -- "$root/tests/core_wsize.sh" "$build"
run core_radio    --tool x86_64-w64-mingw32-gcc -- "$root/tests/core_radio.sh" "$build"
run core_zorder   --tool x86_64-w64-mingw32-gcc -- "$root/tests/core_zorder.sh" "$build"
run core_combo    --tool x86_64-w64-mingw32-gcc -- "$root/tests/core_combo.sh" "$build"
run dll_basic     --tool x86_64-w64-mingw32-gcc -- "$root/tests/dll_basic.sh" "$build"
run dll_tls       --tool x86_64-w64-mingw32-gcc -- "$root/tests/dll_tls.sh" "$build"
run dll_wrong_arch  --tool x86_64-w64-mingw32-gcc -- "$root/tests/dll_wrong_arch.sh" "$build"
run dll_rebase_noreloc --tool x86_64-w64-mingw32-gcc -- "$root/tests/dll_rebase_noreloc.sh" "$build"
run seh_dispatch    --tool x86_64-w64-mingw32-gcc -- "$root/tests/seh_dispatch.sh" "$build"
run x86_basic     --tool i686-w64-mingw32-gcc -- "$root/tests/x86_basic.sh" "$build"
run k32_interlocked_x86 --tool i686-w64-mingw32-gcc -- "$root/tests/k32_interlocked_x86.sh" "$build"
run k32_dll_reload --tool x86_64-w64-mingw32-gcc -- "$root/tests/k32_dll_reload.sh" "$build"
run win32_gaps4    --tool x86_64-w64-mingw32-gcc -- "$root/tests/win32_gaps4.sh" "$build"
run ntdll_sysinfo --tool x86_64-w64-mingw32-gcc -- "$root/tests/ntdll_sysinfo.sh" "$build"
run k32_cpu_info --tool x86_64-w64-mingw32-gcc -- "$root/tests/k32_cpu_info.sh" "$build"
run k32_mapimage --tool x86_64-w64-mingw32-gcc -- "$root/tests/k32_mapimage.sh" "$build"
run k32_pipe_overlapped --tool x86_64-w64-mingw32-gcc -- "$root/tests/k32_pipe_overlapped.sh" "$build"
run clr_host_apis --tool x86_64-w64-mingw32-gcc -- "$root/tests/clr_host_apis.sh" "$build"
run dll_tls_late --tool clang -- "$root/tests/dll_tls_late.sh" "$build"
run k32_misc_gaps --tool x86_64-w64-mingw32-gcc -- "$root/tests/k32_misc_gaps.sh" "$build"
run win32_import_gaps --tool x86_64-w64-mingw32-gcc -- "$root/tests/win32_import_gaps.sh" "$build"
run dll_regress      --tool Xvfb -- "$root/tests/dll_regress.sh" "$build"
run perf_rt       --tool x86_64-w64-mingw32-gcc -- "$root/tests/perf_rt.sh" "$build"
run ucrt_math     --tool x86_64-w64-mingw32-gcc -- "$root/tests/ucrt_math.sh" "$build"
run ucrt_io       --tool x86_64-w64-mingw32-gcc -- "$root/tests/ucrt_io.sh" "$build"

run k32_more       --tool x86_64-w64-mingw32-gcc -- "$root/tests/k32_more.sh" "$build"
run k32_files_time  --tool x86_64-w64-mingw32-gcc -- "$root/tests/k32_files_time.sh" "$build"
run k32_threadpool --tool x86_64-w64-mingw32-gcc -- "$root/tests/k32_threadpool.sh" "$build"
run k32_thread_priority --tool x86_64-w64-mingw32-gcc -- "$root/tests/k32_thread_priority.sh" "$build"
run k32_paths      --tool x86_64-w64-mingw32-gcc -- "$root/tests/k32_paths.sh" "$build"
run k32_fileinfo   --tool x86_64-w64-mingw32-gcc -- "$root/tests/k32_fileinfo.sh" "$build"
run core_stack       --tool clang -- "$root/tests/core_stack.sh" "$build"
run k32_thread_context --tool x86_64-w64-mingw32-gcc -- "$root/tests/k32_thread_context.sh" "$build"
run k32_suspend_waits --tool x86_64-w64-mingw32-gcc -- "$root/tests/k32_suspend_waits.sh" "$build"
run k32_sys_extras --tool x86_64-w64-mingw32-gcc -- "$root/tests/k32_sys_extras.sh" "$build"
run ntdll_file     --tool x86_64-w64-mingw32-gcc -- "$root/tests/ntdll_file.sh" "$build"
run ole32_context  --tool x86_64-w64-mingw32-gcc -- "$root/tests/ole32_context.sh" "$build"
run ntdll_time     --tool x86_64-w64-mingw32-gcc -- "$root/tests/ntdll_time.sh" "$build"
run dpnhpast       --tool x86_64-w64-mingw32-gcc -- "$root/tests/dpnhpast.sh" "$build"
run user32_display_modes --tool Xvfb -- "$root/tests/user32_display_modes.sh" "$build"
run msvcp_basic     --tool clang -- "$root/tests/msvcp_basic.sh" "$build"
run msvcp_more      --tool clang -- "$root/tests/msvcp_more.sh" "$build"
run msvcp_rtti      --tool clang -- "$root/tests/msvcp_rtti.sh" "$build"
run msvcp_abi       --tool clang -- "$root/tests/msvcp_abi.sh" "$build"
run x86_cxx_names   --tool python3 -- "$root/tests/x86_cxx_names.sh" "$build"
run advapi32_crypt --tool x86_64-w64-mingw32-gcc -- "$root/tests/advapi32_crypt.sh" "$build"
run bcrypt         --tool x86_64-w64-mingw32-gcc -- "$root/tests/bcrypt.sh" "$build"
run win32_misc_more --tool x86_64-w64-mingw32-gcc -- "$root/tests/win32_misc_more.sh" "$build"
run win32_gaps2    --tool x86_64-w64-mingw32-gcc -- "$root/tests/win32_gaps2.sh" "$build"
run core_iocp      --tool x86_64-w64-mingw32-gcc -- "$root/tests/core_iocp.sh" "$build"
run win32_dll_gaps --tool x86_64-w64-mingw32-gcc -- "$root/tests/win32_dll_gaps.sh" "$build"
run win32_remaining --tool Xvfb -- "$root/tests/win32_remaining.sh" "$build"
run core_console_io --tool x86_64-w64-mingw32-gcc -- "$root/tests/core_console_io.sh" "$build"
run winmm_volume_unit -- "$root/tests/winmm_volume_unit.sh" "$build"
run user32_hook    --tool Xvfb -- "$root/tests/user32_hook.sh" "$build"
run user32_fullscreen --tool metacity -- "$root/tests/user32_fullscreen.sh" "$build"
run user32_rawinput --tool Xvfb -- "$root/tests/user32_rawinput.sh" "$build"
run gdiplus_png    --tool magick -- "$root/tests/gdiplus_png.sh"
run gdiplus_bmp    --tool magick -- "$root/tests/gdiplus_bmp.sh"
run gdiplus_jpeg   --tool magick -- "$root/tests/gdiplus_jpeg.sh" "$build"
run gdiplus_gif    --tool magick -- "$root/tests/gdiplus_gif.sh"
run gdiplus_ico    -- "$root/tests/gdiplus_ico.sh" "$build/gdiplus_ico"
run gdiplus        --tool x86_64-w64-mingw32-gcc -- "$root/tests/gdiplus.sh" "$build"
run gdi_stretch    --tool Xvfb -- "$root/tests/gdi_stretch.sh" "$build"
run gdi_shapes     --tool Xvfb -- "$root/tests/gdi_shapes.sh" "$build"
run gdi_objects    --tool Xvfb -- "$root/tests/gdi_objects.sh" "$build"
run ucrt_more      --tool x86_64-w64-mingw32-gcc -- "$root/tests/ucrt_more.sh" "$build"
run ucrt_extras    --tool x86_64-w64-mingw32-gcc -- "$root/tests/ucrt_extras.sh" "$build"
run msvcrt_undname --tool x86_64-w64-mingw32-gcc -- "$root/tests/msvcrt_undname.sh" "$build"
run ntdll_ldr      --tool x86_64-w64-mingw32-gcc -- "$root/tests/ntdll_ldr.sh" "$build"
run mmdevapi       --tool x86_64-w64-mingw32-gcc -- "$root/tests/mmdevapi.sh" "$build"
run dsound         --tool x86_64-w64-mingw32-gcc -- "$root/tests/dsound.sh" "$build"
run ddraw          --tool Xvfb -- "$root/tests/ddraw.sh" "$build"
run steam_api      --tool x86_64-w64-mingw32-gcc -- "$root/tests/steam_api.sh" "$build"
run win32_gaps3    --tool x86_64-w64-mingw32-gcc -- "$root/tests/win32_gaps3.sh" "$build"
run vulkan_thunks    --tool python3 -- "$root/tests/vulkan_thunks.sh" "$build"
run vulkan_1       --tool Xvfb -- "$root/tests/vulkan_1.sh" "$build"
run d3d11_dxvk     --tool Xvfb -- "$root/tests/d3d11_dxvk.sh" "$build"
run d3d9_dxvk      --tool Xvfb -- "$root/tests/d3d9_dxvk.sh" "$build"

echo "---- pass=$pass fail=$fail skip=$skip"
[ $fail -eq 0 ]
