//! The Overview tab: findings on the left; the relink command and a functions summary on the right.

const SCROLL_ID: &str = "overview";

use eframe::egui::{self, CornerRadius, Frame, Margin, RichText, Stroke, Ui};

use super::jobs::{Log, Proc, ProcState, Purpose};
use super::theme::{self, GREEN, LINE, RED, SLATE, TEXT, TEXT_DIM, TEXT_FAINT};
use super::widgets::{self, code_block, primary, quiet, secondary, section, severity_mark};
use super::{Act, Tab, ViewState};
use crate::analyze::Report;
use crate::checks::fmt_count;
use crate::coverage::GroupKind;
use crate::model::{Finding, Fix, Severity};

const SIDE: f32 = 340.0;
const ITEMS_SHOWN: usize = 6;

pub fn show(ui: &mut Ui, r: &Report, view: &mut ViewState, acts: &mut Vec<Act>, relink: Option<&Proc>, run: Option<&Proc>, log: &Log) {
    egui::ScrollArea::vertical().id_salt(SCROLL_ID).auto_shrink([false, false]).show(ui, |ui| {
        let wide = ui.available_width() > 860.0;
        if wide {
            ui.horizontal_top(|ui| {
                let main_w = ui.available_width() - SIDE - 28.0;
                ui.allocate_ui_with_layout(egui::vec2(main_w, 0.0), egui::Layout::top_down(egui::Align::Min), |ui| {
                    ui.set_width(main_w);
                    findings(ui, r, view, acts);
                });
                ui.add_space(20.0);
                ui.allocate_ui_with_layout(egui::vec2(SIDE, 0.0), egui::Layout::top_down(egui::Align::Min), |ui| {
                    ui.set_width(SIDE);
                    side(ui, r, view, acts, relink, run, log);
                });
            });
        } else {
            side(ui, r, view, acts, relink, run, log);
            ui.add_space(18.0);
            findings(ui, r, view, acts);
        }
        ui.add_space(24.0);
    });
}

fn findings(ui: &mut Ui, r: &Report, view: &mut ViewState, acts: &mut Vec<Act>) {
    let groups: [(&str, &[Severity]); 2] =
        [("Fix first", &[Severity::Blocker, Severity::Action]), ("Worth knowing", &[Severity::Warning, Severity::Info])];
    let mut first = true;
    for (title, sevs) in groups {
        let list: Vec<(usize, &Finding)> = r.findings.iter().enumerate().filter(|(_, f)| sevs.contains(&f.severity)).collect();
        if list.is_empty() {
            continue;
        }
        if !first {
            ui.add_space(18.0);
        }
        first = false;
        section(ui, title, Some(list.len()));
        ui.add_space(4.0);
        for (k, (i, f)) in list.iter().enumerate() {
            if k > 0 {
                widgets::hline(ui);
            }
            ui.add_space(10.0);
            finding(ui, *i, f, view, acts);
            ui.add_space(10.0);
        }
    }

    if !r.findings.iter().any(|f| matches!(f.severity, Severity::Blocker | Severity::Action)) && r.command.is_some() {
        next_steps(ui);
        first = false;
    }

    let ok: Vec<&Finding> = r.findings.iter().filter(|f| f.severity == Severity::Ok).collect();
    if !ok.is_empty() {
        if !first {
            ui.add_space(18.0);
        }
        ui.horizontal(|ui| {
            section(ui, "Checked and fine", Some(ok.len()));
            ui.add_space(6.0);
            if quiet(ui, if view.show_checked { "hide details" } else { "show details" }).clicked() {
                view.show_checked = !view.show_checked;
            }
        });
        ui.add_space(4.0);
        for f in ok {
            ui.horizontal_top(|ui| {
                severity_mark(ui, f.severity);
                ui.vertical(|ui| {
                    ui.label(RichText::new(&f.title).color(TEXT));
                    if view.show_checked && !f.body.is_empty() {
                        ui.add(egui::Label::new(RichText::new(&f.body).color(TEXT_DIM)).wrap());
                        ui.add_space(4.0);
                    }
                });
            });
        }
    }
}

/// What to do when nothing needs fixing: the part a file check cannot do.
fn next_steps(ui: &mut Ui) {
    section(ui, "Next", None);
    ui.add_space(6.0);
    let steps = [
        ("Relink", "Builds the Linux program next to the exe. Large games take a minute."),
        ("Run it", "From here, or from a terminal in the game's folder."),
        (
            "If it stops",
            "Run it again with the debug log on. The Log tab then shows the last DLL or function the game asked for; \
             \"unimplemented function called\" names the one anywin does not have.",
        ),
    ];
    for (i, (title, text)) in steps.iter().enumerate() {
        ui.horizontal_top(|ui| {
            ui.label(RichText::new(format!("{}", i + 1)).font(theme::mono(13.0)).color(TEXT_FAINT));
            ui.add_space(4.0);
            ui.vertical(|ui| {
                ui.set_max_width(ui.available_width().min(720.0));
                ui.label(RichText::new(*title).color(TEXT));
                ui.add(egui::Label::new(RichText::new(*text).color(TEXT_DIM)).wrap());
            });
        });
        ui.add_space(6.0);
    }
}

