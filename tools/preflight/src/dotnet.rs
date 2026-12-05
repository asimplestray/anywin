//! .NET parts of a game: the metadata of a managed assembly (which native libraries its P/Invoke
//! methods name), the apphost of a .NET (Core) game, and the native assets its deps.json lists.
//!
//! The relinker never embeds a managed assembly, and a managed assembly calls native code by name
//! (`[DllImport("SDL2")]`). Those names live in its metadata, so this module reads them: the
//! ModuleRef table (table 0x1A) holds the library names, and the ImplMap table (0x1C) says which
//! of them the P/Invoke methods use. Layout: ECMA-335 II.24 (metadata root and streams) and II.22
//! (table row layouts). Every read is bounds-checked: a damaged image yields an error, not a panic.

use std::path::{Path, PathBuf};

/// What a managed assembly's metadata says about native libraries.
#[derive(Clone, Debug, Default, PartialEq, Eq)]
pub struct Metadata {
    /// Every ModuleRef name, as written (its P/Invoke scopes, and any other module it names).
    pub module_refs: Vec<String>,
    /// The ModuleRef names that an ImplMap row (a P/Invoke method) points at.
    pub pinvoke_modules: Vec<String>,
}

const BSJB: u32 = 0x424A_5342;
const TABLES: usize = 64;

// Table numbers used by the layouts below.
const MODULE: u8 = 0x00;
const TYPE_REF: u8 = 0x01;
const TYPE_DEF: u8 = 0x02;
const FIELD: u8 = 0x04;
const METHOD_DEF: u8 = 0x06;
const PARAM: u8 = 0x08;
const INTERFACE_IMPL: u8 = 0x09;
const MEMBER_REF: u8 = 0x0A;
const EVENT: u8 = 0x14;
const PROPERTY: u8 = 0x17;
const MODULE_REF: u8 = 0x1A;
const TYPE_SPEC: u8 = 0x1B;
const IMPL_MAP: u8 = 0x1C;
const ASSEMBLY: u8 = 0x20;
const ASSEMBLY_REF: u8 = 0x23;
const FILE: u8 = 0x26;
const EXPORTED_TYPE: u8 = 0x27;
const GENERIC_PARAM: u8 = 0x2A;
const METHOD_SPEC: u8 = 0x2B;
const GENERIC_PARAM_CONSTRAINT: u8 = 0x2C;

/// A coded index: `bits` tag bits, then a row index into one of `tables`.
#[derive(Clone, Copy)]
struct Coded {
    bits: u32,
    tables: &'static [u8],
}

const RESOLUTION_SCOPE: Coded = Coded { bits: 2, tables: &[MODULE, MODULE_REF, ASSEMBLY_REF, TYPE_REF] };
const TYPE_DEF_OR_REF: Coded = Coded { bits: 2, tables: &[TYPE_DEF, TYPE_REF, TYPE_SPEC] };
const HAS_CONSTANT: Coded = Coded { bits: 2, tables: &[FIELD, PARAM, PROPERTY] };
const HAS_CUSTOM_ATTRIBUTE: Coded = Coded {
    bits: 5,
    tables: &[
        METHOD_DEF, FIELD, TYPE_REF, TYPE_DEF, PARAM, INTERFACE_IMPL, MEMBER_REF, MODULE, 0x0E, PROPERTY, EVENT, 0x11,
        MODULE_REF, TYPE_SPEC, ASSEMBLY, ASSEMBLY_REF, FILE, EXPORTED_TYPE, 0x28, GENERIC_PARAM, GENERIC_PARAM_CONSTRAINT,
        METHOD_SPEC,
    ],
};
const HAS_FIELD_MARSHAL: Coded = Coded { bits: 1, tables: &[FIELD, PARAM] };
const HAS_DECL_SECURITY: Coded = Coded { bits: 2, tables: &[TYPE_DEF, METHOD_DEF, ASSEMBLY] };
const MEMBER_REF_PARENT: Coded = Coded { bits: 3, tables: &[TYPE_DEF, TYPE_REF, MODULE_REF, METHOD_DEF, TYPE_SPEC] };
const HAS_SEMANTICS: Coded = Coded { bits: 1, tables: &[EVENT, PROPERTY] };
const METHOD_DEF_OR_REF: Coded = Coded { bits: 1, tables: &[METHOD_DEF, MEMBER_REF] };
const MEMBER_FORWARDED: Coded = Coded { bits: 1, tables: &[FIELD, METHOD_DEF] };
const CUSTOM_ATTRIBUTE_TYPE: Coded = Coded { bits: 3, tables: &[METHOD_DEF, MEMBER_REF] };

