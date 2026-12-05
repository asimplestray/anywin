//! The program's imports grouped by the DLL that answers them, from `anywin --list`.

use std::collections::{BTreeMap, BTreeSet};

use crate::anywin::{Binding, ListOutput, Runtime};
use crate::names::{dll_file_name, runtime_namespace};

#[derive(Clone, Copy, Debug, PartialEq, Eq, PartialOrd, Ord)]
pub enum GroupKind {
    /// No file and no implementation: every function of it is missing.
    Absent,
    /// Implemented (in part) by the anywin runtime.
    Runtime,
    /// One of the program's own DLLs.
    Game,
}

#[derive(Clone, Debug)]
pub struct Func {
    pub name: String,
    pub binding: Binding,
    /// Modules that import it.
    pub importers: Vec<String>,
    pub error: Option<String>,
}

#[derive(Clone, Debug)]
pub struct Group {
    /// Runtime namespace ("kernel32", "msvcrt") or the DLL's lower-case file name.
    pub key: String,
    pub kind: GroupKind,
    /// Names the program used for it ("KERNEL32.dll", "api-ms-win-core-synch-l1-2-0.dll", ...).
    pub imported_as: BTreeSet<String>,
    /// Missing first, then by name.
    pub funcs: Vec<Func>,
    pub available: usize,
    pub missing: usize,
}

impl Group {
    pub fn label(&self) -> String {
        match self.kind {
            GroupKind::Runtime if self.key == "msvcrt" => "C runtime".to_string(),
            GroupKind::Runtime => format!("{}.dll", self.key),
            _ => self.key.clone(),
        }
    }
}

#[derive(Clone, Debug, Default)]
pub struct Coverage {
    pub groups: Vec<Group>,
    pub total: usize,
    pub runtime: usize,
    pub embedded: usize,
    pub missing: usize,
}

/// A group being built: its kind, the names it was imported as, its functions by name.
type Pending = (GroupKind, BTreeSet<String>, BTreeMap<String, Func>);

impl Coverage {
    pub fn build(list: &ListOutput, runtime: Option<&Runtime>) -> Coverage {
        // key -> (kind, imported_as, name -> Func)
        let mut map: BTreeMap<String, Pending> = BTreeMap::new();
        for im in &list.imports {
            let binding = if im.error.is_some() { Binding::Missing } else { im.binding };
            let (key, kind) = match im.binding {
                Binding::Embedded => (dll_file_name(&im.dll), GroupKind::Game),
                _ if im.error.is_some() => (dll_file_name(&im.dll), GroupKind::Game),
                _ if runtime.is_some_and(|r| r.provides_dll(&im.dll)) || im.binding == Binding::Runtime => {
                    (runtime_namespace(&im.dll), GroupKind::Runtime)
                }
                _ => (dll_file_name(&im.dll), GroupKind::Absent),
            };
            let entry = map.entry(key).or_insert_with(|| (kind, BTreeSet::new(), BTreeMap::new()));
            entry.1.insert(im.dll.clone());
            let f = entry.2.entry(im.func.clone()).or_insert_with(|| Func {
                name: im.func.clone(),
                binding,
                importers: Vec::new(),
                error: im.error.clone(),
            });
            if !f.importers.contains(&im.importer) {
                f.importers.push(im.importer.clone());
            }
        }

        let mut cov = Coverage::default();
        for (key, (kind, imported_as, funcs)) in map {
            let mut funcs: Vec<Func> = funcs.into_values().collect();
            funcs.sort_by(|a, b| (a.binding != Binding::Missing).cmp(&(b.binding != Binding::Missing)).then(a.name.cmp(&b.name)));
            let missing = funcs.iter().filter(|f| f.binding == Binding::Missing).count();
            for f in &funcs {
                match f.binding {
                    Binding::Runtime => cov.runtime += 1,
                    Binding::Embedded => cov.embedded += 1,
                    Binding::Missing => cov.missing += 1,
                }
            }
            cov.total += funcs.len();
            cov.groups.push(Group { available: funcs.len() - missing, missing, key, kind, imported_as, funcs });
        }
        // the groups that need attention first, then the runtime's, then the game's own
        cov.groups.sort_by(|a, b| {
            (b.missing > 0).cmp(&(a.missing > 0)).then(a.kind.cmp(&b.kind)).then(b.funcs.len().cmp(&a.funcs.len())).then(a.key.cmp(&b.key))
        });
        cov
    }
}
