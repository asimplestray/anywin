//! A small reader for Windows PE images: just what the checks need (machine, kind, imports,
//! delay-load imports, section names, the .NET header) plus a scan for DLL names written as text,
//! which is how a program names a DLL it loads itself with LoadLibrary.

use std::collections::BTreeSet;
use std::fmt;
use std::fs::File;
use std::io::Read;
use std::path::Path;

use crate::dotnet;
use crate::names::module_ref_file;

#[derive(Clone, Copy, Debug, PartialEq, Eq, Hash)]
pub enum Machine {
    X64,
    X86,
    Arm64,
    Other(u16),
}

impl Machine {
    fn from_raw(v: u16) -> Machine {
        match v {
            0x8664 => Machine::X64,
            0x14c => Machine::X86,
            0xaa64 => Machine::Arm64,
            v => Machine::Other(v),
        }
    }

    /// "64-bit" / "32-bit", the words a player knows from download pages.
    pub fn bits(self) -> &'static str {
        match self {
            Machine::X64 => "64-bit",
            Machine::X86 => "32-bit",
            Machine::Arm64 => "ARM64",
            Machine::Other(_) => "unknown",
        }
    }

    /// The name DXVK and most redistributables use for their folders.
    pub fn dxvk_folder(self) -> &'static str {
        match self {
            Machine::X86 => "x32",
            _ => "x64",
        }
    }
}

impl fmt::Display for Machine {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        match self {
            Machine::X64 => write!(f, "x86-64"),
            Machine::X86 => write!(f, "x86"),
            Machine::Arm64 => write!(f, "ARM64"),
            Machine::Other(v) => write!(f, "machine 0x{v:04x}"),
        }
    }
}

#[derive(Clone, Debug)]
pub struct Import {
    /// DLL name as written in the image (case kept).
    pub dll: String,
    /// A delay-load import: the DLL is loaded on first call, and may be missing without harm
    /// until then.
    #[allow(dead_code)]
    pub delay: bool,
    #[allow(dead_code)]
    pub funcs: Vec<String>,
}

#[derive(Clone, Debug)]
pub struct PeInfo {
    pub machine: Machine,
    pub is_dll: bool,
    /// 2 = GUI, 3 = console.
    pub subsystem: u16,
    pub is_dotnet: bool,
    pub sections: Vec<String>,
    pub imports: Vec<Import>,
    /// For a .NET image: what its metadata names (the modules its P/Invoke methods call).
    pub managed: Option<dotnet::Metadata>,
}

impl PeInfo {
    /// Lower-case names of every DLL this image imports, normal or delay-loaded.
    pub fn imported_dlls(&self) -> BTreeSet<String> {
        self.imports.iter().map(|i| i.dll.to_ascii_lowercase()).collect()
    }

    pub fn has_section(&self, name: &str) -> bool {
        self.sections.iter().any(|s| s == name)
    }
}

fn u16_at(b: &[u8], o: usize) -> Option<u16> {
    b.get(o..o + 2).map(|s| u16::from_le_bytes([s[0], s[1]]))
}
fn u32_at(b: &[u8], o: usize) -> Option<u32> {
    b.get(o..o + 4).map(|s| u32::from_le_bytes([s[0], s[1], s[2], s[3]]))
}
fn u64_at(b: &[u8], o: usize) -> Option<u64> {
    b.get(o..o + 8).map(|s| u64::from_le_bytes(s.try_into().unwrap()))
}

struct Section {
    va: u32,
    vsize: u32,
    raw: u32,
    rawsize: u32,
}

struct Image<'a> {
    b: &'a [u8],
    sections: Vec<Section>,
    headers_size: u32,
}