/// Row counts and heap index widths of a `#~` stream: what decides every row's size.
struct Sizes {
    rows: [u32; TABLES],
    strings: usize,
    guid: usize,
    blob: usize,
}

impl Sizes {
    /// A simple index: 2 bytes unless the target table has 65536 rows or more.
    fn simple(&self, table: u8) -> usize {
        if self.rows[table as usize] < 1 << 16 { 2 } else { 4 }
    }

    /// A coded index: 2 bytes when every target table has fewer than 2^(16 - tag bits) rows.
    fn coded(&self, c: Coded) -> usize {
        let max = c.tables.iter().map(|&t| self.rows[t as usize]).max().unwrap_or(0);
        if u64::from(max) < 1u64 << (16 - c.bits) { 2 } else { 4 }
    }

    /// Bytes per row of a table, for the tables that come before the ones this module reads
    /// (0x00 to 0x1C, ECMA-335 II.22). None for a table without a layout here.
    fn row_size(&self, table: u8) -> Option<usize> {
        let (s, g, b) = (self.strings, self.guid, self.blob);
        let si = |t: u8| self.simple(t);
        let ci = |c: Coded| self.coded(c);
        Some(match table {
            0x00 => 2 + s + 3 * g,                                           // Module
            0x01 => ci(RESOLUTION_SCOPE) + 2 * s,                            // TypeRef
            0x02 => 4 + 2 * s + ci(TYPE_DEF_OR_REF) + si(FIELD) + si(METHOD_DEF), // TypeDef
            0x03 => si(FIELD),                                               // FieldPtr
            0x04 => 2 + s + b,                                               // Field
            0x05 => si(METHOD_DEF),                                          // MethodPtr
            0x06 => 4 + 2 + 2 + s + b + si(PARAM),                           // MethodDef
            0x07 => si(PARAM),                                               // ParamPtr
            0x08 => 2 + 2 + s,                                               // Param
            0x09 => si(TYPE_DEF) + ci(TYPE_DEF_OR_REF),                      // InterfaceImpl
            0x0A => ci(MEMBER_REF_PARENT) + s + b,                           // MemberRef
            0x0B => 1 + 1 + ci(HAS_CONSTANT) + b,                            // Constant
            0x0C => ci(HAS_CUSTOM_ATTRIBUTE) + ci(CUSTOM_ATTRIBUTE_TYPE) + b, // CustomAttribute
            0x0D => ci(HAS_FIELD_MARSHAL) + b,                               // FieldMarshal
            0x0E => 2 + ci(HAS_DECL_SECURITY) + b,                           // DeclSecurity
            0x0F => 2 + 4 + si(TYPE_DEF),                                    // ClassLayout
            0x10 => 4 + si(FIELD),                                           // FieldLayout
            0x11 => b,                                                       // StandAloneSig
            0x12 => si(TYPE_DEF) + si(EVENT),                                // EventMap
            0x13 => si(EVENT),                                               // EventPtr
            0x14 => 2 + s + ci(TYPE_DEF_OR_REF),                             // Event
            0x15 => si(TYPE_DEF) + si(PROPERTY),                             // PropertyMap
            0x16 => si(PROPERTY),                                            // PropertyPtr
            0x17 => 2 + s + b,                                               // Property
            0x18 => 2 + si(METHOD_DEF) + ci(HAS_SEMANTICS),                  // MethodSemantics
            0x19 => si(TYPE_DEF) + ci(METHOD_DEF_OR_REF) + ci(METHOD_DEF_OR_REF), // MethodImpl
            0x1A => s,                                                       // ModuleRef
            0x1B => b,                                                       // TypeSpec
            0x1C => 2 + ci(MEMBER_FORWARDED) + s + si(MODULE_REF),           // ImplMap
            _ => return None,
        })
    }

