//! anywin preflight: point it at a Windows game and it tells you what anywin needs to relink it.

mod analyze;
mod anywin;
mod checks;
mod coverage;
mod dotnet;
mod dxvk;
mod host;
mod model;
mod names;
mod pe;
mod scan;
mod text;
mod ui;

use std::path::PathBuf;
use std::process::ExitCode;

const USAGE: &str = "\
usage: anywin-preflight [--anywin PATH] [GAME_FOLDER | GAME.exe]
       anywin-preflight --report [--anywin PATH] GAME_FOLDER | GAME.exe

       anywin-preflight --dxvk-releases | --fetch-dxvk VERSION

Without --report a window opens; a folder or exe given on the command line is checked at once.
  --report             print the report as text and exit (status 0 ready, 1 needs work, 2 blocked)
  --anywin PATH        the relinker (build/anywin) or its folder; searched for when not given
  --dxvk-releases      list the DXVK releases with a Windows build, newest first
  --fetch-dxvk VERSION download a DXVK release (recommended: 2.4.1, or \"latest\") into the cache
                       and print the folder holding its x64 and x32 DLLs
";

fn main() -> ExitCode {
    let mut report = false;
    let mut anywin = None;
    let mut target = None;
    let mut args = std::env::args_os().skip(1);
    while let Some(a) = args.next() {
        match a.to_str() {
            Some("--report") => report = true,
            Some("--anywin") => anywin = args.next().map(PathBuf::from),
            Some("--dxvk-releases") => return dxvk_releases(),
            Some("--fetch-dxvk") => return fetch_dxvk(args.next().and_then(|v| v.into_string().ok())),
            Some("-h" | "--help") => {
                print!("{USAGE}");
                return ExitCode::SUCCESS;
            }
            Some(s) if s.starts_with('-') => {
                eprint!("{USAGE}");
                return ExitCode::from(64);
            }
            _ => target = Some(PathBuf::from(a)),
        }
    }

    if !report {
        return match ui::run(target, anywin) {
            Ok(()) => ExitCode::SUCCESS,
            Err(e) => {
                eprintln!("anywin-preflight: {e}");
                ExitCode::FAILURE
            }
        };
    }

    let Some(target) = target else {
        eprint!("{USAGE}");
        return ExitCode::from(64);
    };
    let (root, exe) = if target.is_dir() {
        let files = scan::GameFiles::scan(&target);
        match files.executables().into_iter().next() {
            Some(c) => (Some(target.clone()), c.file.path),
            None => {
                eprintln!("anywin-preflight: no Windows executable in {}", target.display());
                return ExitCode::from(2);
            }
        }
    } else {
        (None, target)
    };
    let r = analyze::analyze(&analyze::Request { exe, root, anywin }, &|stage| eprintln!("... {stage}"));
    print!("{}", text::render(&r));
    ExitCode::from(match r.verdict {
        analyze::Verdict::Blocked(_) => 2,
        analyze::Verdict::Setup(_) => 1,
        _ => 0,
    })
}

fn dxvk_releases() -> ExitCode {
    match dxvk::releases() {
        Ok(list) => {
            for r in list {
                let tag = if r.version == dxvk::RECOMMENDED { "  recommended" } else if r.prerelease { "  pre-release" } else { "" };
                println!("{}{tag}", r.version);
            }
            ExitCode::SUCCESS
        }
        Err(e) => {
            eprintln!("anywin-preflight: {e}");
            ExitCode::FAILURE
        }
    }
}

fn fetch_dxvk(version: Option<String>) -> ExitCode {
    let version = version.unwrap_or_else(|| dxvk::RECOMMENDED.to_string());
    let release = if version == "latest" {
        match dxvk::releases().map(|l| l.into_iter().find(|r| !r.prerelease)) {
            Ok(Some(r)) => r,
            Ok(None) => {
                eprintln!("anywin-preflight: no DXVK release found");
                return ExitCode::FAILURE;
            }
            Err(e) => {
                eprintln!("anywin-preflight: {e}");
                return ExitCode::FAILURE;
            }
        }
    } else {
        dxvk::Release::by_version(version.trim_start_matches('v'))
    };
    eprintln!("... DXVK {} from {}", release.version, release.url);
    match dxvk::fetch(&release, &std::sync::Arc::new(dxvk::Progress::default())) {
        Ok(dir) => {
            println!("{}", dir.display());
            ExitCode::SUCCESS
        }
        Err(e) => {
            eprintln!("anywin-preflight: {e}");
            ExitCode::FAILURE
        }
    }
}