impl Image<'_> {
    fn off(&self, rva: u32) -> Option<usize> {
        if rva < self.headers_size {
            return Some(rva as usize);
        }
        for s in &self.sections {
            let span = s.vsize.max(s.rawsize);
            if rva >= s.va && rva - s.va < span {
                let d = rva - s.va;
                if d >= s.rawsize {
                    return None; // zero-filled, not in the file
                }
                return Some(s.raw as usize + d as usize);
            }
        }
        None
    }

    fn cstr(&self, rva: u32) -> Option<String> {
        let o = self.off(rva)?;
        let tail = self.b.get(o..)?;
        let n = memchr::memchr(0, &tail[..tail.len().min(4096)])?;
        Some(String::from_utf8_lossy(&tail[..n]).into_owned())
    }
}

/// Reads only the headers and returns the machine, or None when this is not a PE image.
pub fn quick_machine(path: &Path) -> Option<(Machine, bool)> {
    let mut f = File::open(path).ok()?;
    let mut buf = vec![0u8; 4096];
    let n = f.read(&mut buf).ok()?;
    buf.truncate(n);
    if buf.get(0..2)? != b"MZ" {
        return None;
    }
    let pe = u32_at(&buf, 0x3c)? as usize;
    if buf.get(pe..pe + 4)? != b"PE\0\0" {
        return None;
    }
    let machine = Machine::from_raw(u16_at(&buf, pe + 4)?);
    let characteristics = u16_at(&buf, pe + 22)?;
    Some((machine, characteristics & 0x2000 != 0))
}

pub fn parse(b: &[u8]) -> Result<PeInfo, String> {
    if b.get(0..2) != Some(b"MZ") {
        return Err("not a Windows program (no MZ header)".into());
    }
    let pe = u32_at(b, 0x3c).ok_or("truncated DOS header")? as usize;
    if b.get(pe..pe + 4) != Some(b"PE\0\0") {
        return Err("not a Windows PE image (an old DOS or 16-bit program?)".into());
    }
    let coff = pe + 4;
    let machine = Machine::from_raw(u16_at(b, coff).ok_or("truncated")?);
    let nsect = u16_at(b, coff + 2).ok_or("truncated")? as usize;
    let opt_size = u16_at(b, coff + 16).ok_or("truncated")? as usize;
    let characteristics = u16_at(b, coff + 18).ok_or("truncated")?;
    let opt = coff + 20;
    let magic = u16_at(b, opt).ok_or("truncated optional header")?;
    let pe64 = match magic {
        0x20b => true,
        0x10b => false,
        _ => return Err(format!("unknown optional header magic 0x{magic:x}")),
    };
    let image_base = if pe64 { u64_at(b, opt + 24).unwrap_or(0) } else { u32_at(b, opt + 28).unwrap_or(0) as u64 };
    let headers_size = u32_at(b, opt + 60).unwrap_or(0);
    let subsystem = u16_at(b, opt + 68).unwrap_or(0);
    let (ndd_off, dd_off) = if pe64 { (opt + 108, opt + 112) } else { (opt + 92, opt + 96) };
    let ndd = u32_at(b, ndd_off).unwrap_or(0).min(16) as usize;
    let dir = |i: usize| -> (u32, u32) {
        if i >= ndd {
            return (0, 0);
        }
        (u32_at(b, dd_off + i * 8).unwrap_or(0), u32_at(b, dd_off + i * 8 + 4).unwrap_or(0))
    };

    let sect_off = opt + opt_size;
    let mut sections = Vec::new();
    let mut names = Vec::new();
    for i in 0..nsect.min(96) {
        let s = sect_off + i * 40;
        let Some(raw_name) = b.get(s..s + 8) else { break };
        let end = raw_name.iter().position(|&c| c == 0).unwrap_or(8);
        names.push(String::from_utf8_lossy(&raw_name[..end]).into_owned());
        sections.push(Section {
            vsize: u32_at(b, s + 8).unwrap_or(0),
            va: u32_at(b, s + 12).unwrap_or(0),
            rawsize: u32_at(b, s + 16).unwrap_or(0),
            raw: u32_at(b, s + 20).unwrap_or(0),
        });
    }
    let img = Image { b, sections, headers_size };

    let mut imports = Vec::new();
    let thunk_size = if pe64 { 8 } else { 4 };
    let ord_flag = if pe64 { 1u64 << 63 } else { 1u64 << 31 };
    let read_thunks = |table_rva: u32, rva_is_va: bool| -> Vec<String> {
        let mut out = Vec::new();
        let rebase = |v: u64| -> u32 { if rva_is_va { v.wrapping_sub(image_base) as u32 } else { v as u32 } };
        let Some(mut o) = img.off(rebase(table_rva as u64)) else { return out };
        for _ in 0..65536 {
            let v = if pe64 { u64_at(b, o) } else { u32_at(b, o).map(u64::from) };
            let Some(v) = v else { break };
            if v == 0 {
                break;
            }
            if v & ord_flag != 0 {
                out.push(format!("#{}", v & 0xffff));
            } else if let Some(name) = img.cstr(rebase(v & 0x7fff_ffff).wrapping_add(2)) {
                out.push(name);
            }
            o += thunk_size;
        }
        out
    };

    let (irva, _) = dir(1);
    if irva != 0
        && let Some(mut o) = img.off(irva) {
            for _ in 0..4096 {
                let (Some(oft), Some(name), Some(ft)) = (u32_at(b, o), u32_at(b, o + 12), u32_at(b, o + 16)) else {
                    break;
                };
                if oft == 0 && name == 0 && ft == 0 {
                    break;
                }
                if let Some(dll) = img.cstr(name) {
                    let funcs = read_thunks(if oft != 0 { oft } else { ft }, false);
                    imports.push(Import { dll, delay: false, funcs });
                }
                o += 20;
            }
        }

    let (drva, _) = dir(13);
    if drva != 0
        && let Some(mut o) = img.off(drva) {
            for _ in 0..4096 {
                let (Some(attrs), Some(name), Some(int)) = (u32_at(b, o), u32_at(b, o + 4), u32_at(b, o + 16)) else {
                    break;
                };
                if name == 0 {
                    break;
                }
                // attribute bit 0 clear: the old format, where these fields hold addresses, not RVAs
                let va = attrs & 1 == 0;
                let name_rva = if va { (name as u64).wrapping_sub(image_base) as u32 } else { name };
                if let Some(dll) = img.cstr(name_rva) {
                    let funcs = read_thunks(int, va);
                    imports.push(Import { dll, delay: true, funcs });
                }
                o += 32;
            }
        }

    let clr = dir(14).0;
    let managed = if clr != 0 { managed_metadata(&img, b, clr) } else { None };
    Ok(PeInfo {
        machine,
        is_dll: characteristics & 0x2000 != 0,
        subsystem,
        is_dotnet: clr != 0,
        sections: names,
        imports,
        managed,
    })
}

