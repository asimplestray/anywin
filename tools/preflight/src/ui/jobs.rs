//! Work that must not freeze the window: the analysis, the relinker and the game as child
//! processes, file dialogs. Each runs on its own thread and wakes the window when it has news.

use std::io::{BufRead, BufReader, Read};
use std::path::PathBuf;
use std::process::{Child, Command, Stdio};
use std::sync::mpsc::{self, Receiver};
use std::sync::{Arc, Mutex};
use std::time::Instant;

use eframe::egui;

use crate::analyze::{self, Report, Request};

#[derive(Clone, Copy, PartialEq, Eq)]
pub enum LineKind {
    /// Something preflight itself says.
    Note,
    /// A command line that was started.
    Command,
    Stdout,
    Stderr,
}

#[derive(Clone)]
pub struct LogLine {
    pub kind: LineKind,
    pub text: String,
}

/// The log shared by every job, shown in the Log tab.
#[derive(Clone, Default)]
pub struct Log(Arc<Mutex<Vec<LogLine>>>);

impl Log {
    pub fn push(&self, kind: LineKind, text: impl Into<String>) {
        let mut v = self.0.lock().unwrap();
        v.push(LogLine { kind, text: text.into() });
        // a chatty game must not grow the log without bound
        if v.len() > 20_000 {
            v.drain(..5_000);
        }
    }
    pub fn lines(&self) -> Vec<LogLine> {
        self.0.lock().unwrap().clone()
    }
    pub fn tail(&self, n: usize) -> Vec<LogLine> {
        let v = self.0.lock().unwrap();
        v[v.len().saturating_sub(n)..].to_vec()
    }
    pub fn len(&self) -> usize {
        self.0.lock().unwrap().len()
    }
    pub fn clear(&self) {
        self.0.lock().unwrap().clear();
    }
}

enum Msg {
    Stage(String),
    Done(Box<Report>),
}

pub struct Analysis {
    rx: Receiver<Msg>,
    pub stage: String,
    pub started: Instant,
}

impl Analysis {
    pub fn start(req: Request, ctx: &egui::Context) -> Analysis {
        let (tx, rx) = mpsc::channel();
        let ctx = ctx.clone();
        std::thread::spawn(move || {
            let progress = |s: &str| {
                let _ = tx.send(Msg::Stage(s.to_string()));
                ctx.request_repaint();
            };
            let report = analyze::analyze(&req, &progress);
            let _ = tx.send(Msg::Done(Box::new(report)));
            ctx.request_repaint();
        });
        Analysis { rx, stage: "Starting".into(), started: Instant::now() }
    }

    /// The finished report, once there is one.
    pub fn poll(&mut self) -> Option<Box<Report>> {
        while let Ok(m) = self.rx.try_recv() {
            match m {
                Msg::Stage(s) => self.stage = s,
                Msg::Done(r) => return Some(r),
            }
        }
        None
    }
}

#[derive(Clone, Copy, PartialEq, Eq)]
pub enum ProcState {
    Running,
    Exited(Option<i32>),
    Failed,
}

/// A child process whose output goes to the log.
pub struct Proc {
    child: Arc<Mutex<Option<Child>>>,
    state: Arc<Mutex<ProcState>>,
    pub started: Instant,
    pub finished: Arc<Mutex<Option<Instant>>>,
}

impl Proc {
    pub fn spawn(mut cmd: Command, log: &Log, ctx: &egui::Context) -> Proc {
        log.push(LineKind::Command, format!("{cmd:?}"));
        cmd.stdin(Stdio::null()).stdout(Stdio::piped()).stderr(Stdio::piped());
        let state = Arc::new(Mutex::new(ProcState::Running));
        let finished = Arc::new(Mutex::new(None));
        let child = match cmd.spawn() {
            Ok(c) => c,
            Err(e) => {
                log.push(LineKind::Stderr, format!("could not start it: {e}"));
                *state.lock().unwrap() = ProcState::Failed;
                *finished.lock().unwrap() = Some(Instant::now());
                return Proc { child: Arc::new(Mutex::new(None)), state, started: Instant::now(), finished };
            }
        };
        let mut child = child;
        let out = child.stdout.take();
        let err = child.stderr.take();
        let child = Arc::new(Mutex::new(Some(child)));
        let readers: Vec<_> = [
            out.map(|o| Box::new(o) as Box<dyn Read + Send>).map(|r| (r, LineKind::Stdout)),
            err.map(|e| Box::new(e) as Box<dyn Read + Send>).map(|r| (r, LineKind::Stderr)),
        ]
        .into_iter()
        .flatten()
        .map(|(r, kind)| {
            let log = log.clone();
            let ctx = ctx.clone();
            std::thread::spawn(move || {
                for line in BufReader::new(r).lines().map_while(Result::ok) {
                    log.push(kind, line);
                    ctx.request_repaint();
                }
            })
        })
        .collect();
        {
            let (child, state, finished, log, ctx) = (child.clone(), state.clone(), finished.clone(), log.clone(), ctx.clone());
            std::thread::spawn(move || {
                for r in readers {
                    let _ = r.join();
                }
                let status = child.lock().unwrap().as_mut().and_then(|c| c.wait().ok());
                let code = status.and_then(|s| s.code());
                log.push(LineKind::Note, match code {
                    Some(c) => format!("exited with status {c}"),
                    None => "ended by a signal".to_string(),
                });
                *state.lock().unwrap() = ProcState::Exited(code);
                *finished.lock().unwrap() = Some(Instant::now());
                ctx.request_repaint();
            });
        }
        Proc { child, state, started: Instant::now(), finished }
    }

    pub fn state(&self) -> ProcState {
        *self.state.lock().unwrap()
    }

    pub fn elapsed(&self) -> f32 {
        let end = self.finished.lock().unwrap().unwrap_or_else(Instant::now);
        (end - self.started).as_secs_f32()
    }

    pub fn kill(&self) {
        if let Some(c) = self.child.lock().unwrap().as_mut() {
            let _ = c.kill();
        }
    }
}

/// A folder or file picker that runs off the UI thread.
pub struct Picker {
    rx: Receiver<Option<PathBuf>>,
    pub purpose: Purpose,
}

#[derive(Clone, Debug)]
pub enum Purpose {
    GameFolder,
    Executable,
    AnywinBinary,
    /// Copy these DXVK DLLs from the picked folder into a game folder.
    Dxvk { dlls: Vec<String>, machine: crate::pe::Machine, dest: PathBuf },
}

impl Picker {
    pub fn open(purpose: Purpose, start: Option<PathBuf>, ctx: &egui::Context) -> Picker {
        let (tx, rx) = mpsc::channel();
        let ctx = ctx.clone();
        let p = purpose.clone();
        std::thread::spawn(move || {
            let mut d = rfd::FileDialog::new();
            if let Some(s) = start.filter(|s| s.is_dir()) {
                d = d.set_directory(s);
            }
            let r = match p {
                Purpose::GameFolder => d.set_title("Game folder").pick_folder(),
                Purpose::Dxvk { .. } => d.set_title("Extracted DXVK folder").pick_folder(),
                Purpose::Executable => d.set_title("Game executable").add_filter("Windows program", &["exe", "EXE"]).pick_file(),
                Purpose::AnywinBinary => d.set_title("anywin relinker (build/anywin)").pick_file(),
            };
            let _ = tx.send(r);
            ctx.request_repaint();
        });
        Picker { rx, purpose }
    }

    /// Some(choice) once the dialog closed; the choice is None when it was cancelled.
    pub fn poll(&self) -> Option<Option<PathBuf>> {
        self.rx.try_recv().ok()
    }
}
