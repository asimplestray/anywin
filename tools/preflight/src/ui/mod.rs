//! The window.
//!
//! Layout: a header, the target bar (game folder and program), then either the start screen, the
//! progress of a check, or the report: the verdict and four tabs (Overview, Functions, Files, Log).
//! Views never change the app directly; they queue [`Act`]ions that [`App::apply`] carries out
//! after the frame is drawn. A new tab is a variant of [`Tab`], a view function, and a line in
//! [`App::report_view`].

mod dxvk_dialog;
mod files;
mod functions;
mod jobs;
mod overview;
mod theme;
mod widgets;

use std::collections::HashSet;
use std::path::{Path, PathBuf};
use std::process::Command;
use std::time::{Duration, Instant};

use eframe::egui::{self, Align, Align2, Frame, Id, Layout, Margin, RichText, Stroke, Ui};

use crate::analyze::{Report, Request};
use crate::anywin::Anywin;
use crate::checks::fmt_count;
use crate::pe::Machine;
use crate::scan::{ExeCandidate, GameFiles};
use jobs::{Analysis, LineKind, Log, Picker, Proc, ProcState, Purpose};
use theme::{BG, LINE, TEXT, TEXT_DIM, TEXT_FAINT};
use widgets::{human_size, primary, quiet, secondary};

pub fn run(target: Option<PathBuf>, anywin: Option<PathBuf>) -> Result<(), String> {
    let options = eframe::NativeOptions {
        viewport: egui::ViewportBuilder::default()
            .with_title("anywin preflight")
            .with_app_id("anywin-preflight")
            .with_inner_size([1180.0, 800.0])
            .with_min_inner_size([760.0, 520.0])
            .with_drag_and_drop(true),
        ..Default::default()
    };
    eframe::run_native(
        "anywin preflight",
        options,
        Box::new(move |cc| {
            theme::install(&cc.egui_ctx);
            Ok(Box::new(App::new(target, anywin, &cc.egui_ctx)))
        }),
    )
    .map_err(|e| e.to_string())
}

#[derive(Clone, Copy, PartialEq, Eq)]
pub enum Tab {
    Overview,
    Functions,
    Files,
    Log,
}

/// What a view asks the app to do.
pub enum Act {
    SetTab(Tab),
    /// Open the Functions tab filtered on this text.
    ShowFunctions(String),
    Copy(String, &'static str),
    Pick(Purpose),
    /// Open the DXVK download dialog for these DLLs.
    DownloadDxvk { dlls: Vec<String>, machine: Machine, dest: PathBuf },
    Relink,
    Run,
    Stop,
}

/// View state that survives between frames.
#[derive(Default)]
pub struct ViewState {
    pub filter: String,
    pub missing_only: bool,
    pub open_groups: HashSet<String>,
    /// Findings whose full item list is shown.
    pub expanded: HashSet<usize>,
    pub show_checked: bool,
    pub debug_run: bool,
}

struct App {
    folder: String,
    files: Option<GameFiles>,
    candidates: Vec<ExeCandidate>,
    selected: Option<usize>,
    anywin_override: Option<PathBuf>,
    anywin: Option<Anywin>,
    settings_open: bool,
    anywin_field: String,
    analysis: Option<Analysis>,
    report: Option<Box<Report>>,
    tab: Tab,
    view: ViewState,
    log: Log,
    relink: Option<Proc>,
    run: Option<Proc>,
    picker: Option<Picker>,
    dxvk: Option<dxvk_dialog::DxvkDialog>,
    toast: Option<(String, Instant)>,
    error: Option<String>,
    acts: Vec<Act>,
}

impl App {
    fn new(target: Option<PathBuf>, anywin_override: Option<PathBuf>, ctx: &egui::Context) -> App {
        let anywin = Anywin::locate(anywin_override.as_deref());
        let mut app = App {
            folder: String::new(),
            files: None,
            candidates: Vec::new(),
            selected: None,
            anywin_field: anywin.as_ref().map(|a| a.bin.display().to_string()).unwrap_or_default(),
            anywin_override,
            anywin,
            settings_open: false,
            analysis: None,
            report: None,
            tab: Tab::Overview,
            view: ViewState::default(),
            log: Log::default(),
            relink: None,
            run: None,
            picker: None,
            dxvk: None,
            toast: None,
            error: None,
            acts: Vec::new(),
        };
        if let Some(t) = target {
            app.open_path(&t);
            if !app.candidates.is_empty() {
                app.start_check(ctx);
            }
        }
        app
    }

