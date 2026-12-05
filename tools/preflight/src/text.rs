//! The plain-text report (`--report`), for terminals, scripts and bug reports.

use std::fmt::Write;

use crate::analyze::Report;
use crate::checks::fmt_count;
use crate::model::{Fix, Severity};

pub fn render(r: &Report) -> String {
    let mut s = String::new();
    let _ = writeln!(s, "{}", r.exe.display());
    if !r.facts.is_empty() {
        let _ = writeln!(s, "{}", r.facts.join(" · "));
    }
    let _ = writeln!(s, "\n{}\n{}\n", r.verdict.title().to_uppercase(), wrap(&r.verdict.summary(), 88, ""));

    for f in &r.findings {
        let tag = match f.severity {
            Severity::Blocker => "[blocks]",
            Severity::Action => "[to do] ",
            Severity::Warning => "[limit] ",
            Severity::Info => "[note]  ",
            Severity::Ok => "[ok]    ",
        };
        let _ = writeln!(s, "{tag} {}", f.title);
        if !f.body.is_empty() {
            let _ = writeln!(s, "{}", wrap(&f.body, 88, "         "));
        }
        for it in f.items.iter().take(15) {
            let _ = writeln!(s, "           {it}");
        }
        if f.items.len() > 15 {
            let _ = writeln!(s, "           ... {} more", f.items.len() - 15);
        }
        for fix in &f.fixes {
            match fix {
                Fix::Options(o) => {
                    let _ = writeln!(s, "         > add {}", o.join(" "));
                }
                Fix::Step(t) => {
                    let _ = writeln!(s, "{}", wrap(&format!("> {t}"), 88, "         "));
                }
                Fix::Link { label, url } => {
                    let _ = writeln!(s, "         > {label}: {url}");
                }
                Fix::CopyDxvk { .. } => {}
            }
        }
        s.push('\n');
    }

    if let Some(c) = &r.coverage {
        let _ = writeln!(
            s,
            "Functions: {} imported, {} from anywin, {} from the game's DLLs, {} missing",
            fmt_count(c.total),
            fmt_count(c.runtime),
            fmt_count(c.embedded),
            fmt_count(c.missing)
        );
    }
    if let Some(cmd) = &r.command {
        let _ = writeln!(s, "\nRelink:\n  {}", cmd.shell());
    }
    s
}

fn wrap(text: &str, width: usize, indent: &str) -> String {
    let mut out = String::new();
    let mut line = String::from(indent);
    for word in text.split_whitespace() {
        if line.len() > indent.len() && line.len() + 1 + word.len() > width {
            out.push_str(&line);
            out.push('\n');
            line = String::from(indent);
        }
        if line.len() > indent.len() {
            line.push(' ');
        }
        line.push_str(word);
    }
    out.push_str(&line);
    out
}
