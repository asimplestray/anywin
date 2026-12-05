//! Small pieces the views share.

use eframe::egui::{self, Color32, CornerRadius, Response, RichText, Sense, Stroke, StrokeKind, Ui, Vec2};

use super::theme::{self, LINE, TEXT, TEXT_DIM, TEXT_FAINT};
use crate::model::Severity;

/// The status mark in front of a finding. Shape carries the meaning as well as color, so the marks
/// still read without color vision: a filled square needs doing, an outlined one is a limit, a
/// small dot is a note, a tick is fine.
pub fn severity_mark(ui: &mut Ui, s: Severity) -> Response {
    let (rect, resp) = ui.allocate_exact_size(Vec2::new(14.0, 18.0), Sense::hover());
    let c = theme::severity_color(s);
    let center = rect.center();
    let p = ui.painter();
    match s {
        Severity::Blocker | Severity::Action => {
            p.rect_filled(egui::Rect::from_center_size(center, Vec2::splat(9.0)), CornerRadius::same(1), c);
        }
        Severity::Warning => {
            p.rect_stroke(egui::Rect::from_center_size(center, Vec2::splat(8.0)), CornerRadius::same(1), Stroke::new(1.5, c), StrokeKind::Inside);
        }
        Severity::Info => {
            p.circle_filled(center, 3.0, c);
        }
        Severity::Ok => {
            let a = center + Vec2::new(-4.0, 0.0);
            let b = center + Vec2::new(-1.2, 3.0);
            let d = center + Vec2::new(4.5, -3.5);
            p.line_segment([a, b], Stroke::new(1.8, c));
            p.line_segment([b, d], Stroke::new(1.8, c));
        }
    }
    resp
}

/// A plain-text tab; the active one is underlined.
pub fn tab(ui: &mut Ui, active: bool, label: &str, count: Option<String>) -> Response {
    let mut job = egui::text::LayoutJob::default();
    let color = if active { TEXT } else { TEXT_DIM };
    job.append(label, 0.0, egui::TextFormat { font_id: theme::body(14.0), color, ..Default::default() });
    if let Some(c) = count {
        job.append(&format!("  {c}"), 0.0, egui::TextFormat { font_id: theme::mono(12.0), color: TEXT_FAINT, ..Default::default() });
    }
    let galley = ui.painter().layout_job(job);
    let size = galley.size() + Vec2::new(4.0, 14.0);
    let (rect, resp) = ui.allocate_exact_size(size, Sense::click());
    let resp = resp.on_hover_cursor(egui::CursorIcon::PointingHand);
    let text_pos = rect.left_top() + Vec2::new(2.0, 4.0);
    ui.painter().galley(text_pos, galley, color);
    if active {
        ui.painter().line_segment([rect.left_bottom(), rect.right_bottom()], Stroke::new(2.0, TEXT));
    } else if resp.hovered() {
        ui.painter().line_segment([rect.left_bottom(), rect.right_bottom()], Stroke::new(1.0, theme::LINE_STRONG));
    }
    resp
}

/// The one strong button on a view: light fill, dark label.
pub fn primary(ui: &mut Ui, label: &str, enabled: bool) -> Response {
    let text = RichText::new(label).color(if enabled { theme::BG } else { TEXT_FAINT }).strong();
    let fill = if enabled { TEXT } else { theme::RAISED };
    ui.add_enabled(enabled, egui::Button::new(text).fill(fill).stroke(Stroke::NONE).corner_radius(CornerRadius::same(theme::RADIUS)))
        .on_hover_cursor(egui::CursorIcon::PointingHand)
}

pub fn secondary(ui: &mut Ui, label: &str) -> Response {
    ui.add(egui::Button::new(label)).on_hover_cursor(egui::CursorIcon::PointingHand)
}

/// A link-like text button.
pub fn quiet(ui: &mut Ui, label: &str) -> Response {
    let r = ui.add(egui::Label::new(RichText::new(label).color(TEXT_DIM)).sense(Sense::click()));
    if r.hovered() {
        let y = r.rect.bottom() - 1.0;
        ui.painter().line_segment([egui::pos2(r.rect.left(), y), egui::pos2(r.rect.right(), y)], Stroke::new(1.0, TEXT_DIM));
    }
    r.on_hover_cursor(egui::CursorIcon::PointingHand)
}

/// A small heading over a group of content.
pub fn section(ui: &mut Ui, title: &str, count: Option<usize>) {
    ui.horizontal(|ui| {
        ui.label(RichText::new(title).color(TEXT_DIM).size(13.0).strong());
        if let Some(n) = count {
            ui.label(RichText::new(n.to_string()).font(theme::mono(12.0)).color(TEXT_FAINT));
        }
    });
}

pub fn hline(ui: &mut Ui) {
    let w = ui.available_width();
    let (rect, _) = ui.allocate_exact_size(Vec2::new(w, 1.0), Sense::hover());
    ui.painter().line_segment([rect.left_center(), rect.right_center()], Stroke::new(1.0, LINE));
}

/// A block of monospace text on a sunken background, selectable.
pub fn code_block(ui: &mut Ui, text: &str) {
    egui::Frame::new()
        .fill(theme::BG)
        .stroke(Stroke::new(1.0, LINE))
        .corner_radius(CornerRadius::same(theme::RADIUS))
        .inner_margin(egui::Margin::symmetric(10, 8))
        .show(ui, |ui| {
            ui.set_width(ui.available_width());
            ui.add(egui::Label::new(RichText::new(text).font(theme::mono(12.5)).color(TEXT)).wrap().selectable(true));
        });
}

/// A thin bar split in colored parts, proportional to the values.
pub fn split_bar(ui: &mut Ui, parts: &[(usize, Color32)], height: f32) {
    let w = ui.available_width();
    let (rect, _) = ui.allocate_exact_size(Vec2::new(w, height), Sense::hover());
    let total: usize = parts.iter().map(|p| p.0).sum();
    let p = ui.painter();
    p.rect_filled(rect, CornerRadius::same(1), theme::RAISED);
    if total == 0 {
        return;
    }
    let mut x = rect.left();
    for (n, c) in parts {
        if *n == 0 {
            continue;
        }
        // a part never shrinks below 2 px, so a single missing function stays visible
        let pw = (rect.width() * *n as f32 / total as f32).max(2.0);
        let r = egui::Rect::from_min_max(egui::pos2(x, rect.top()), egui::pos2((x + pw).min(rect.right()), rect.bottom()));
        p.rect_filled(r, CornerRadius::ZERO, *c);
        x += pw;
    }
}

/// A spinner drawn in the text color, quieter than egui's default.
pub fn spinner(ui: &mut Ui) {
    ui.add(egui::Spinner::new().size(14.0).color(TEXT_DIM));
}

pub fn human_size(n: u64) -> String {
    let f = n as f64;
    if f >= 1e9 {
        format!("{:.1} GB", f / 1e9)
    } else if f >= 1e6 {
        format!("{:.1} MB", f / 1e6)
    } else if f >= 1e3 {
        format!("{:.0} kB", f / 1e3)
    } else {
        format!("{n} B")
    }
}