    /// A folder becomes the game folder; an exe selects itself inside its folder.
    fn open_path(&mut self, p: &Path) {
        let p = p.canonicalize().unwrap_or_else(|_| p.to_path_buf());
        if p.is_dir() {
            self.set_folder(&p, None);
        } else if let Some(dir) = p.parent() {
            // keep the current game folder when the exe is inside it (an engine's Binaries/Win64)
            let root = Some(PathBuf::from(&self.folder)).filter(|f| !self.folder.is_empty() && p.starts_with(f));
            self.set_folder(&root.unwrap_or_else(|| dir.to_path_buf()), Some(&p));
        }
    }

    fn set_folder(&mut self, dir: &Path, exe: Option<&Path>) {
        self.folder = dir.display().to_string();
        self.report = None;
        self.error = None;
        let files = GameFiles::scan(dir);
        self.candidates = files.executables();
        self.files = Some(files);
        self.selected = match exe {
            Some(e) => self.candidates.iter().position(|c| c.file.path == e),
            None => (!self.candidates.is_empty()).then_some(0),
        };
        if self.candidates.is_empty() {
            self.error = Some("No Windows program (.exe) in this folder.".into());
        }
    }

    fn start_check(&mut self, ctx: &egui::Context) {
        let Some(c) = self.selected.and_then(|i| self.candidates.get(i)) else { return };
        let req = Request { exe: c.file.path.clone(), root: Some(PathBuf::from(&self.folder)), anywin: self.anywin_override.clone() };
        self.log.push(LineKind::Note, format!("checking {}", c.file.path.display()));
        self.analysis = Some(Analysis::start(req, ctx));
        self.error = None;
    }

    fn toast(&mut self, text: impl Into<String>) {
        self.toast = Some((text.into(), Instant::now()));
    }

    fn poll(&mut self, ctx: &egui::Context) {
        if let Some(a) = &mut self.analysis {
            if let Some(r) = a.poll() {
                for n in &r.notes {
                    self.log.push(LineKind::Stderr, format!("anywin: {n}"));
                }
                self.log.push(LineKind::Note, format!("checked in {:.1} s: {}", r.took.as_secs_f32(), r.verdict.title()));
                self.anywin = r.anywin.clone().or(self.anywin.take());
                self.report = Some(r);
                self.analysis = None;
                self.view.expanded.clear();
            } else {
                ctx.request_repaint_after(Duration::from_millis(100));
            }
        }
        if let Some(p) = &self.picker
            && let Some(choice) = p.poll() {
                let purpose = self.picker.take().unwrap().purpose;
                if let Some(path) = choice {
                    self.picked(purpose, path, ctx);
                }
            }
        for p in [&self.relink, &self.run].into_iter().flatten() {
            if p.state() == ProcState::Running {
                ctx.request_repaint_after(Duration::from_millis(250));
            }
        }
    }

    fn picked(&mut self, purpose: Purpose, path: PathBuf, ctx: &egui::Context) {
        match purpose {
            Purpose::GameFolder => self.set_folder(&path, None),
            Purpose::Executable => {
                self.open_path(&path);
                self.start_check(ctx);
            }
            Purpose::AnywinBinary => {
                self.anywin_field = path.display().to_string();
                self.use_anywin_field();
            }
            Purpose::Dxvk { dlls, machine, dest } => match crate::dxvk::copy(&path, &dlls, machine, &dest) {
                Ok(lines) => {
                    for l in &lines {
                        self.log.push(LineKind::Note, l.clone());
                    }
                    self.toast(format!("Copied {}", dlls.join(", ")));
                    self.start_check(ctx);
                }
                Err(e) => {
                    self.log.push(LineKind::Stderr, format!("DXVK copy: {e}"));
                    self.error = Some(e);
                }
            },
        }
    }

