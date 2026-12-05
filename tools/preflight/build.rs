// Builds the list of DLL names that are part of Windows itself, from the Win32 metadata snapshot that
// tools/coverage already keeps (tools/coverage/data/win32api.json). preflight uses it to tell a
// missing Windows component (something anywin has not implemented) from a missing game file (something
// the user can copy). Without the snapshot the list is empty and every missing DLL reads as a game file.

use std::{env, fs, path::Path};

fn main() {
    let src = Path::new("../coverage/data/win32api.json");
    println!("cargo:rerun-if-changed={}", src.display());
    let text = fs::read_to_string(src).unwrap_or_default();

    // The file maps "dlls" -> { "name.dll": [functions...] }. Only the keys are needed, so a plain
    // scan for `"<name>.dll":` is enough and keeps build dependencies at zero.
    let mut names: Vec<String> = Vec::new();
    let bytes = text.as_bytes();
    let mut i = 0;
    while let Some(off) = text[i..].find(".dll\":") {
        let end = i + off + 4;
        let mut start = end;
        while start > 0 && bytes[start - 1] != b'"' {
            start -= 1;
        }
        let name = text[start..end].to_ascii_lowercase();
        if !name.contains(['/', '\\', ' ']) {
            names.push(name);
        }
        i = end + 2;
    }
    names.sort();
    names.dedup();

    let mut out = String::from("pub static WINDOWS_DLLS: &[&str] = &[\n");
    for n in &names {
        out.push_str(&format!("    {n:?},\n"));
    }
    out.push_str("];\n");
    let dest = Path::new(&env::var("OUT_DIR").unwrap()).join("windows_dlls.rs");
    fs::write(dest, out).unwrap();
}
