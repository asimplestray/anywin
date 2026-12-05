//! DXVK releases: downloading one, and copying its DLLs into a game folder.

use std::fs;
use std::io::Read;
use std::path::{Path, PathBuf};
use std::sync::Arc;
use std::sync::atomic::{AtomicU64, Ordering};

use crate::pe::{self, Machine};

/// Finds `dll` of the right build in what the user picked: the release folder itself
/// (dxvk-x.y/x64/d3d11.dll), the build folder (x64/d3d11.dll), or a folder holding the release.
fn find(src: &Path, dll: &str, machine: Machine) -> Option<PathBuf> {
    let sub = machine.dxvk_folder();
    let mut cands = vec![src.join(sub).join(dll), src.join(dll)];
    if let Ok(rd) = fs::read_dir(src) {
        for e in rd.flatten() {
            if e.path().is_dir() {
                cands.push(e.path().join(sub).join(dll));
            }
        }
    }
    cands.into_iter().find(|p| p.is_file() && pe::quick_machine(p).is_some_and(|(m, _)| m == machine))
}

/// Copies each DLL into `dest`. A file already there is kept as `<name>.orig` (or `.orig2`, ...).
/// Returns one line per DLL saying what happened; fails before copying anything when a DLL of the
/// right build is not in `src`.
pub fn copy(src: &Path, dlls: &[String], machine: Machine, dest: &Path) -> Result<Vec<String>, String> {
    let mut plan = Vec::new();
    let mut missing = Vec::new();
    for d in dlls {
        match find(src, d, machine) {
            Some(p) => {
                let dxvk = fs::read(&p).map(|b| pe::is_dxvk_build(d, &pe::dll_refs(&b), &b)).unwrap_or(false);
                if !dxvk {
                    return Err(format!("{} is not a DXVK build", p.display()));
                }
                plan.push((d, p));
            }
            None => missing.push(d.as_str()),
        }
    }
    if !missing.is_empty() {
        return Err(format!(
            "no {} build of {} in {} (pick the extracted DXVK folder, the one with x64 and x32 inside)",
            machine.bits(),
            missing.join(", "),
            src.display()
        ));
    }
    let mut done = Vec::new();
    for (d, from) in plan {
        let to = dest.join(d);
        if to.exists() {
            let mut n = 1;
            let backup = loop {
                let b = dest.join(if n == 1 { format!("{d}.orig") } else { format!("{d}.orig{n}") });
                if !b.exists() {
                    break b;
                }
                n += 1;
            };
            fs::rename(&to, &backup).map_err(|e| format!("could not move the old {d} aside: {e}"))?;
            done.push(format!("kept the old {d} as {}", backup.file_name().unwrap().to_string_lossy()));
        }
        fs::copy(&from, &to).map_err(|e| format!("could not copy {}: {e}", from.display()))?;
        done.push(format!("copied {} to {}", from.display(), to.display()));
    }
    Ok(done)
}

/// The release offered first. Newer releases are listed too, and any release can be picked.
pub const RECOMMENDED: &str = "2.4.1";

const REPO: &str = "doitsujin/dxvk";
/// A plain client name: nothing about the user goes to GitHub.
const USER_AGENT: &str = "anywin-preflight";

#[derive(Clone, Debug, PartialEq, Eq)]
pub struct Release {
    /// "2.4.1"
    pub version: String,
    /// The Windows build, "dxvk-2.4.1.tar.gz" (not the native Linux or Steam Runtime builds).
    pub url: String,
    pub size: u64,
    pub prerelease: bool,
}

impl Release {
    /// A release known only by its version: the download URL follows GitHub's fixed pattern, so it
    /// works without asking the API (which limits unauthenticated clients to 60 requests an hour).
    pub fn by_version(version: &str) -> Release {
        Release {
            version: version.to_string(),
            url: format!("https://github.com/{REPO}/releases/download/v{version}/dxvk-{version}.tar.gz"),
            size: 0,
            prerelease: false,
        }
    }
}