    fn use_anywin_field(&mut self) {
        let p = PathBuf::from(self.anywin_field.trim());
        match Anywin::locate(Some(&p)) {
            Some(a) => {
                self.anywin = Some(a);
                self.anywin_override = Some(p);
                self.toast("Relinker set");
            }
            None => self.error = Some(format!("No anywin relinker at {}", p.display())),
        }
    }

    fn apply(&mut self, ctx: &egui::Context) {
        for act in std::mem::take(&mut self.acts) {
            match act {
                Act::SetTab(t) => self.tab = t,
                Act::ShowFunctions(f) => {
                    self.view.filter = f;
                    self.tab = Tab::Functions;
                }
                Act::Copy(text, what) => {
                    ctx.copy_text(text);
                    self.toast(format!("Copied {what}"));
                }
                Act::Pick(purpose) => {
                    if self.picker.is_none() {
                        let start = match &purpose {
                            Purpose::Dxvk { .. } => dirs_downloads(),
                            _ => Some(PathBuf::from(&self.folder)).filter(|p| p.is_dir()),
                        };
                        self.picker = Some(Picker::open(purpose, start, ctx));
                    }
                }
                Act::DownloadDxvk { dlls, machine, dest } => {
                    if self.dxvk.is_none() {
                        self.dxvk = Some(dxvk_dialog::DxvkDialog::new(dlls, machine, dest, ctx));
                    }
                }
                Act::Relink => {
                    if let Some(cmd) = self.report.as_ref().and_then(|r| r.command.clone())
                        && self.relink.as_ref().is_none_or(|p| p.state() != ProcState::Running) {
                            let mut c = Command::new(&cmd.program);
                            c.args(&cmd.args).current_dir(&cmd.cwd);
                            self.relink = Some(Proc::spawn(c, &self.log, ctx));
                        }
                }
                Act::Run => {
                    if let Some(cmd) = self.report.as_ref().and_then(|r| r.command.clone())
                        && self.run.as_ref().is_none_or(|p| p.state() != ProcState::Running) {
                            let mut c = Command::new(&cmd.output);
                            c.current_dir(&cmd.cwd);
                            if self.view.debug_run {
                                c.env("ANYWIN_DEBUG", "1");
                            }
                            self.run = Some(Proc::spawn(c, &self.log, ctx));
                        }
                }
                Act::Stop => {
                    if let Some(p) = &self.run {
                        p.kill();
                    }
                }
            }
        }
    }

    fn handle_drops(&mut self, ctx: &egui::Context) {
        let dropped: Vec<PathBuf> = ctx.input(|i| i.raw.dropped_files.iter().map(|f| f.path().to_path_buf()).collect());
        if let Some(p) = dropped.into_iter().next() {
            let is_exe = p.extension().is_some_and(|e| e.eq_ignore_ascii_case("exe"));
            self.open_path(&p);
            if is_exe {
                self.start_check(ctx);
            }
        }
        if ctx.input(|i| i.key_pressed(egui::Key::F5)) && self.analysis.is_none() {
            self.start_check(ctx);
        }
    }

    // ---------------------------------------------------------------- layout

    fn header(&mut self, ui: &mut Ui) {
        ui.horizontal(|ui| {
            ui.label(RichText::new("anywin").font(theme::mono(14.0)).color(TEXT_DIM));
            ui.add_space(-4.0);
            ui.label(RichText::new("preflight").font(theme::mono(14.0)).color(TEXT));
            ui.with_layout(Layout::right_to_left(Align::Center), |ui| {
                if quiet(ui, if self.settings_open { "Close settings" } else { "Settings" }).clicked() {
                    self.settings_open = !self.settings_open;
                }
                ui.add_space(12.0);
                match &self.anywin {
                    Some(a) => ui.label(RichText::new(short_path(&a.bin)).font(theme::mono(12.0)).color(TEXT_FAINT)),
                    None => ui.label(RichText::new("anywin not found").font(theme::mono(12.0)).color(theme::AMBER)),
                };
            });
        });
        if self.settings_open {
            ui.add_space(8.0);
            self.settings(ui);
        }
    }