/// The metadata of a .NET image: the CLI header (its MetaData directory: RVA and size at offsets 8
/// and 12) points at the metadata root.
fn managed_metadata(img: &Image, b: &[u8], clr_rva: u32) -> Option<dotnet::Metadata> {
    let o = img.off(clr_rva)?;
    let meta_rva = u32_at(b, o + 8)?;
    let meta_size = u32_at(b, o + 12)? as usize;
    let mo = img.off(meta_rva)?;
    dotnet::parse_metadata(b.get(mo..mo.checked_add(meta_size)?)?).ok()
}

/// Every DLL name an image refers to, lower case: the names written as text (`dll_refs`), the
/// DLLs it imports, and for a .NET assembly the libraries its P/Invoke metadata names, with
/// ".dll" added where the name has no extension ("SDL2" is "sdl2.dll").
pub fn image_refs(bytes: &[u8], info: Option<&PeInfo>) -> BTreeSet<String> {
    let mut out = dll_refs(bytes);
    if let Some(info) = info {
        out.extend(info.imported_dlls());
        if let Some(m) = &info.managed {
            out.extend(m.module_refs.iter().map(|n| module_ref_file(n)));
        }
    }
    out
}

/// Whether this is one of DXVK's DLLs. Most of them call Vulkan themselves; two are thin layers
/// over another DXVK DLL and never name Vulkan: d3d8.dll over d3d9.dll (it still reads DXVK's
/// settings, so it carries the "DXVK_" variable names) and d3d10core.dll over d3d11.dll.
pub fn is_dxvk_build(name: &str, refs: &BTreeSet<String>, bytes: &[u8]) -> bool {
    if refs.contains("vulkan-1.dll") {
        return true;
    }
    match name.to_ascii_lowercase().as_str() {
        "d3d8.dll" => refs.contains("d3d9.dll") && memchr::memmem::find(bytes, b"DXVK_").is_some(),
        "d3d10core.dll" => refs.contains("d3d11.dll"),
        _ => false,
    }
}

