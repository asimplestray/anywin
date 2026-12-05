//! DLL naming rules shared with the relinker.

include!(concat!(env!("OUT_DIR"), "/windows_dlls.rs"));

/// The runtime namespace that implements a DLL: a port of `aw_normalize_module` in
/// runtime/modmap.h, so "api-ms-win-crt-heap-l1-1-0.dll" and "VCRUNTIME140.dll" both give "msvcrt".
/// Keep the two in step.
pub fn runtime_namespace(dll: &str) -> String {
    let base = dll.rsplit(['/', '\\']).next().unwrap_or(dll);
    let mut s = base.to_ascii_lowercase();
    for ext in [".dll", ".drv", ".exe"] {
        if s.len() > 4 && s.ends_with(ext) {
            s.truncate(s.len() - 4);
            break;
        }
    }
    let starts = |p: &str| s.starts_with(p);
    if ["api-ms-win-crt-", "ucrtbase", "msvcr", "vcruntime", "msvcrt"].iter().any(|p| starts(p)) {
        return "msvcrt".into();
    }
    if starts("api-ms-win-core-registry") || starts("api-ms-win-security") || starts("api-ms-win-eventing") || s == "sechost" {
        return "advapi32".into();
    }
    if starts("api-ms-win-core-") || s == "kernelbase" || starts("api-ms-win-appmodel-") {
        return "kernel32".into();
    }
    if starts("api-ms-win-shell-") || starts("api-ms-win-shcore") {
        return "shell32".into();
    }
    if starts("api-ms-win-ntuser") {
        return "user32".into();
    }
    if s == "wsock32" {
        return "ws2_32".into();
    }
    if s == "spoolss" {
        return "winspool".into();
    }
    s.chars().map(|c| if c.is_ascii_alphanumeric() || c == '_' { c } else { '_' }).collect()
}

/// Lower-case file name with ".dll" added when missing.
pub fn dll_file_name(name: &str) -> String {
    let base = name.rsplit(['/', '\\']).next().unwrap_or(name).to_ascii_lowercase();
    if base.ends_with(".dll") || base.ends_with(".pyd") { base } else { format!("{base}.dll") }
}

/// The file name of a library a managed assembly names (a P/Invoke scope): "SDL2" is "sdl2.dll",
/// while "SDL2.dll" and "libSkiaSharp.so.1" keep the extension they have. Lower case.
pub fn module_ref_file(name: &str) -> String {
    let base = name.rsplit(['/', '\\']).next().unwrap_or(name).to_ascii_lowercase();
    let has_ext = [".dll", ".exe", ".so", ".dylib"].iter().any(|e| base.ends_with(e)) || base.contains(".so.");
    if has_ext { base } else { format!("{base}.dll") }
}

/// Redistributable parts of Windows that games ship next to themselves or install with a
/// DirectX / Visual C++ installer. They are Windows components, but a copy can legally sit in a
/// game folder, so the advice differs from both "game file" and "part of Windows".
pub fn is_redistributable(dll: &str) -> bool {
    let n = dll_file_name(dll);
    ["d3dx9_", "d3dx10_", "d3dx11_", "d3dcompiler_", "xinput1_", "xaudio2_", "x3daudio1_", "xapofx1_", "d3dcsx_"]
        .iter()
        .any(|p| n.starts_with(p))
}

/// True for a DLL that comes with Windows (from Microsoft's Win32 metadata) or a DirectX
/// redistributable: a game is not expected to ship it, anywin has to provide it.
pub fn is_windows_dll(dll: &str) -> bool {
    let n = dll_file_name(dll);
    if is_redistributable(&n) || n.starts_with("api-ms-win-") || n.starts_with("ext-ms-") {
        return true;
    }
    WINDOWS_DLLS.binary_search(&n.as_str()).is_ok()
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn namespaces_match_modmap() {
        assert_eq!(runtime_namespace("api-ms-win-crt-heap-l1-1-0.dll"), "msvcrt");
        assert_eq!(runtime_namespace("VCRUNTIME140.dll"), "msvcrt");
        assert_eq!(runtime_namespace("KERNELBASE.dll"), "kernel32");
        assert_eq!(runtime_namespace("vulkan-1.dll"), "vulkan_1");
        assert_eq!(runtime_namespace("C:\\x\\XInput1_4.dll"), "xinput1_4");
    }

    #[test]
    fn managed_module_names() {
        assert_eq!(module_ref_file("SDL2"), "sdl2.dll");
        assert_eq!(module_ref_file("libSkiaSharp"), "libskiasharp.dll");
        assert_eq!(module_ref_file("SDL2.dll"), "sdl2.dll");
        assert_eq!(module_ref_file("libSDL2-2.0.so.0"), "libsdl2-2.0.so.0");
        assert_eq!(module_ref_file("C:\\game\\Galaxy64"), "galaxy64.dll");
    }

    #[test]
    fn windows_dlls() {
        assert!(is_windows_dll("KERNEL32.DLL"));
        assert!(is_windows_dll("d3dx9_43.dll"));
        assert!(!is_windows_dll("steam_api64.dll"));
    }
}
