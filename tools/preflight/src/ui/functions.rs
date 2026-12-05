//! The Functions tab: one square per imported function, grouped by the DLL that answers it.
//! Filled squares are available (green from anywin, grey from the game's own DLLs), outlined red
//! squares are missing. Hover a square for its name; click a DLL to list its functions.

const SCROLL_ID: &str = "functions";

use eframe::egui::{self, Color32, CornerRadius, Pos2, Rect, RichText, Sense, Stroke, StrokeKind, Ui, Vec2};

use super::ViewState;
use super::theme::{self, GREEN, RED, SLATE, TEXT, TEXT_DIM, TEXT_FAINT};
use super::widgets::{hline, quiet};
use crate::analyze::Report;
use crate::anywin::Binding;
use crate::checks::{fmt_count, join_and};
use crate::checks::DXVK_DLLS;
use crate::coverage::{Func, Group, GroupKind};

const CELL: f32 = 10.0;
const GAP: f32 = 3.0;

fn color_of(b: Binding) -> (Color32, bool) {
    match b {
        Binding::Runtime => (GREEN, true),
        Binding::Embedded => (SLATE, true),
        Binding::Missing => (RED, false),
    }
}

/// A legend square, the same shape as the map's.
pub fn square(ui: &mut Ui, color: Color32, filled: bool) {
    let (rect, _) = ui.allocate_exact_size(Vec2::new(CELL + 4.0, 16.0), Sense::hover());
    paint_cell(ui.painter(), Rect::from_center_size(rect.center(), Vec2::splat(CELL)), color, filled, 1.0);
}

fn paint_cell(p: &egui::Painter, r: Rect, color: Color32, filled: bool, alpha: f32) {
    let c = color.gamma_multiply(alpha);
    if filled {
        p.rect_filled(r, CornerRadius::same(1), c);
    } else {
        p.rect_stroke(r.shrink(0.5), CornerRadius::same(1), Stroke::new(1.5, c), StrokeKind::Inside);
    }
}

pub fn show(ui: &mut Ui, r: &Report, view: &mut ViewState) {
    let Some(cov) = &r.coverage else {
        ui.label(RichText::new("No function list: anywin could not read the program. The Overview tab says why.").color(TEXT_DIM));
        return;
    };

    ui.horizontal(|ui| {
        ui.add(
            egui::TextEdit::singleline(&mut view.filter)
                .hint_text("Filter by function or DLL")
                .font(theme::mono(13.0))
                .desired_width(280.0)
                .margin(egui::vec2(8.0, 5.0)),
        );
        if !view.filter.is_empty() && quiet(ui, "clear").clicked() {
            view.filter.clear();
        }
        ui.add_space(8.0);
        ui.checkbox(&mut view.missing_only, RichText::new("Missing only").color(TEXT_DIM));
        ui.with_layout(egui::Layout::right_to_left(egui::Align::Center), |ui| {
            for (label, color, filled) in [("missing", RED, false), ("game's DLLs", SLATE, true), ("anywin", GREEN, true)].iter() {
                ui.label(RichText::new(*label).color(TEXT_DIM));
                square(ui, *color, *filled);
                ui.add_space(6.0);
            }
        });
    });
    ui.add_space(10.0);

    let needle = view.filter.trim().to_ascii_lowercase();
    let groups: Vec<&Group> = cov
        .groups
        .iter()
        .filter(|g| !view.missing_only || g.missing > 0)
        .filter(|g| needle.is_empty() || group_matches(g, &needle) || g.funcs.iter().any(|f| f.name.to_ascii_lowercase().contains(&needle)))
        .collect();

    if groups.is_empty() {
        ui.add_space(20.0);
        ui.label(RichText::new(if view.missing_only && needle.is_empty() { "Nothing is missing." } else { "No function matches." }).color(TEXT_DIM));
        return;
    }

    egui::ScrollArea::vertical().id_salt(SCROLL_ID).auto_shrink([false, false]).show(ui, |ui| {
        for (i, g) in groups.iter().enumerate() {
            if i > 0 {
                hline(ui);
            }
            ui.add_space(7.0);
            group(ui, g, &needle, view);
            ui.add_space(7.0);
        }
        ui.add_space(20.0);
    });
}