    /// Offset of the first row of `target`, given where the table data starts.
    fn table_start(&self, data: usize, target: u8) -> Option<usize> {
        let mut off = data;
        for t in 0..target {
            let n = self.rows[t as usize] as usize;
            if n > 0 {
                off = off.checked_add(n.checked_mul(self.row_size(t)?)?)?;
            }
        }
        Some(off)
    }
}

fn le16(b: &[u8], o: usize) -> Option<usize> {
    b.get(o..o.checked_add(2)?).map(|s| u16::from_le_bytes([s[0], s[1]]) as usize)
}

fn le32(b: &[u8], o: usize) -> Option<u32> {
    b.get(o..o.checked_add(4)?).map(|s| u32::from_le_bytes([s[0], s[1], s[2], s[3]]))
}

fn le64(b: &[u8], o: usize) -> Option<u64> {
    b.get(o..o.checked_add(8)?).map(|s| u64::from_le_bytes(s.try_into().unwrap()))
}

/// A heap index of `width` bytes at `o`.
fn index_at(b: &[u8], o: usize, width: usize) -> Option<usize> {
    if width == 4 { le32(b, o).map(|v| v as usize) } else { le16(b, o) }
}

/// The NUL-terminated string at `idx` of the #Strings heap (index 0 is the empty string).
fn string_at(heap: &[u8], idx: usize) -> Option<String> {
    if idx == 0 {
        return Some(String::new());
    }
    let tail = heap.get(idx..)?;
    let end = tail.iter().position(|&c| c == 0)?;
    Some(String::from_utf8_lossy(&tail[..end]).into_owned())
}

/// Reads the metadata of a managed assembly: `meta` starts at the "BSJB" signature (the
/// metadata root the CLI header points at).
pub fn parse_metadata(meta: &[u8]) -> Result<Metadata, String> {
    parse(meta).ok_or_else(|| "damaged or unsupported .NET metadata".to_string())
}

fn parse(m: &[u8]) -> Option<Metadata> {
    if le32(m, 0)? != BSJB {
        return None;
    }
    // Signature, major, minor, reserved, Length, Version (padded to 4), Flags, Streams, headers
    let version_len = le32(m, 12)? as usize;
    let after_version = 16usize.checked_add(version_len.checked_add(3)? & !3)?;
    let streams = le16(m, after_version + 2)?;
    let mut o = after_version + 4;

    let mut tables: Option<&[u8]> = None;
    let mut strings: &[u8] = &[];
    for _ in 0..streams {
        let off = le32(m, o)? as usize;
        let size = le32(m, o + 4)? as usize;
        let name_at = o + 8;
        let nul = m.get(name_at..)?.iter().position(|&c| c == 0)?;
        let name = &m[name_at..name_at + nul];
        o = name_at + (nul + 1).div_ceil(4) * 4;
        // a stream outside the image is skipped; a table stream that is missing ends the read
        let Some(data) = off.checked_add(size).and_then(|end| m.get(off..end)) else { continue };
        match name {
            b"#~" | b"#-" => tables = Some(data),
            b"#Strings" => strings = data,
            _ => {}
        }
    }
    read_tables(tables?, strings)
}

