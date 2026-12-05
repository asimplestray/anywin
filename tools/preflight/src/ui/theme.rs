//! Colors, type and spacing. One dark theme, warm greys, color used only for status.

use std::process::Command;
use std::sync::Arc;

use eframe::egui::{
    self, Color32, CornerRadius, FontData, FontDefinitions, FontFamily, FontId, Margin, Stroke, TextStyle, Visuals,
};

use crate::model::Severity;

pub const BG: Color32 = Color32::from_rgb(0x15, 0x14, 0x13);
pub const SURFACE: Color32 = Color32::from_rgb(0x1c, 0x1b, 0x19);
pub const RAISED: Color32 = Color32::from_rgb(0x25, 0x23, 0x21);
pub const HOVER: Color32 = Color32::from_rgb(0x2e, 0x2c, 0x29);
pub const LINE: Color32 = Color32::from_rgb(0x2f, 0x2d, 0x2a);
pub const LINE_STRONG: Color32 = Color32::from_rgb(0x45, 0x42, 0x3e);

pub const TEXT: Color32 = Color32::from_rgb(0xe9, 0xe5, 0xde);
pub const TEXT_DIM: Color32 = Color32::from_rgb(0xa8, 0xa2, 0x9a);
pub const TEXT_FAINT: Color32 = Color32::from_rgb(0x74, 0x6f, 0x68);

pub const GREEN: Color32 = Color32::from_rgb(0x84, 0xb8, 0x62);
pub const AMBER: Color32 = Color32::from_rgb(0xe2, 0xa6, 0x3b);
pub const RED: Color32 = Color32::from_rgb(0xe2, 0x63, 0x4c);
pub const BLUE: Color32 = Color32::from_rgb(0x72, 0xa2, 0xd6);
/// The game's own code: neutral, it is neither good nor bad news.
pub const SLATE: Color32 = Color32::from_rgb(0x83, 0x8a, 0x96);

pub const RADIUS: u8 = 3;

pub fn severity_color(s: Severity) -> Color32 {
    match s {
        Severity::Blocker => RED,
        Severity::Action => AMBER,
        Severity::Warning => AMBER,
        Severity::Info => BLUE,
        Severity::Ok => GREEN,
    }
}

pub fn mono(size: f32) -> FontId {
    FontId::monospace(size)
}

pub fn body(size: f32) -> FontId {
    FontId::proportional(size)
}

pub fn install(ctx: &egui::Context) {
    install_fonts(ctx);
    ctx.set_theme(egui::Theme::Dark);
    ctx.all_styles_mut(|style| {
        style.text_styles = [
            (TextStyle::Small, body(12.0)),
            (TextStyle::Body, body(14.0)),
            (TextStyle::Button, body(14.0)),
            (TextStyle::Heading, body(21.0)),
            (TextStyle::Monospace, mono(13.0)),
        ]
        .into();
        let s = &mut style.spacing;
        s.item_spacing = egui::vec2(8.0, 6.0);
        s.button_padding = egui::vec2(12.0, 6.0);
        s.interact_size.y = 30.0;
        s.combo_height = 420.0;
        s.scroll.bar_width = 8.0;
        s.scroll.floating = true;

        let mut v = Visuals::dark();
        v.override_text_color = None;
        v.panel_fill = BG;
        v.window_fill = SURFACE;
        v.window_stroke = Stroke::new(1.0, LINE_STRONG);
        v.window_corner_radius = CornerRadius::same(RADIUS + 1);
        v.window_shadow = egui::Shadow { offset: [0, 4], blur: 16, spread: 0, color: Color32::from_black_alpha(90) };
        v.popup_shadow = v.window_shadow;
        v.menu_corner_radius = CornerRadius::same(RADIUS);
        v.extreme_bg_color = RAISED;
        v.text_edit_bg_color = Some(RAISED);
        v.code_bg_color = RAISED;
        v.faint_bg_color = SURFACE;
        v.hyperlink_color = TEXT;
        v.warn_fg_color = AMBER;
        v.error_fg_color = RED;
        v.selection.bg_fill = Color32::from_rgb(0x4a, 0x45, 0x3d);
        v.selection.stroke = Stroke::new(1.0, TEXT);
        v.striped = false;
        v.indent_has_left_vline = false;
        v.collapsing_header_frame = false;

        let w = &mut v.widgets;
        let r = CornerRadius::same(RADIUS);
        w.noninteractive.bg_fill = SURFACE;
        w.noninteractive.weak_bg_fill = SURFACE;
        w.noninteractive.bg_stroke = Stroke::new(1.0, LINE);
        w.noninteractive.fg_stroke = Stroke::new(1.0, TEXT_DIM);
        w.noninteractive.corner_radius = r;
        for (state, fill, stroke, fg) in [
            (&mut w.inactive, RAISED, LINE_STRONG, TEXT),
            (&mut w.hovered, HOVER, Color32::from_rgb(0x5c, 0x58, 0x52), TEXT),
            (&mut w.active, Color32::from_rgb(0x36, 0x33, 0x30), TEXT_DIM, TEXT),
            (&mut w.open, HOVER, LINE_STRONG, TEXT),
        ] {
            state.bg_fill = fill;
            state.weak_bg_fill = fill;
            state.bg_stroke = Stroke::new(1.0, stroke);
            state.fg_stroke = Stroke::new(1.0, fg);
            state.corner_radius = r;
            state.expansion = 0.0;
        }
        style.visuals = v;
    });
}

/// Uses the desktop's own sans-serif and monospace fonts (asked from fontconfig) when they can be
/// read, so the window looks like the rest of the system; egui's built-in fonts stay as fallback.
fn install_fonts(ctx: &egui::Context) {
    let mut defs = FontDefinitions::default();
    for (family, pattern, key) in [(FontFamily::Proportional, "sans-serif", "system-sans"), (FontFamily::Monospace, "monospace", "system-mono")] {
        let Some(bytes) = fc_match(pattern) else { continue };
        defs.font_data.insert(key.to_string(), Arc::new(FontData::from_owned(bytes)));
        defs.families.entry(family).or_default().insert(0, key.to_string());
    }
    ctx.set_fonts(defs);
}

fn fc_match(pattern: &str) -> Option<Vec<u8>> {
    let out = Command::new("fc-match").args(["-f", "%{file}", pattern]).output().ok()?;
    let path = String::from_utf8(out.stdout).ok()?;
    let lower = path.to_ascii_lowercase();
    // collections (.ttc) and bitmap formats are left to the fallback
    if !(lower.ends_with(".ttf") || lower.ends_with(".otf")) {
        return None;
    }
    std::fs::read(path.trim()).ok()
}

/// A frame for a block of content on the page.
pub fn card() -> egui::Frame {
    egui::Frame::new()
        .fill(SURFACE)
        .stroke(Stroke::new(1.0, LINE))
        .corner_radius(CornerRadius::same(RADIUS + 1))
        .inner_margin(Margin::same(16))
}