    fn settings(&mut self, ui: &mut Ui) {
        theme::card().show(ui, |ui| {
            ui.set_width(ui.available_width());
            ui.label(RichText::new("Relinker").strong());
            ui.label(RichText::new("The anywin program built by make, usually build/anywin in the anywin folder. The runtime objects next to it decide which games can be relinked.").color(TEXT_DIM));
            ui.add_space(4.0);
            ui.horizontal(|ui| {
                let w = ui.available_width() - 190.0;
                let r = ui.add(egui::TextEdit::singleline(&mut self.anywin_field).font(theme::mono(13.0)).desired_width(w));
                if r.lost_focus() && ui.input(|i| i.key_pressed(egui::Key::Enter)) {
                    self.use_anywin_field();
                }
                if secondary(ui, "Browse").clicked() {
                    self.acts.push(Act::Pick(Purpose::AnywinBinary));
                }
                if secondary(ui, "Use").clicked() {
                    self.use_anywin_field();
                }
            });
            if let Some(a) = &self.anywin {
                ui.add_space(4.0);
                ui.horizontal_wrapped(|ui| {
                    for (label, ok) in [
                        ("64-bit runtime", a.rt64.is_some()),
                        ("32-bit runtime", a.rt32.is_some()),
                        ("Steam bridge", a.steam_bridge.is_some()),
                    ] {
                        let sev = if ok { crate::model::Severity::Ok } else { crate::model::Severity::Warning };
                        widgets::severity_mark(ui, sev);
                        ui.label(RichText::new(label).color(if ok { TEXT_DIM } else { TEXT_FAINT }));
                        ui.add_space(10.0);
                    }
                });
            }
        });
    }

    fn target_bar(&mut self, ui: &mut Ui, ctx: &egui::Context) {
        let busy = self.analysis.is_some();
        let label_w = 96.0;
        let button_w = 104.0;
        ui.horizontal(|ui| {
            field_label(ui, "Game folder", label_w);
            let w = ui.available_width() - button_w - 2.0 * ui.spacing().item_spacing.x;
            let r = ui.add(
                egui::TextEdit::singleline(&mut self.folder)
                    .hint_text("Choose the folder the game is installed in")
                    .font(theme::mono(13.0))
                    .desired_width(w)
                    .margin(egui::vec2(8.0, 6.0)),
            );
            if r.lost_focus() && ui.input(|i| i.key_pressed(egui::Key::Enter)) {
                let p = PathBuf::from(self.folder.trim());
                self.open_path(&p);
            }
            if ui.add_sized([button_w, 30.0], egui::Button::new("Browse")).on_hover_cursor(egui::CursorIcon::PointingHand).clicked() {
                self.acts.push(Act::Pick(Purpose::GameFolder));
            }
        });
        ui.add_space(2.0);
        ui.horizontal(|ui| {
            field_label(ui, "Program", label_w);
            let w = ui.available_width() - button_w - 2.0 * ui.spacing().item_spacing.x;
            let selected_text = match self.selected.and_then(|i| self.candidates.get(i)) {
                Some(c) => exe_label(c),
                None if self.candidates.is_empty() => RichText::new("No program yet").color(TEXT_FAINT),
                None => RichText::new("Choose the game's .exe").color(TEXT_FAINT),
            };
            let before = self.selected;
            ui.add_enabled_ui(!self.candidates.is_empty(), |ui| {
                egui::ComboBox::from_id_salt("exe")
                    .width(w)
                    .height(420.0)
                    .selected_text(selected_text)
                    .show_ui(ui, |ui| {
                        let mut helpers_started = false;
                        for (i, c) in self.candidates.iter().enumerate() {
                            if c.is_helper() && !helpers_started {
                                helpers_started = true;
                                ui.separator();
                                ui.label(RichText::new("Installers, launchers and helpers").small().color(TEXT_FAINT));
                            }
                            ui.selectable_value(&mut self.selected, Some(i), exe_label(c));
                        }
                        ui.separator();
                        if ui.selectable_label(false, RichText::new("Another file…").color(TEXT_DIM)).clicked() {
                            self.acts.push(Act::Pick(Purpose::Executable));
                        }
                    });
            });
            if self.selected != before {
                self.report = None;
            }
            let can = self.selected.is_some() && !busy;
            let label = if self.report.is_some() { "Check again" } else { "Check" };
            let text = RichText::new(label).color(if can { BG } else { TEXT_FAINT }).strong();
            let button = egui::Button::new(text).fill(if can { TEXT } else { theme::RAISED }).stroke(Stroke::NONE);
            if ui.add_enabled_ui(can, |ui| ui.add_sized([button_w, 30.0], button)).inner.clicked() {
                self.start_check(ctx);
            }
        });
        if let Some(e) = &self.error {
            ui.add_space(4.0);
            ui.horizontal(|ui| {
                ui.add_space(label_w + 8.0);
                ui.label(RichText::new(e).color(theme::AMBER));
            });
        }
    }

