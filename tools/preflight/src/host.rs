//! What the Linux machine has: the shared libraries a relinked program loads at run time (GPU,
//! sound, Steam), for both word sizes.

use std::collections::HashSet;
use std::env;
use std::path::{Path, PathBuf};
use std::process::Command;

use crate::pe::Machine;

#[derive(Debug, Default)]
pub struct Host {
    lib64: HashSet<String>,
    lib32: HashSet<String>,
    pub steamclient: Option<PathBuf>,
    pub display: bool,
}

const DIRS64: &[&str] = &["/usr/lib", "/usr/lib64", "/usr/lib/x86_64-linux-gnu", "/lib/x86_64-linux-gnu", "/lib64"];
const DIRS32: &[&str] = &["/usr/lib32", "/usr/lib/i386-linux-gnu", "/lib/i386-linux-gnu", "/usr/lib/i686-linux-gnu"];

impl Host {
    pub fn probe() -> Host {
        let mut h = Host::default();
        // ldconfig knows the word size of every library it lists: "(libc6,x86-64)" or "(libc6)"
        for ldconfig in ["ldconfig", "/sbin/ldconfig", "/usr/sbin/ldconfig"] {
            let Ok(out) = Command::new(ldconfig).arg("-p").output() else { continue };
            for line in String::from_utf8_lossy(&out.stdout).lines() {
                let line = line.trim();
                let Some((name, rest)) = line.split_once(' ') else { continue };
                if rest.contains("x86-64") {
                    h.lib64.insert(name.to_string());
                } else if rest.starts_with("(libc6)") {
                    h.lib32.insert(name.to_string());
                }
            }
            break;
        }
        let home = env::var_os("HOME").map(PathBuf::from).unwrap_or_default();
        // the same places runtime/steamclient.c looks in
        h.steamclient = env::var_os("ANYWIN_STEAMCLIENT")
            .map(PathBuf::from)
            .into_iter()
            .chain([".steam/sdk64", ".local/share/Steam/linux64", ".steam/steam/linux64"].iter().map(|d| home.join(d).join("steamclient.so")))
            .find(|p| p.is_file());
        h.display = env::var_os("DISPLAY").is_some() || env::var_os("WAYLAND_DISPLAY").is_some();
        h
    }

    /// Whether a shared library of the program's word size is installed.
    pub fn has(&self, lib: &str, m: Machine) -> bool {
        let (set, dirs) = if m == Machine::X86 { (&self.lib32, DIRS32) } else { (&self.lib64, DIRS64) };
        set.contains(lib) || dirs.iter().any(|d| Path::new(d).join(lib).exists())
    }
}

/// Package names that provide a library, for the distributions people use most.
pub fn package_hint(lib: &str, m: Machine) -> String {
    let b32 = m == Machine::X86;
    let (arch, deb, fedora) = match lib {
        "libvulkan.so.1" => ("vulkan-icd-loader", "libvulkan1", "vulkan-loader"),
        "libGL.so.1" => ("libglvnd", "libgl1", "libglvnd-glx"),
        "libX11.so.6" => ("libx11", "libx11-6", "libX11"),
        "libxcb.so.1" => ("libxcb", "libxcb1", "libxcb"),
        "libpulse-simple.so.0" => ("libpulse", "libpulse0", "pulseaudio-libs"),
        _ => return lib.to_string(),
    };
    if b32 {
        format!("Arch: lib32-{arch} · Debian/Ubuntu: {deb}:i386 · Fedora: {fedora}.i686")
    } else {
        format!("Arch: {arch} · Debian/Ubuntu: {deb} · Fedora: {fedora}")
    }
}