fn agent() -> ureq::Agent {
    // ureq is built without a TLS provider of its own: use ring (rustls marks it deprecated only
    // because it lacks post-quantum key exchange, which a public download does not need)
    #[allow(deprecated)]
    let _ = rustls::crypto::ring::default_provider().install_default();
    ureq::Agent::config_builder()
        .user_agent(USER_AGENT)
        .timeout_connect(Some(std::time::Duration::from_secs(15)))
        .build()
        .into()
}

/// Every DXVK release with a Windows build, newest first.
pub fn releases() -> Result<Vec<Release>, String> {
    let url = format!("https://api.github.com/repos/{REPO}/releases?per_page=100");
    let mut resp = agent()
        .get(&url)
        .header("Accept", "application/vnd.github+json")
        .call()
        .map_err(|e| format!("could not reach GitHub: {e}"))?;
    let text = resp.body_mut().with_config().limit(16 << 20).read_to_string().map_err(|e| e.to_string())?;
    parse_releases(&text)
}

fn parse_releases(text: &str) -> Result<Vec<Release>, String> {
    let json: serde_json::Value = serde_json::from_str(text).map_err(|e| format!("unexpected answer from GitHub: {e}"))?;
    let list = json.as_array().ok_or("unexpected answer from GitHub")?;
    let mut out = Vec::new();
    for r in list {
        let tag = r["tag_name"].as_str().unwrap_or_default();
        let version = tag.trim_start_matches('v').to_string();
        let want = format!("dxvk-{version}.tar.gz");
        let Some(asset) = r["assets"].as_array().into_iter().flatten().find(|a| a["name"].as_str() == Some(want.as_str())) else {
            continue;
        };
        out.push(Release {
            url: asset["browser_download_url"].as_str().unwrap_or_default().to_string(),
            size: asset["size"].as_u64().unwrap_or(0),
            prerelease: r["prerelease"].as_bool().unwrap_or(false),
            version,
        });
    }
    if out.is_empty() {
        return Err("GitHub listed no DXVK release with a Windows build".into());
    }
    Ok(out)
}

/// Where downloaded releases are kept: ~/.cache/anywin-preflight/dxvk/<version>/{x64,x32}.
pub fn cache_dir(version: &str) -> PathBuf {
    let base = std::env::var_os("XDG_CACHE_HOME")
        .map(PathBuf::from)
        .or_else(|| std::env::var_os("HOME").map(|h| PathBuf::from(h).join(".cache")))
        .unwrap_or_else(std::env::temp_dir);
    base.join("anywin-preflight").join("dxvk").join(version)
}

/// Progress of a download, readable from another thread.
#[derive(Default)]
pub struct Progress {
    pub done: AtomicU64,
    pub total: AtomicU64,
}

/// Downloads a release (or takes it from the cache) and returns the folder holding its x64 and x32
/// DLLs, ready for [`copy`].
pub fn fetch(release: &Release, progress: &Arc<Progress>) -> Result<PathBuf, String> {
    let dir = cache_dir(&release.version);
    if dir.join("x64").join("d3d11.dll").is_file() && dir.join("x32").join("d3d11.dll").is_file() {
        return Ok(dir);
    }
    let resp = agent().get(&release.url).call().map_err(|e| match e {
        ureq::Error::StatusCode(404) => format!("DXVK {} has no Windows build at {}", release.version, release.url),
        e => format!("download failed: {e}"),
    })?;
    let total = resp.headers().get("content-length").and_then(|v| v.to_str().ok()).and_then(|v| v.parse().ok()).unwrap_or(release.size);
    progress.total.store(total, Ordering::Relaxed);
    let reader = Counting { inner: resp.into_body().into_with_config().limit(512 << 20).reader(), progress: progress.clone() };

    // unpack into a fresh folder next to the final one, then move it in place: an interrupted
    // download never leaves a half-filled cache entry behind
    let tmp = dir.with_extension("partial");
    let _ = fs::remove_dir_all(&tmp);
    fs::create_dir_all(&tmp).map_err(|e| format!("{}: {e}", tmp.display()))?;
    let mut archive = tar::Archive::new(flate2::read::GzDecoder::new(reader));
    let mut found = 0;
    for entry in archive.entries().map_err(|e| format!("not a DXVK archive: {e}"))? {
        let mut entry = entry.map_err(|e| format!("download broken off: {e}"))?;
        let path = entry.path().map_err(|e| e.to_string())?.into_owned();
        // dxvk-2.4.1/x64/d3d11.dll: keep only the DLLs of the two Windows builds, by file name, so
        // no path from the archive is ever used to write outside the cache
        let parts: Vec<String> = path.components().map(|c| c.as_os_str().to_string_lossy().into_owned()).collect();
        let [.., arch, name] = parts.as_slice() else { continue };
        if !(arch == "x64" || arch == "x32") || !name.to_ascii_lowercase().ends_with(".dll") || name.contains(['/', '\\']) {
            continue;
        }
        fs::create_dir_all(tmp.join(arch)).map_err(|e| e.to_string())?;
        let mut bytes = Vec::new();
        entry.read_to_end(&mut bytes).map_err(|e| format!("download broken off: {e}"))?;
        fs::write(tmp.join(arch).join(name), bytes).map_err(|e| e.to_string())?;
        found += 1;
    }
    if found == 0 {
        let _ = fs::remove_dir_all(&tmp);
        return Err(format!("the DXVK {} archive holds no x64 or x32 DLLs", release.version));
    }
    let _ = fs::remove_dir_all(&dir);
    fs::rename(&tmp, &dir).map_err(|e| format!("{}: {e}", dir.display()))?;
    Ok(dir)
}