fn read_tables(t: &[u8], strings: &[u8]) -> Option<Metadata> {
    // Reserved(4), major, minor, HeapSizes, Reserved, Valid(8), Sorted(8), then one row count per
    // table bit set in Valid
    let heap_sizes = *t.get(6)?;
    let valid = le64(t, 8)?;
    let mut sizes = Sizes {
        rows: [0; TABLES],
        strings: if heap_sizes & 0x01 != 0 { 4 } else { 2 },
        guid: if heap_sizes & 0x02 != 0 { 4 } else { 2 },
        blob: if heap_sizes & 0x04 != 0 { 4 } else { 2 },
    };
    let mut p = 24;
    for (i, row) in sizes.rows.iter_mut().enumerate() {
        if valid >> i & 1 == 1 {
            *row = le32(t, p)?;
            p += 4;
        }
    }

    let mut out = Metadata::default();
    let n_refs = sizes.rows[MODULE_REF as usize] as usize;
    let refs_at = sizes.table_start(p, MODULE_REF)?;
    for r in 0..n_refs {
        let idx = index_at(t, refs_at + r * sizes.strings, sizes.strings)?;
        out.module_refs.push(string_at(strings, idx)?);
    }

    // ImplMap: MappingFlags(2), MemberForwarded, ImportName, ImportScope (a 1-based ModuleRef row)
    let n_maps = sizes.rows[IMPL_MAP as usize] as usize;
    let maps_at = sizes.table_start(p, IMPL_MAP)?;
    let row = 2 + sizes.coded(MEMBER_FORWARDED) + sizes.strings + sizes.simple(MODULE_REF);
    let scope_at = 2 + sizes.coded(MEMBER_FORWARDED) + sizes.strings;
    for r in 0..n_maps {
        let base = maps_at + r * row;
        let scope = index_at(t, base + scope_at, sizes.simple(MODULE_REF))?;
        if let Some(name) = scope.checked_sub(1).and_then(|i| out.module_refs.get(i)) {
            if !out.pinvoke_modules.contains(name) {
                out.pinvoke_modules.push(name.clone());
            }
        }
    }
    Some(out)
}

/// Whether a native DLL belongs to the .NET runtime itself (the host, the CLR, its debugging and
/// diagnostics helpers), which a relinked game does not load and the relinker cannot run.
pub fn is_runtime_file(name: &str) -> bool {
    const PREFIXES: &[&str] = &[
        "hostfxr",
        "hostpolicy",
        "coreclr",
        "clrjit",
        "clretwrc",
        "createdump",
        "dbgshim",
        "mscor",
        "msquic",
        "microsoft.diasymreader.native",
        "system.io.compression.native",
    ];
    let n = name.to_ascii_lowercase();
    PREFIXES.iter().any(|p| n.starts_with(p))
}

/// The files that make a .NET (Core, 5 and later) game's folder: a native apphost next to the
/// runtime files (hostfxr.dll or coreclr.dll) and a `*.runtimeconfig.json`.
#[derive(Clone, Debug, Default)]
pub struct AppHost {
    /// Every `*.deps.json` in the folder.
    pub deps: Vec<PathBuf>,
}

impl AppHost {
    pub fn find(dir: &Path) -> Option<AppHost> {
        let rd = std::fs::read_dir(dir).ok()?;
        let mut names = Vec::new();
        let mut deps = Vec::new();
        for e in rd.flatten() {
            let name = e.file_name().to_string_lossy().to_ascii_lowercase();
            if name.ends_with(".deps.json") {
                deps.push(e.path());
            }
            names.push(name);
        }
        let runtime = names.iter().any(|n| n == "hostfxr.dll" || n == "coreclr.dll");
        let config = names.iter().any(|n| n.ends_with(".runtimeconfig.json"));
        (runtime && config).then(|| {
            deps.sort();
            AppHost { deps }
        })
    }
}

/// The native files a deps.json lists (its `native` and `runtimeTargets` entries, such as
/// `runtimes/win-x64/native/SDL2.dll`): their lower-case file names.
pub fn deps_native_names(json: &[u8]) -> Vec<String> {
    fn walk(v: &serde_json::Value, out: &mut Vec<String>) {
        let Some(map) = v.as_object() else { return };
        for (key, val) in map {
            if key == "native" || key == "runtimeTargets" {
                for path in val.as_object().into_iter().flat_map(|m| m.keys()) {
                    let name = path.rsplit('/').next().unwrap_or(path).to_ascii_lowercase();
                    if name.ends_with(".dll") {
                        out.push(name);
                    }
                }
            } else {
                walk(val, out);
            }
        }
    }
    let mut out = Vec::new();
    if let Ok(v) = serde_json::from_slice::<serde_json::Value>(json) {
        walk(&v, &mut out);
    }
    out.sort();
    out.dedup();
    out
}

