//! The "Download DXVK" dialog: 2.4.1 (recommended) and the latest release are offered first; any
//! other release can be picked from the list GitHub returns. The download is cached, then the DLLs
//! the game needs are copied next to it.

use std::path::PathBuf;
use std::sync::Arc;
use std::sync::atomic::Ordering;
use std::sync::mpsc::{self, Receiver};

use eframe::egui::{self, Id, RichText, Ui};

use super::theme::{self, TEXT, TEXT_DIM, TEXT_FAINT};
use super::widgets::{self, human_size, primary, secondary};
use crate::checks::join_and;
use crate::dxvk::{self, Progress, RECOMMENDED, Release};
use crate::pe::Machine;

#[derive(Clone, Copy, PartialEq, Eq)]
enum Choice {
    Recommended,
    Latest,
    Other,
}

struct Download {
    version: String,
    progress: Arc<Progress>,
    rx: Receiver<Result<Vec<String>, String>>,
}

pub struct DxvkDialog {
    dlls: Vec<String>,
    machine: Machine,
    dest: PathBuf,
    releases: Option<Result<Vec<Release>, String>>,
    releases_rx: Option<Receiver<Result<Vec<Release>, String>>>,
    choice: Choice,
    other: usize,
    download: Option<Download>,
    error: Option<String>,
}

pub enum Outcome {
    Open,
    Cancelled,
    /// Copied: the version and what was done, one line per file.
    Done(String, Vec<String>),
}

impl DxvkDialog {
    pub fn new(dlls: Vec<String>, machine: Machine, dest: PathBuf, ctx: &egui::Context) -> DxvkDialog {
        let (tx, rx) = mpsc::channel();
        let ctx = ctx.clone();
        std::thread::spawn(move || {
            let _ = tx.send(dxvk::releases());
            ctx.request_repaint();
        });
        DxvkDialog {
            dlls,
            machine,
            dest,
            releases: None,
            releases_rx: Some(rx),
            choice: Choice::Recommended,
            other: 0,
            download: None,
            error: None,
        }
    }

    fn list(&self) -> &[Release] {
        match &self.releases {
            Some(Ok(l)) => l,
            _ => &[],
        }
    }

    /// The newest release that is not a pre-release.
    fn latest(&self) -> Option<&Release> {
        self.list().iter().find(|r| !r.prerelease)
    }

    fn chosen(&self) -> Option<Release> {
        match self.choice {
            Choice::Recommended => {
                Some(self.list().iter().find(|r| r.version == RECOMMENDED).cloned().unwrap_or_else(|| Release::by_version(RECOMMENDED)))
            }
            Choice::Latest => self.latest().cloned(),
            Choice::Other => self.list().get(self.other).cloned(),
        }
    }

    fn start(&mut self, release: Release, ctx: &egui::Context) {
        let (tx, rx) = mpsc::channel();
        let progress = Arc::new(Progress::default());
        let (p, dlls, machine, dest, ctx2) = (progress.clone(), self.dlls.clone(), self.machine, self.dest.clone(), ctx.clone());
        let r = release.clone();
        std::thread::spawn(move || {
            let result = dxvk::fetch(&r, &p).and_then(|dir| {
                let mut lines = vec![format!("DXVK {} in {}", r.version, dir.display())];
                lines.extend(dxvk::copy(&dir, &dlls, machine, &dest)?);
                Ok(lines)
            });
            let _ = tx.send(result);
            ctx2.request_repaint();
        });
        self.error = None;
        self.download = Some(Download { version: release.version, progress, rx });
    }

    pub fn show(&mut self, ctx: &egui::Context) -> Outcome {
        if let Some(rx) = &self.releases_rx
            && let Ok(r) = rx.try_recv() {
                if let Ok(list) = &r {
                    self.other = list.iter().position(|x| x.version == RECOMMENDED).unwrap_or(0);
                }
                self.releases = Some(r);
                self.releases_rx = None;
            }
        if let Some(d) = &self.download {
            match d.rx.try_recv() {
                Ok(Ok(lines)) => return Outcome::Done(d.version.clone(), lines),
                Ok(Err(e)) => {
                    self.error = Some(e);
                    self.download = None;
                }
                Err(_) => ctx.request_repaint_after(std::time::Duration::from_millis(100)),
            }
        }

        let mut outcome = Outcome::Open;
        let busy = self.download.is_some();
        let resp = egui::Modal::new(Id::new("dxvk-download"))
            .frame(theme::card().inner_margin(egui::Margin::same(22)))
            .backdrop_color(egui::Color32::from_black_alpha(150))
            .show(ctx, |ui| {
                ui.set_width(500.0);
                self.body(ui, ctx, &mut outcome);
            });
        if resp.should_close() && !busy && matches!(outcome, Outcome::Open) {
            outcome = Outcome::Cancelled;
        }
        outcome
    }