fn finding(ui: &mut Ui, idx: usize, f: &Finding, view: &mut ViewState, acts: &mut Vec<Act>) {
    ui.horizontal_top(|ui| {
        severity_mark(ui, f.severity).on_hover_text(f.severity.label());
        ui.add_space(2.0);
        ui.vertical(|ui| {
            ui.set_max_width(ui.available_width().min(760.0));
            ui.label(RichText::new(&f.title).size(15.5).color(TEXT));
            if !f.body.is_empty() {
                ui.add_space(1.0);
                ui.add(egui::Label::new(RichText::new(&f.body).color(TEXT_DIM)).wrap());
            }
            if !f.items.is_empty() {
                ui.add_space(4.0);
                let all = view.expanded.contains(&idx);
                let n = if all { f.items.len() } else { f.items.len().min(ITEMS_SHOWN) };
                for it in &f.items[..n] {
                    ui.add(egui::Label::new(RichText::new(it).font(theme::mono(12.5)).color(TEXT)).wrap().selectable(true));
                }
                if f.items.len() > ITEMS_SHOWN {
                    let label = if all { "show fewer".to_string() } else { format!("show all {}", fmt_count(f.items.len())) };
                    if quiet(ui, &label).clicked() {
                        if all {
                            view.expanded.remove(&idx);
                        } else {
                            view.expanded.insert(idx);
                        }
                    }
                }
            }
            if !f.fixes.is_empty() {
                ui.add_space(6.0);
                for fix in &f.fixes {
                    fix_row(ui, fix, acts);
                }
            }
        });
    });
}

fn fix_row(ui: &mut Ui, fix: &Fix, acts: &mut Vec<Act>) {
    match fix {
        Fix::Options(opts) => {
            ui.horizontal(|ui| {
                ui.label(RichText::new("In the command:").color(TEXT_FAINT));
                chip(ui, &opts.join(" "));
            });
        }
        Fix::Step(text) => {
            ui.horizontal_top(|ui| {
                ui.label(RichText::new("›").color(TEXT_FAINT));
                ui.add(egui::Label::new(RichText::new(text).color(TEXT)).wrap());
            });
        }
        Fix::Link { label, url } => {
            ui.horizontal(|ui| {
                ui.label(RichText::new("›").color(TEXT_FAINT));
                ui.hyperlink_to(RichText::new(label).color(TEXT).underline(), url).on_hover_text(url);
            });
        }
        Fix::CopyDxvk { dlls, machine, dest } => {
            ui.add_space(4.0);
            ui.horizontal(|ui| {
                if secondary(ui, "Download DXVK…").clicked() {
                    acts.push(Act::DownloadDxvk { dlls: dlls.clone(), machine: *machine, dest: dest.clone() });
                }
                if secondary(ui, "Copy from a folder…").clicked() {
                    acts.push(Act::Pick(Purpose::Dxvk { dlls: dlls.clone(), machine: *machine, dest: dest.clone() }));
                }
                ui.label(RichText::new(format!("{} build; a file already there is kept as .orig", machine.dxvk_folder())).color(TEXT_FAINT));
            });
        }
    }
}

fn chip(ui: &mut Ui, text: &str) {
    Frame::new()
        .fill(theme::RAISED)
        .stroke(Stroke::new(1.0, LINE))
        .corner_radius(CornerRadius::same(theme::RADIUS))
        .inner_margin(Margin::symmetric(6, 2))
        .show(ui, |ui| ui.label(RichText::new(text).font(theme::mono(12.5)).color(TEXT)));
}