    fn start_screen(&mut self, ui: &mut Ui) {
        ui.vertical_centered(|ui| {
            ui.add_space((ui.available_height() * 0.22).max(24.0));
            ui.set_max_width(560.0);
            ui.label(RichText::new("Check a Windows game before relinking it").size(24.0).color(TEXT));
            ui.add_space(10.0);
            ui.label(
                RichText::new(
                    "Choose the folder the game is installed in. preflight reads its files without changing them and \
                     tells you what anywin needs: DXVK for Direct3D, --steam for Steam, and which Windows functions the \
                     game calls that anywin does not have yet.",
                )
                .color(TEXT_DIM)
                .size(15.0),
            );
            ui.add_space(22.0);
            if primary(ui, "Choose game folder", true).clicked() {
                self.acts.push(Act::Pick(Purpose::GameFolder));
            }
            ui.add_space(10.0);
            ui.label(RichText::new("or drop the folder, or the game's .exe, onto this window").color(TEXT_FAINT));
            if self.anywin.is_none() {
                ui.add_space(28.0);
                ui.label(
                    RichText::new("The anywin relinker was not found. Build it with make in the anywin folder, or set it in Settings.")
                        .color(theme::AMBER),
                );
            }
        });
    }

    fn progress(&self, ui: &mut Ui) {
        let Some(a) = &self.analysis else { return };
        ui.add_space(40.0);
        ui.horizontal(|ui| {
            widgets::spinner(ui);
            ui.label(RichText::new(&a.stage).color(TEXT));
            ui.label(RichText::new(format!("{:.1} s", a.started.elapsed().as_secs_f32())).font(theme::mono(12.0)).color(TEXT_FAINT));
        });
        ui.add_space(6.0);
        ui.label(RichText::new("Large games take a few seconds: anywin reads every DLL the game brings.").color(TEXT_FAINT));
    }

