//! The Files tab: what goes into the relinked program, and what stays out.

const SCROLL_ID: &str = "files";

use eframe::egui::{self, RichText, Ui};

use super::theme::{self, TEXT, TEXT_DIM, TEXT_FAINT};
use super::widgets::{human_size, section};
use crate::analyze::Report;
use crate::pe::Machine;

pub fn show(ui: &mut Ui, r: &Report) {
    egui::ScrollArea::vertical().id_salt(SCROLL_ID).auto_shrink([false, false]).show(ui, |ui| {
        section(ui, "Built into the program", Some(r.modules.len()));
        ui.label(RichText::new("The exe and every DLL anywin embeds. Imported DLLs are found by reading the game; \"named in code\" ones because the game writes their name to load them itself.").color(TEXT_DIM));
        ui.add_space(8.0);
        egui::Grid::new("modules").num_columns(5).spacing([24.0, 6.0]).show(ui, |ui| {
            for h in ["File", "Why", "Build", "Size", "Location"] {
                ui.label(RichText::new(h).small().color(TEXT_FAINT));
            }
            ui.end_row();
            for m in &r.modules {
                ui.label(RichText::new(&m.name).font(theme::mono(13.0)).color(TEXT));
                ui.label(RichText::new(m.why.describe()).color(TEXT_DIM));
                ui.label(RichText::new(m.machine.map(Machine::bits).unwrap_or("not found")).color(TEXT_DIM));
                ui.label(RichText::new(if m.size > 0 { human_size(m.size) } else { String::new() }).font(theme::mono(12.5)).color(TEXT_DIM));
                let loc = m.path.as_ref().and_then(|p| p.parent()).map(|d| d.strip_prefix(&r.root).unwrap_or(d).display().to_string());
                let loc = match loc.as_deref() {
                    Some("") => "game folder".to_string(),
                    Some(l) => format!("{l}/"),
                    None => String::new(),
                };
                ui.label(RichText::new(loc).font(theme::mono(12.5)).color(TEXT_FAINT));
                ui.end_row();
            }
        });
        let total: u64 = r.modules.iter().map(|m| m.size).sum();
        ui.add_space(6.0);
        ui.label(RichText::new(format!("{} of Windows code in all", human_size(total))).color(TEXT_FAINT));

        if !r.left_out.is_empty() {
            ui.add_space(22.0);
            section(ui, "In the folder, not built in", Some(r.left_out.len()));
            ui.label(RichText::new("DLLs of the same build that nothing in the game names. Add one with --bundle FILE if the game loads it by path.").color(TEXT_DIM));
            ui.add_space(8.0);
            egui::Grid::new("left_out").num_columns(2).spacing([24.0, 4.0]).show(ui, |ui| {
                for f in &r.left_out {
                    let rel = f.path.strip_prefix(&r.root).unwrap_or(&f.path).display().to_string();
                    ui.label(RichText::new(rel).font(theme::mono(12.5)).color(TEXT_DIM));
                    ui.label(RichText::new(human_size(f.size)).font(theme::mono(12.5)).color(TEXT_FAINT));
                    ui.end_row();
                }
            });
        }
        ui.add_space(24.0);
    });
}