fn name_byte(c: u8) -> bool {
    c.is_ascii_alphanumeric() || matches!(c, b'_' | b'-' | b'.')
}

/// Every DLL name that appears as text in the image, lower case: ASCII ("d3d9.dll") and UTF-16
/// ("d\0" "3\0" ...), the two ways a program spells a name it passes to LoadLibrary.
pub fn dll_refs(b: &[u8]) -> BTreeSet<String> {
    let mut out = BTreeSet::new();
    for i in memchr::memchr_iter(b'.', b) {
        // ASCII
        if let Some(t) = b.get(i + 1..i + 4)
            && t.eq_ignore_ascii_case(b"dll") && !b.get(i + 4).is_some_and(|&c| c.is_ascii_alphanumeric()) {
                let mut s = i;
                while s > 0 && i - s < 64 && name_byte(b[s - 1]) {
                    s -= 1;
                }
                if s < i
                    && let Ok(name) = std::str::from_utf8(&b[s..i + 4]) {
                        push_name(&mut out, name);
                    }
                continue;
            }
        // UTF-16LE
        if let Some(t) = b.get(i..i + 8)
            && t[1] == 0
                && t[2].eq_ignore_ascii_case(&b'd')
                && t[3] == 0
                && t[4].eq_ignore_ascii_case(&b'l')
                && t[5] == 0
                && t[6].eq_ignore_ascii_case(&b'l')
                && t[7] == 0
            {
                let mut s = i;
                let mut name = Vec::new();
                while s >= 2 && name.len() < 64 && b[s - 1] == 0 && name_byte(b[s - 2]) {
                    s -= 2;
                    name.push(b[s]);
                }
                if !name.is_empty() {
                    name.reverse();
                    name.extend_from_slice(b".dll");
                    push_name(&mut out, &String::from_utf8_lossy(&name));
                }
            }
    }
    out
}