fn group_matches(g: &Group, needle: &str) -> bool {
    g.key.contains(needle) || g.imported_as.iter().any(|d| d.to_ascii_lowercase().contains(needle))
}

const LABEL_W: f32 = 240.0;
const COUNT_W: f32 = 110.0;

/// One DLL as a row: name and kind on the left, its squares in the middle, counts on the right.
/// Clicking the name lists the functions under the row.
fn group(ui: &mut Ui, g: &Group, needle: &str, view: &mut ViewState) {
    let open = view.open_groups.contains(&g.key);
    let (kind, kind_color) = match g.kind {
        GroupKind::Runtime => ("anywin", TEXT_FAINT),
        GroupKind::Game => ("the game's DLL", TEXT_FAINT),
        GroupKind::Absent if DXVK_DLLS.contains(&g.key.as_str()) => ("comes with DXVK, not in the folder", theme::AMBER),
        GroupKind::Absent => ("not found anywhere", RED),
    };
    ui.horizontal_top(|ui| {
        let left = ui
            .allocate_ui_with_layout(egui::vec2(LABEL_W, 0.0), egui::Layout::top_down(egui::Align::Min), |ui| {
                ui.set_width(LABEL_W);
                ui.spacing_mut().item_spacing.y = 0.0;
                ui.spacing_mut().interact_size.y = 16.0;
                ui.horizontal(|ui| {
                    let (tri, _) = ui.allocate_exact_size(Vec2::new(10.0, 16.0), Sense::hover());
                    let c = tri.center();
                    let pts = if open {
                        vec![c + Vec2::new(-4.0, -2.0), c + Vec2::new(4.0, -2.0), c + Vec2::new(0.0, 3.0)]
                    } else {
                        vec![c + Vec2::new(-2.0, -4.0), c + Vec2::new(3.0, 0.0), c + Vec2::new(-2.0, 4.0)]
                    };
                    ui.painter().add(egui::Shape::convex_polygon(pts, TEXT_DIM, Stroke::NONE));
                    ui.add(egui::Label::new(RichText::new(g.label()).font(theme::mono(13.5)).color(TEXT)).truncate().selectable(false));
                });
                ui.horizontal(|ui| {
                    ui.add_space(18.0);
                    ui.add(egui::Label::new(RichText::new(kind).small().color(kind_color)).truncate().selectable(false));
                });
            })
            .response;
        let names: Vec<String> = g.imported_as.iter().cloned().collect();
        let shown = if names.len() > 6 { format!("{} and {} more", names[..5].join(", "), names.len() - 5) } else { join_and(&names) };
        let resp = ui
            .interact(left.rect, ui.id().with(("group", &g.key)), Sense::click())
            .on_hover_cursor(egui::CursorIcon::PointingHand)
            .on_hover_text(format!("imported as {shown}\nclick to list the functions"));
        if resp.clicked() {
            if open {
                view.open_groups.remove(&g.key);
            } else {
                view.open_groups.insert(g.key.clone());
            }
        }

        let cells_w = (ui.available_width() - COUNT_W - 2.0 * ui.spacing().item_spacing.x).max(CELL);
        ui.allocate_ui_with_layout(egui::vec2(cells_w, 0.0), egui::Layout::top_down(egui::Align::Min), |ui| {
            ui.set_width(cells_w);
            ui.add_space(3.0);
            cells(ui, g, needle);
        });
        ui.allocate_ui_with_layout(egui::vec2(COUNT_W, 0.0), egui::Layout::top_down(egui::Align::Max), |ui| {
            ui.set_width(COUNT_W);
            ui.spacing_mut().item_spacing.y = 1.0;
            ui.label(RichText::new(format!("{} / {}", fmt_count(g.available), fmt_count(g.funcs.len()))).font(theme::mono(12.5)).color(TEXT_DIM));
            if g.missing > 0 {
                ui.label(RichText::new(format!("{} missing", fmt_count(g.missing))).font(theme::mono(12.0)).color(RED));
            }
        });
    });

    if open {
        ui.add_space(8.0);
        ui.horizontal(|ui| {
            ui.add_space(18.0);
            ui.vertical(|ui| list(ui, g, needle));
        });
    }
}

