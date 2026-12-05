//! What a check reports.

use std::path::PathBuf;

use crate::pe::Machine;

/// Ordered from most to least urgent; sorting findings by it puts blockers first.
#[derive(Clone, Copy, Debug, PartialEq, Eq, PartialOrd, Ord, Hash)]
pub enum Severity {
    /// anywin cannot run this program today, whatever the user does.
    Blocker,
    /// Something the user has to do before relinking (copy a file, add an option).
    Action,
    /// A known limitation: the program can run, but a part of it will not work.
    Warning,
    /// Useful context, nothing to do.
    Info,
    /// Checked, and fine.
    Ok,
}

impl Severity {
    pub fn label(self) -> &'static str {
        match self {
            Severity::Blocker => "blocks",
            Severity::Action => "to do",
            Severity::Warning => "limit",
            Severity::Info => "note",
            Severity::Ok => "ok",
        }
    }
}

#[derive(Clone, Debug)]
pub enum Fix {
    /// Relinker options, added to the suggested command: `["--steam"]`,
    /// `["--bundle", "EasyAntiCheat/EasyAntiCheat_x64.dll"]`.
    Options(Vec<String>),
    /// Something to do by hand.
    Step(String),
    /// A web page with what is needed.
    Link { label: String, url: String },
    /// Copy these DXVK DLLs (of this machine's build) into `dest`; the window offers a button
    /// that does it from an extracted DXVK release.
    CopyDxvk { dlls: Vec<String>, machine: Machine, dest: PathBuf },
}

#[derive(Clone, Debug)]
pub struct Finding {
    /// Id of the check that made it.
    pub check: &'static str,
    pub severity: Severity,
    pub title: String,
    pub body: String,
    /// Names the finding is about (files, functions, libraries), shown as a list.
    pub items: Vec<String>,
    pub fixes: Vec<Fix>,
}

impl Finding {
    pub fn new(severity: Severity, title: impl Into<String>) -> Finding {
        Finding { check: "", severity, title: title.into(), body: String::new(), items: Vec::new(), fixes: Vec::new() }
    }
    pub fn blocker(title: impl Into<String>) -> Finding {
        Finding::new(Severity::Blocker, title)
    }
    pub fn action(title: impl Into<String>) -> Finding {
        Finding::new(Severity::Action, title)
    }
    pub fn warning(title: impl Into<String>) -> Finding {
        Finding::new(Severity::Warning, title)
    }
    pub fn info(title: impl Into<String>) -> Finding {
        Finding::new(Severity::Info, title)
    }
    pub fn ok(title: impl Into<String>) -> Finding {
        Finding::new(Severity::Ok, title)
    }

    pub fn body(mut self, text: impl Into<String>) -> Finding {
        self.body = text.into();
        self
    }
    pub fn item(mut self, item: impl Into<String>) -> Finding {
        self.items.push(item.into());
        self
    }
    pub fn items<I: IntoIterator<Item = S>, S: Into<String>>(mut self, items: I) -> Finding {
        self.items.extend(items.into_iter().map(Into::into));
        self
    }
    pub fn fix(mut self, fix: Fix) -> Finding {
        self.fixes.push(fix);
        self
    }
    pub fn option(self, args: &[&str]) -> Finding {
        self.fix(Fix::Options(args.iter().map(|s| s.to_string()).collect()))
    }
    pub fn step(self, text: impl Into<String>) -> Finding {
        self.fix(Fix::Step(text.into()))
    }
    pub fn link(self, label: impl Into<String>, url: impl Into<String>) -> Finding {
        self.fix(Fix::Link { label: label.into(), url: url.into() })
    }
}