fn side(ui: &mut Ui, r: &Report, view: &mut ViewState, acts: &mut Vec<Act>, relink: Option<&Proc>, run: Option<&Proc>, log: &Log) {
    if let Some(cmd) = &r.command {
        theme::card().show(ui, |ui| {
            ui.set_width(ui.available_width());
            ui.label(RichText::new("Relink").size(15.5).color(TEXT));
            ui.add_space(2.0);
            ui.label(RichText::new("The command the checks add up to. It runs in the game's folder and writes the Linux program next to the exe.").color(TEXT_DIM));
            ui.add_space(8.0);
            code_block(ui, &cmd.shell());
            ui.add_space(10.0);
            let relinking = relink.is_some_and(|p| p.state() == ProcState::Running);
            ui.horizontal(|ui| {
                if primary(ui, if relinking { "Relinking…" } else { "Relink now" }, !relinking).clicked() {
                    acts.push(Act::Relink);
                }
                if secondary(ui, "Copy command").clicked() {
                    acts.push(Act::Copy(cmd.shell(), "the command"));
                }
            });
            if matches!(r.verdict, crate::analyze::Verdict::Blocked(_) | crate::analyze::Verdict::Setup(_)) && relink.is_none() {
                ui.add_space(6.0);
                ui.label(RichText::new("The steps on the left are not done yet: the result will most likely not run.").color(TEXT_FAINT));
            }
            if let Some(p) = relink {
                ui.add_space(10.0);
                relink_status(ui, p, cmd, run, view, acts, log);
            }
        });
        ui.add_space(14.0);
    }
    if let Some(c) = &r.coverage {
        theme::card().show(ui, |ui| {
            ui.set_width(ui.available_width());
            ui.label(RichText::new("Functions").size(15.5).color(TEXT));
            ui.add_space(6.0);
            ui.horizontal(|ui| {
                ui.label(RichText::new(fmt_count(c.total - c.missing)).size(28.0).color(TEXT));
                ui.label(RichText::new(format!("of {} available", fmt_count(c.total))).color(TEXT_DIM));
            });
            ui.add_space(4.0);
            widgets::split_bar(ui, &[(c.runtime, GREEN), (c.embedded, SLATE), (c.missing, RED)], 6.0);
            ui.add_space(8.0);
            legend_row(ui, GREEN, true, c.runtime, "from anywin");
            legend_row(ui, SLATE, true, c.embedded, "from the game's own DLLs");
            legend_row(ui, RED, false, c.missing, "missing");
            let worst: Vec<_> = c.groups.iter().filter(|g| g.missing > 0).take(4).collect();
            if !worst.is_empty() {
                ui.add_space(8.0);
                widgets::hline(ui);
                ui.add_space(6.0);
                for g in worst {
                    ui.horizontal(|ui| {
                        let what = match g.kind {
                            GroupKind::Absent => "not found".to_string(),
                            _ => format!("{} missing", fmt_count(g.missing)),
                        };
                        if quiet(ui, &g.label()).clicked() {
                            acts.push(Act::ShowFunctions(g.key.clone()));
                        }
                        ui.with_layout(egui::Layout::right_to_left(egui::Align::Center), |ui| {
                            ui.label(RichText::new(what).font(theme::mono(12.0)).color(RED));
                        });
                    });
                }
            }
            ui.add_space(8.0);
            if quiet(ui, "Open the function map").clicked() {
                acts.push(Act::SetTab(Tab::Functions));
            }
        });
    }
}

fn legend_row(ui: &mut Ui, color: egui::Color32, filled: bool, n: usize, label: &str) {
    ui.horizontal(|ui| {
        super::functions::square(ui, color, filled);
        ui.label(RichText::new(fmt_count(n)).font(theme::mono(12.5)).color(TEXT));
        ui.label(RichText::new(label).color(TEXT_DIM));
    });
}

fn relink_status(ui: &mut Ui, p: &Proc, cmd: &crate::analyze::RelinkCommand, run: Option<&Proc>, view: &mut ViewState, acts: &mut Vec<Act>, log: &Log) {
    match p.state() {
        ProcState::Running => {
            ui.horizontal(|ui| {
                widgets::spinner(ui);
                ui.label(RichText::new(format!("Relinking, {:.0} s", p.elapsed())).color(TEXT_DIM));
            });
            for l in log.tail(3) {
                ui.add(egui::Label::new(super::log_line(&l)).truncate());
            }
        }
        ProcState::Exited(Some(0)) => {
            let size = std::fs::metadata(&cmd.output).map(|m| m.len()).unwrap_or(0);
            let name = cmd.output.file_name().map(|n| n.to_string_lossy().into_owned()).unwrap_or_default();
            ui.horizontal(|ui| {
                severity_mark(ui, Severity::Ok);
                ui.label(RichText::new(format!("Built {name}")).color(TEXT));
                ui.label(RichText::new(format!("{} · {:.1} s", widgets::human_size(size), p.elapsed())).font(theme::mono(12.0)).color(TEXT_FAINT));
            });
            ui.add_space(6.0);
            let running = run.is_some_and(|r| r.state() == ProcState::Running);
            ui.horizontal(|ui| {
                if running {
                    if secondary(ui, "Stop").clicked() {
                        acts.push(Act::Stop);
                    }
                    widgets::spinner(ui);
                    ui.label(RichText::new("running").color(TEXT_DIM));
                } else {
                    if secondary(ui, "Run it").clicked() {
                        acts.push(Act::Run);
                    }
                    ui.checkbox(&mut view.debug_run, RichText::new("debug log").color(TEXT_DIM))
                        .on_hover_text("Runs with ANYWIN_DEBUG=1: failed DLL and function lookups go to the Log tab");
                }
            });
            if let Some(r) = run
                && let ProcState::Exited(code) = r.state() {
                    ui.add_space(4.0);
                    let text = match code {
                        Some(0) => "The game exited normally.".to_string(),
                        Some(c) => format!("The game exited with status {c}. The Log tab has its output."),
                        None => "The game was stopped or crashed. The Log tab has its output.".to_string(),
                    };
                    ui.label(RichText::new(text).color(TEXT_FAINT));
                }
        }
        _ => {
            ui.horizontal(|ui| {
                severity_mark(ui, Severity::Blocker);
                ui.label(RichText::new("The relink failed").color(TEXT));
            });
            for l in log.tail(4) {
                ui.add(egui::Label::new(super::log_line(&l)).wrap());
            }
            if quiet(ui, "Open the log").clicked() {
                acts.push(Act::SetTab(Tab::Log));
            }
        }
    }
}