    fn body(&mut self, ui: &mut Ui, ctx: &egui::Context, outcome: &mut Outcome) {
        ui.label(RichText::new("Download DXVK").size(18.0).color(TEXT));
        ui.add_space(4.0);
        let names: Vec<String> = self.dlls.clone();
        ui.add(
            egui::Label::new(
                RichText::new(format!(
                    "preflight downloads the release from DXVK's GitHub page and copies {} ({} build) next to the game.",
                    join_and(&names),
                    self.machine.dxvk_folder()
                ))
                .color(TEXT_DIM),
            )
            .wrap(),
        );
        ui.add_space(14.0);

        let busy = self.download.is_some();
        ui.add_enabled_ui(!busy, |ui| {
            radio(ui, &mut self.choice, Choice::Recommended, &format!("DXVK {RECOMMENDED}"), Some("recommended"));
            match (&self.releases, self.latest()) {
                (None, _) => {
                    ui.horizontal(|ui| {
                        ui.add_space(24.0);
                        widgets::spinner(ui);
                        ui.label(RichText::new("looking up the latest release").color(TEXT_FAINT));
                    });
                }
                (Some(Ok(_)), Some(latest)) if latest.version == RECOMMENDED => {
                    ui.horizontal(|ui| {
                        ui.add_space(24.0);
                        ui.label(RichText::new(format!("{RECOMMENDED} is also the latest release")).color(TEXT_FAINT));
                    });
                }
                (Some(Ok(_)), Some(latest)) => {
                    let label = format!("DXVK {}", latest.version);
                    radio(ui, &mut self.choice, Choice::Latest, &label, Some("latest"));
                }
                (Some(Err(e)), _) => {
                    ui.horizontal(|ui| {
                        ui.add_space(24.0);
                        ui.add(egui::Label::new(RichText::new(format!("No release list: {e}")).color(theme::AMBER)).wrap());
                    });
                }
                _ => {}
            }
            if !self.list().is_empty() {
                ui.horizontal(|ui| {
                    radio(ui, &mut self.choice, Choice::Other, "Another release", None);
                    if self.choice == Choice::Other {
                        let list = self.list().to_vec();
                        let selected = list.get(self.other).map(release_label).unwrap_or_default();
                        egui::ComboBox::from_id_salt("dxvk-other").width(200.0).height(300.0).selected_text(selected).show_ui(ui, |ui| {
                            for (i, r) in list.iter().enumerate() {
                                ui.selectable_value(&mut self.other, i, release_label(r));
                            }
                        });
                    }
                });
            }
        });

        ui.add_space(16.0);
        if let Some(d) = &self.download {
            let done = d.progress.done.load(Ordering::Relaxed);
            let total = d.progress.total.load(Ordering::Relaxed);
            ui.horizontal(|ui| {
                widgets::spinner(ui);
                let text = if total > 0 {
                    format!("Downloading DXVK {}: {} of {}", d.version, human_size(done), human_size(total))
                } else if done > 0 {
                    format!("Downloading DXVK {}: {}", d.version, human_size(done))
                } else {
                    format!("Getting DXVK {}", d.version)
                };
                ui.label(RichText::new(text).color(TEXT_DIM));
            });
            if total > 0 {
                ui.add_space(4.0);
                widgets::split_bar(ui, &[(done as usize, TEXT_DIM), (total.saturating_sub(done) as usize, theme::RAISED)], 4.0);
            }
            ui.add_space(8.0);
        }
        if let Some(e) = &self.error {
            ui.add(egui::Label::new(RichText::new(e).color(theme::RED)).wrap());
            ui.add_space(8.0);
        }

        ui.horizontal(|ui| {
            let chosen = self.chosen();
            let label = match &chosen {
                Some(r) => format!("Download {} and copy", r.version),
                None => "Download and copy".to_string(),
            };
            if primary(ui, &label, chosen.is_some() && !busy).clicked()
                && let Some(r) = chosen {
                    self.start(r, ctx);
                }
            if !busy && secondary(ui, "Cancel").clicked() {
                *outcome = Outcome::Cancelled;
            }
        });
        ui.add_space(8.0);
        ui.add(
            egui::Label::new(
                RichText::new(format!(
                    "Kept in {}, so other games do not download it again. A file already next to the game is kept as .orig.",
                    dxvk::cache_dir("").display()
                ))
                .small()
                .color(TEXT_FAINT),
            )
            .wrap(),
        );
    }
}

fn release_label(r: &Release) -> String {
    let mut s = r.version.clone();
    if r.prerelease {
        s.push_str("  pre-release");
    }
    if r.version == RECOMMENDED {
        s.push_str("  recommended");
    }
    s
}

fn radio(ui: &mut Ui, value: &mut Choice, this: Choice, label: &str, tag: Option<&str>) {
    ui.horizontal(|ui| {
        ui.radio_value(value, this, RichText::new(label).color(TEXT));
        if let Some(t) = tag {
            ui.label(RichText::new(t).font(theme::mono(12.0)).color(TEXT_FAINT));
        }
    });
}