fn push_name(out: &mut BTreeSet<String>, name: &str) {
    let name = name.trim_start_matches('.').to_ascii_lowercase();
    // "x.dll" where x is at least one letter; drops things like "..dll" or "1.dll"
    if name.len() > 4 && name[..name.len() - 4].bytes().any(|c| c.is_ascii_alphabetic()) {
        out.insert(name);
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn recognizes_dxvk_layers() {
        let refs = |names: &[&str]| names.iter().map(|n| n.to_string()).collect::<BTreeSet<_>>();
        assert!(is_dxvk_build("d3d9.dll", &refs(&["vulkan-1.dll"]), b""));
        // d3d8.dll sits on d3d9.dll; it is DXVK's when it reads DXVK's settings
        assert!(is_dxvk_build("D3D8.DLL", &refs(&["d3d9.dll"]), b"..DXVK_CONFIG_FILE.."));
        assert!(!is_dxvk_build("d3d8.dll", &refs(&["d3d9.dll"]), b"no marker"));
        assert!(is_dxvk_build("d3d10core.dll", &refs(&["d3d11.dll"]), b""));
        assert!(!is_dxvk_build("d3d9.dll", &refs(&["d3d9.dll"]), b"DXVK_"));
    }

    /// A minimal PE32+ image with one section holding a CLR header and the given metadata.
    fn managed_pe(meta: &[u8]) -> Vec<u8> {
        let mut f = vec![0u8; 0x200];
        f[0..2].copy_from_slice(b"MZ");
        f[0x3c..0x40].copy_from_slice(&0x80u32.to_le_bytes());
        f[0x80..0x84].copy_from_slice(b"PE\0\0");
        let coff = 0x84;
        f[coff..coff + 2].copy_from_slice(&0x8664u16.to_le_bytes());
        f[coff + 2..coff + 4].copy_from_slice(&1u16.to_le_bytes());
        f[coff + 16..coff + 18].copy_from_slice(&240u16.to_le_bytes());
        f[coff + 18..coff + 20].copy_from_slice(&0x0022u16.to_le_bytes());
        let opt = 0x98;
        f[opt..opt + 2].copy_from_slice(&0x20bu16.to_le_bytes());
        f[opt + 32..opt + 36].copy_from_slice(&0x1000u32.to_le_bytes());
        f[opt + 36..opt + 40].copy_from_slice(&0x200u32.to_le_bytes());
        f[opt + 60..opt + 64].copy_from_slice(&0x200u32.to_le_bytes());
        f[opt + 68..opt + 70].copy_from_slice(&3u16.to_le_bytes());
        f[opt + 108..opt + 112].copy_from_slice(&16u32.to_le_bytes());
        let dd14 = opt + 112 + 14 * 8;
        f[dd14..dd14 + 4].copy_from_slice(&0x1000u32.to_le_bytes());
        f[dd14 + 4..dd14 + 8].copy_from_slice(&72u32.to_le_bytes());
        let mut body = vec![0u8; 72];
        body[0..4].copy_from_slice(&72u32.to_le_bytes());
        body[8..12].copy_from_slice(&(0x1000u32 + 72).to_le_bytes());
        body[12..16].copy_from_slice(&(meta.len() as u32).to_le_bytes());
        body[16..20].copy_from_slice(&1u32.to_le_bytes());
        body.extend_from_slice(meta);
        let raw = body.len().next_multiple_of(0x200);
        body.resize(raw, 0);
        let sh = opt + 240;
        f[sh..sh + 6].copy_from_slice(b".text\0");
        f[sh + 8..sh + 12].copy_from_slice(&(meta.len() as u32 + 72).to_le_bytes());
        f[sh + 12..sh + 16].copy_from_slice(&0x1000u32.to_le_bytes());
        f[sh + 16..sh + 20].copy_from_slice(&(raw as u32).to_le_bytes());
        f[sh + 20..sh + 24].copy_from_slice(&0x200u32.to_le_bytes());
        f.extend_from_slice(&body);
        f
    }

    #[test]
    fn managed_assembly_names_its_native_libraries() {
        let bytes = managed_pe(&dotnet::sample::metadata(false));
        let info = parse(&bytes).unwrap();
        assert!(info.is_dotnet);
        let m = info.managed.as_ref().unwrap();
        assert_eq!(m.pinvoke_modules, ["SDL2", "libSkiaSharp"]);
        let refs = image_refs(&bytes, Some(&info));
        assert!(refs.contains("sdl2.dll"));
        assert!(refs.contains("libskiasharp.dll"));
        assert!(refs.contains("kernel32.dll"));
        // a native image has no metadata to read
        assert!(parse(&managed_pe(b"junk")).unwrap().managed.is_none());
    }

    #[test]
    fn finds_ascii_and_utf16_names() {
        let mut b = b"xx\0d3d9.dll\0LoadLibrary\0\0\0".to_vec();
        for c in "XINPUT1_3.DLL".bytes() {
            b.push(c);
            b.push(0);
        }
        b.extend_from_slice(b"\0\0 notadll.dllx ..dll");
        let r = dll_refs(&b);
        assert!(r.contains("d3d9.dll"));
        assert!(r.contains("xinput1_3.dll"));
        assert!(!r.iter().any(|n| n.starts_with("notadll")));
        assert_eq!(r.len(), 2);
    }
}