/// A metadata blob built in the tests, laid out the way a compiler writes it.
#[cfg(test)]
pub mod sample {
    /// A `#~` stream with a Module, a TypeDef, a MethodDef, three ModuleRef rows ("SDL2",
    /// "libSkiaSharp", "kernel32") and two ImplMap rows that use the first two. With `wide`, the
    /// #Strings heap is indexed with 4-byte indices, which changes the size of every row that
    /// holds one.
    pub fn metadata(wide: bool) -> Vec<u8> {
        let w = if wide { 4 } else { 2 };
        let strings = b"\0SDL2\0libSkiaSharp\0kernel32\0Main\0".to_vec();
        let at = |s: &str| -> u32 {
            let mut pat = vec![0u8];
            pat.extend_from_slice(s.as_bytes());
            pat.push(0);
            strings.windows(pat.len()).position(|x| x == pat.as_slice()).unwrap() as u32 + 1
        };
        let put = |t: &mut Vec<u8>, v: u32, w: usize| {
            if w == 4 { t.extend_from_slice(&v.to_le_bytes()) } else { t.extend_from_slice(&(v as u16).to_le_bytes()) }
        };

        let mut t = vec![0u8; 4];
        t.extend_from_slice(&[2, 0, u8::from(wide), 1]);
        let valid: u64 = (1 << 0x00) | (1 << 0x02) | (1 << 0x06) | (1 << 0x1A) | (1 << 0x1C);
        t.extend_from_slice(&valid.to_le_bytes());
        t.extend_from_slice(&[0; 8]);
        for rows in [1u32, 1, 1, 3, 2] {
            t.extend_from_slice(&rows.to_le_bytes());
        }
        // Module: Generation, Name, Mvid, EncId, EncBaseId
        t.extend_from_slice(&[0, 0]);
        put(&mut t, at("kernel32"), w);
        t.extend_from_slice(&[0; 6]);
        // TypeDef: Flags, TypeName, TypeNamespace, Extends, FieldList, MethodList
        t.extend_from_slice(&[0; 4]);
        put(&mut t, at("Main"), w);
        put(&mut t, 0, w);
        t.extend_from_slice(&[0; 6]);
        let n = t.len();
        t[n - 2..].copy_from_slice(&1u16.to_le_bytes());
        // MethodDef: RVA, ImplFlags, Flags, Name, Signature, ParamList
        t.extend_from_slice(&[0; 8]);
        put(&mut t, at("Main"), w);
        t.extend_from_slice(&[0; 4]);
        // ModuleRef rows
        for name in ["SDL2", "libSkiaSharp", "kernel32"] {
            put(&mut t, at(name), w);
        }
        // ImplMap: MappingFlags, MemberForwarded (MethodDef row 1: 1 << 1 | 1), ImportName, ImportScope
        for scope in [1u16, 2] {
            t.extend_from_slice(&[0, 0]);
            t.extend_from_slice(&3u16.to_le_bytes());
            put(&mut t, at("Main"), w);
            t.extend_from_slice(&scope.to_le_bytes());
        }

        // Metadata root: BSJB, 1.1, reserved, Length + Version (12 bytes), Flags, Streams
        let mut root = Vec::new();
        root.extend_from_slice(&0x424A_5342u32.to_le_bytes());
        root.extend_from_slice(&[1, 0, 1, 0, 0, 0, 0, 0]);
        let version = b"v4.0.30319\0\0";
        root.extend_from_slice(&(version.len() as u32).to_le_bytes());
        root.extend_from_slice(version);
        root.extend_from_slice(&[0, 0, 2, 0]);
        // stream headers: "#~" (name padded to 4), "#Strings" (name padded to 12)
        let headers = 8 + 4 + 8 + 12;
        let tables_at = root.len() + headers;
        let strings_at = tables_at + t.len().next_multiple_of(4);
        root.extend_from_slice(&(tables_at as u32).to_le_bytes());
        root.extend_from_slice(&(t.len() as u32).to_le_bytes());
        root.extend_from_slice(b"#~\0\0");
        root.extend_from_slice(&(strings_at as u32).to_le_bytes());
        root.extend_from_slice(&(strings.len().next_multiple_of(4) as u32).to_le_bytes());
        root.extend_from_slice(b"#Strings\0\0\0\0");
        root.extend_from_slice(&t);
        root.resize(tables_at + t.len().next_multiple_of(4), 0);
        root.extend_from_slice(&strings);
        root.resize(strings_at + strings.len().next_multiple_of(4), 0);
        root
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn reads_module_refs_and_pinvoke_scopes() {
        for wide in [false, true] {
            let m = parse_metadata(&sample::metadata(wide)).unwrap();
            assert_eq!(m.module_refs, ["SDL2", "libSkiaSharp", "kernel32"], "wide={wide}");
            assert_eq!(m.pinvoke_modules, ["SDL2", "libSkiaSharp"], "wide={wide}");
        }
    }

    #[test]
    fn index_widths_follow_the_row_counts() {
        let mut s = Sizes { rows: [0; TABLES], strings: 2, guid: 2, blob: 2 };
        // simple: 2 bytes below 65536 rows
        s.rows[TYPE_DEF as usize] = 65535;
        assert_eq!(s.simple(TYPE_DEF), 2);
        s.rows[TYPE_DEF as usize] = 65536;
        assert_eq!(s.simple(TYPE_DEF), 4);
        // coded, 2 tag bits: 2 bytes below 2^14 rows, 4 from there on
        s.rows = [0; TABLES];
        s.rows[TYPE_DEF as usize] = (1 << 14) - 1;
        assert_eq!(s.coded(TYPE_DEF_OR_REF), 2);
        s.rows[TYPE_DEF as usize] = 1 << 14;
        assert_eq!(s.coded(TYPE_DEF_OR_REF), 4);
        // coded, 5 tag bits (HasCustomAttribute): the limit is 2^11 rows
        s.rows = [0; TABLES];
        s.rows[METHOD_SPEC as usize] = (1 << 11) - 1;
        assert_eq!(s.coded(HAS_CUSTOM_ATTRIBUTE), 2);
        s.rows[METHOD_SPEC as usize] = 1 << 11;
        assert_eq!(s.coded(HAS_CUSTOM_ATTRIBUTE), 4);
    }

    #[test]
    fn row_sizes_follow_the_heap_and_index_widths() {
        let mut s = Sizes { rows: [0; TABLES], strings: 2, guid: 2, blob: 2 };
        assert_eq!(s.row_size(MODULE).unwrap(), 2 + 2 + 3 * 2);
        assert_eq!(s.row_size(TYPE_DEF).unwrap(), 4 + 2 + 2 + 2 + 2 + 2);
        assert_eq!(s.row_size(METHOD_DEF).unwrap(), 4 + 2 + 2 + 2 + 2 + 2);
        assert_eq!(s.row_size(IMPL_MAP).unwrap(), 2 + 2 + 2 + 2);
        s.strings = 4;
        s.guid = 4;
        assert_eq!(s.row_size(MODULE).unwrap(), 2 + 4 + 3 * 4);
        assert_eq!(s.row_size(MODULE_REF).unwrap(), 4);
        assert!(s.row_size(0x1D).is_none());
    }

    #[test]
    fn damaged_metadata_is_an_error_not_a_panic() {
        let full = sample::metadata(false);
        assert!(parse_metadata(&full).is_ok());
        for n in 0..full.len() {
            let _ = parse_metadata(&full[..n]);
        }
        assert!(parse_metadata(b"MZ not metadata at all").is_err());
    }

    #[test]
    fn native_names_from_deps_json() {
        let json = br#"{
            "targets": { ".NETCoreApp,Version=v6.0/win-x64": {
                "Game/1.0": { "runtime": { "Game.dll": {} } },
                "SkiaSharp/2.80": { "native": { "runtimes/win-x64/native/libSkiaSharp.dll": {} } },
                "runtimepack/6.0": { "runtimeTargets": { "runtimes/win-x64/native/SDL2.dll": {}, "x/y.so": {} } }
            } }
        }"#;
        assert_eq!(deps_native_names(json), ["libskiasharp.dll", "sdl2.dll"]);
        assert!(deps_native_names(b"not json").is_empty());
    }

    #[test]
    fn runtime_files_are_recognised() {
        assert!(is_runtime_file("hostfxr.dll"));
        assert!(is_runtime_file("mscordaccore_amd64_amd64_6.0.dll"));
        assert!(!is_runtime_file("SDL2.dll"));
        assert!(!is_runtime_file("steam_api64.dll"));
    }
}