    fn report_view(&mut self, ui: &mut Ui) {
        let Some(r) = self.report.take() else { return };
        verdict(ui, &r);
        ui.add_space(14.0);

        ui.horizontal(|ui| {
            ui.spacing_mut().item_spacing.x = 22.0;
            let tabs = [
                (Tab::Overview, "Overview", None),
                (Tab::Functions, "Functions", r.coverage.as_ref().map(|c| fmt_count(c.total))),
                (Tab::Files, "Files", Some(r.modules.len().to_string())),
                (Tab::Log, "Log", Some(self.log.len()).filter(|n| *n > 0).map(|n| n.to_string())),
            ];
            for (t, label, count) in tabs {
                if widgets::tab(ui, self.tab == t, label, count).clicked() {
                    self.tab = t;
                }
            }
        });
        widgets::hline(ui);
        ui.add_space(14.0);

        match self.tab {
            Tab::Overview => overview::show(ui, &r, &mut self.view, &mut self.acts, self.relink.as_ref(), self.run.as_ref(), &self.log),
            Tab::Functions => functions::show(ui, &r, &mut self.view),
            Tab::Files => files::show(ui, &r),
            Tab::Log => log_view(ui, &self.log, &mut self.acts),
        }
        self.report = Some(r);
    }
}

impl eframe::App for App {
    fn ui(&mut self, ui: &mut Ui, _frame: &mut eframe::Frame) {
        let ctx = ui.ctx().clone();
        self.poll(&ctx);
        self.handle_drops(&ctx);

        egui::Panel::top("header")
            .frame(Frame::new().fill(BG).inner_margin(Margin { left: 20, right: 20, top: 12, bottom: 10 }))
            .show_separator_line(false)
            .show(ui, |ui| self.header(ui));
        egui::Panel::top("target")
            .frame(Frame::new().fill(BG).inner_margin(Margin { left: 20, right: 20, top: 4, bottom: 14 }))
            .show_separator_line(true)
            .show(ui, |ui| self.target_bar(ui, &ctx));
        egui::CentralPanel::default()
            .frame(Frame::new().fill(BG).inner_margin(Margin { left: 20, right: 20, top: 18, bottom: 8 }))
            .show(ui, |ui| {
                if self.analysis.is_some() {
                    self.progress(ui);
                } else if self.report.is_some() {
                    self.report_view(ui);
                } else {
                    self.start_screen(ui);
                }
            });

        if let Some(d) = &mut self.dxvk {
            match d.show(&ctx) {
                dxvk_dialog::Outcome::Open => {}
                dxvk_dialog::Outcome::Cancelled => self.dxvk = None,
                dxvk_dialog::Outcome::Done(version, lines) => {
                    for l in lines {
                        self.log.push(LineKind::Note, l);
                    }
                    self.toast(format!("DXVK {version} copied"));
                    self.dxvk = None;
                    self.start_check(&ctx);
                }
            }
        }
        drop_overlay(&ctx);
        self.toast_view(&ctx);
        self.apply(&ctx);
    }
}

impl App {
    fn toast_view(&mut self, ctx: &egui::Context) {
        let Some((text, at)) = &self.toast else { return };
        let age = at.elapsed().as_secs_f32();
        if age > 2.6 {
            self.toast = None;
            return;
        }
        ctx.request_repaint_after(Duration::from_millis(100));
        egui::Area::new(Id::new("toast")).anchor(Align2::RIGHT_BOTTOM, egui::vec2(-20.0, -20.0)).order(egui::Order::Foreground).show(ctx, |ui| {
            Frame::new()
                .fill(theme::RAISED)
                .stroke(Stroke::new(1.0, theme::LINE_STRONG))
                .corner_radius(egui::CornerRadius::same(theme::RADIUS))
                .inner_margin(Margin::symmetric(14, 8))
                .show(ui, |ui| ui.label(RichText::new(text.as_str()).color(TEXT)));
        });
    }
}

fn verdict(ui: &mut Ui, r: &Report) {
    let color = theme::severity_color(r.verdict.severity());
    let resp = Frame::new().inner_margin(Margin { left: 16, right: 0, top: 2, bottom: 2 }).show(ui, |ui| {
        ui.set_width(ui.available_width());
        ui.horizontal(|ui| {
            ui.label(RichText::new(r.verdict.title()).size(23.0).color(TEXT));
            ui.with_layout(Layout::right_to_left(Align::Center), |ui| {
                ui.label(RichText::new(format!("checked in {:.1} s", r.took.as_secs_f32())).font(theme::mono(12.0)).color(TEXT_FAINT));
            });
        });
        ui.add_space(2.0);
        ui.label(RichText::new(r.verdict.summary()).size(14.5).color(TEXT_DIM));
        let name = r.exe.strip_prefix(&r.root).unwrap_or(&r.exe).display().to_string();
        let mut facts = vec![name];
        facts.extend(r.facts.iter().cloned());
        ui.add_space(4.0);
        ui.label(RichText::new(facts.join("  ·  ")).font(theme::mono(12.0)).color(TEXT_FAINT));
    });
    let rect = resp.response.rect;
    ui.painter().rect_filled(egui::Rect::from_min_size(rect.left_top(), egui::vec2(3.0, rect.height())), egui::CornerRadius::same(1), color);
}

fn log_view(ui: &mut Ui, log: &Log, acts: &mut Vec<Act>) {
    let lines = log.lines();
    ui.horizontal(|ui| {
        if secondary(ui, "Copy log").clicked() {
            let text: Vec<String> = lines.iter().map(|l| l.text.clone()).collect();
            acts.push(Act::Copy(text.join("\n"), "the log"));
        }
        if secondary(ui, "Clear").clicked() {
            log.clear();
        }
        ui.label(RichText::new("Relinker notes, the relink, and the game's own output when you run it here.").color(TEXT_FAINT));
    });
    ui.add_space(8.0);
    Frame::new().fill(theme::SURFACE).stroke(Stroke::new(1.0, LINE)).corner_radius(egui::CornerRadius::same(theme::RADIUS)).inner_margin(Margin::same(10)).show(ui, |ui| {
        egui::ScrollArea::both().id_salt("log").auto_shrink([false, false]).stick_to_bottom(true).show(ui, |ui| {
            if lines.is_empty() {
                ui.label(RichText::new("Nothing yet.").color(TEXT_FAINT));
            }
            for l in &lines {
                ui.label(log_line(l));
            }
        });
    });
}

pub fn log_line(l: &jobs::LogLine) -> RichText {
    let (text, color) = match l.kind {
        LineKind::Command => (format!("$ {}", l.text), TEXT),
        LineKind::Note => (format!("· {}", l.text), TEXT_FAINT),
        LineKind::Stdout => (l.text.clone(), TEXT_DIM),
        LineKind::Stderr => (l.text.clone(), egui::Color32::from_rgb(0xc9, 0xb2, 0x93)),
    };
    RichText::new(text).font(theme::mono(12.0)).color(color)
}

fn drop_overlay(ctx: &egui::Context) {
    if ctx.input(|i| i.raw.hovered_files.is_empty()) {
        return;
    }
    let rect = ctx.content_rect();
    let painter = ctx.layer_painter(egui::LayerId::new(egui::Order::Foreground, Id::new("drop")));
    painter.rect_filled(rect, 0.0, egui::Color32::from_black_alpha(170));
    painter.rect_stroke(rect.shrink(14.0), egui::CornerRadius::same(6), Stroke::new(1.5, TEXT_DIM), egui::StrokeKind::Inside);
    painter.text(rect.center(), Align2::CENTER_CENTER, "Drop a game folder or .exe to check it", theme::body(18.0), TEXT);
}

fn field_label(ui: &mut Ui, text: &str, width: f32) {
    ui.allocate_ui_with_layout(egui::vec2(width, 30.0), Layout::left_to_right(Align::Center), |ui| {
        ui.set_width(width);
        ui.label(RichText::new(text).color(TEXT_DIM));
    });
}

fn exe_label(c: &ExeCandidate) -> RichText {
    let bits = c.file.machine.map(Machine::bits).unwrap_or("?");
    let text = format!("{}    {} · {}", c.file.rel, bits, human_size(c.file.size));
    RichText::new(text).font(theme::mono(13.0)).color(if c.is_helper() { TEXT_DIM } else { TEXT })
}

fn short_path(p: &Path) -> String {
    match std::env::var_os("HOME").map(PathBuf::from) {
        Some(h) if p.starts_with(&h) => format!("~/{}", p.strip_prefix(&h).unwrap().display()),
        _ => p.display().to_string(),
    }
}

fn dirs_downloads() -> Option<PathBuf> {
    let home = PathBuf::from(std::env::var_os("HOME")?);
    let d = home.join("Downloads");
    Some(if d.is_dir() { d } else { home })
}