struct Counting<R> {
    inner: R,
    progress: Arc<Progress>,
}

impl<R: Read> Read for Counting<R> {
    fn read(&mut self, buf: &mut [u8]) -> std::io::Result<usize> {
        let n = self.inner.read(buf)?;
        self.progress.done.fetch_add(n as u64, Ordering::Relaxed);
        Ok(n)
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn picks_the_windows_build() {
        let json = r#"[
          {"tag_name":"v2.5","prerelease":false,"assets":[
             {"name":"dxvk-2.5.tar.gz","size":10,"browser_download_url":"https://x/dxvk-2.5.tar.gz"},
             {"name":"dxvk-native-2.5-steamrt-sniper.tar.gz","size":5,"browser_download_url":"https://x/n"}]},
          {"tag_name":"v0.10","prerelease":false,"assets":[]},
          {"tag_name":"v2.4.1","prerelease":false,"assets":[
             {"name":"dxvk-2.4.1.tar.gz","size":9,"browser_download_url":"https://x/dxvk-2.4.1.tar.gz"}]}
        ]"#;
        let r = parse_releases(json).unwrap();
        assert_eq!(r.len(), 2);
        assert_eq!(r[0].version, "2.5");
        assert_eq!(r[0].url, "https://x/dxvk-2.5.tar.gz");
        assert_eq!(Release::by_version("2.4.1").url, "https://github.com/doitsujin/dxvk/releases/download/v2.4.1/dxvk-2.4.1.tar.gz");
    }

    /// Needs real DXVK DLLs: PREFLIGHT_DXVK_SRC=<folder with d3d9.dll (x86)> cargo test -- --ignored
    #[test]
    #[ignore]
    fn copies_and_keeps_the_old_file() {
        let Some(src) = std::env::var_os("PREFLIGHT_DXVK_SRC").map(PathBuf::from) else { return };
        let dest = std::env::temp_dir().join(format!("preflight-dxvk-{}", std::process::id()));
        fs::create_dir_all(&dest).unwrap();
        fs::write(dest.join("d3d9.dll"), b"old").unwrap();
        let out = copy(&src, &["d3d9.dll".into()], Machine::X86, &dest).unwrap();
        assert!(out[0].contains("d3d9.dll.orig"), "{out:?}");
        assert_eq!(fs::read(dest.join("d3d9.dll.orig")).unwrap(), b"old");
        assert!(pe::quick_machine(&dest.join("d3d9.dll")).is_some_and(|(m, _)| m == Machine::X86));
        // the wrong build is refused before anything is copied
        assert!(copy(&src, &["d3d9.dll".into()], Machine::X64, &dest).is_err());
        fs::remove_dir_all(&dest).unwrap();
    }
}