/// The square map of one group, wrapped to the width; hovering shows the function.
fn cells(ui: &mut Ui, g: &Group, needle: &str) {
    let width = ui.available_width().max(CELL);
    let per_row = ((width + GAP) / (CELL + GAP)).floor().max(1.0) as usize;
    let rows = g.funcs.len().div_ceil(per_row);
    let size = Vec2::new(width, rows as f32 * (CELL + GAP) - GAP);
    let (rect, resp) = ui.allocate_exact_size(size, Sense::hover());
    let p = ui.painter();
    let mut hovered: Option<&Func> = None;
    let pointer = resp.hover_pos();
    let name_hit = |f: &Func| needle.is_empty() || f.name.to_ascii_lowercase().contains(needle) || group_matches(g, needle);
    for (i, f) in g.funcs.iter().enumerate() {
        let (row, col) = (i / per_row, i % per_row);
        let min = Pos2::new(rect.left() + col as f32 * (CELL + GAP), rect.top() + row as f32 * (CELL + GAP));
        let r = Rect::from_min_size(min, Vec2::splat(CELL));
        let (color, filled) = color_of(f.binding);
        let alpha = if name_hit(f) { 1.0 } else { 0.18 };
        paint_cell(p, r, color, filled, alpha);
        if pointer.is_some_and(|pt| r.expand(GAP / 2.0).contains(pt)) {
            hovered = Some(f);
            p.rect_stroke(r.expand(1.5), CornerRadius::same(2), Stroke::new(1.0, TEXT), StrokeKind::Outside);
        }
    }
    if let Some(f) = hovered {
        let label = g.label();
        resp.on_hover_ui_at_pointer(|ui| func_tooltip(ui, f, &label));
    }
}

fn func_tooltip(ui: &mut Ui, f: &Func, dll: &str) {
    ui.label(RichText::new(&f.name).font(theme::mono(13.0)).color(TEXT));
    let status = match f.binding {
        Binding::Runtime => "implemented by anywin",
        Binding::Embedded => "in the game's own DLL",
        Binding::Missing => "missing: a call returns 0",
    };
    ui.label(RichText::new(format!("{dll} · {status}")).color(TEXT_DIM));
    if let Some(e) = &f.error {
        ui.label(RichText::new(e).color(RED));
    }
    let by = if f.importers.len() > 3 {
        format!("{} and {} more", f.importers[..3].join(", "), f.importers.len() - 3)
    } else {
        join_and(&f.importers)
    };
    ui.label(RichText::new(format!("imported by {by}")).small().color(TEXT_FAINT));
}

/// Every function of the group as text, missing ones first, in columns.
fn list(ui: &mut Ui, g: &Group, needle: &str) {
    let col_w = 250.0;
    let cols = ((ui.available_width() / col_w).floor() as usize).max(1);
    let funcs: Vec<&Func> =
        g.funcs.iter().filter(|f| needle.is_empty() || group_matches(g, needle) || f.name.to_ascii_lowercase().contains(needle)).collect();
    egui::Grid::new(("list", &g.key)).num_columns(cols).min_col_width(col_w - 10.0).spacing([10.0, 3.0]).show(ui, |ui| {
        for (i, f) in funcs.iter().enumerate() {
            ui.horizontal(|ui| {
                let (color, filled) = color_of(f.binding);
                let (rect, _) = ui.allocate_exact_size(Vec2::new(CELL, 14.0), Sense::hover());
                paint_cell(ui.painter(), Rect::from_center_size(rect.center(), Vec2::splat(8.0)), color, filled, 1.0);
                let text_color = if f.binding == Binding::Missing { TEXT } else { TEXT_DIM };
                ui.add(egui::Label::new(RichText::new(&f.name).font(theme::mono(12.0)).color(text_color)).truncate().selectable(true))
                    .on_hover_ui(|ui| func_tooltip(ui, f, &g.label()));
            });
            if (i + 1) % cols == 0 {
                ui.end_row();
            }
        }
    });
}
