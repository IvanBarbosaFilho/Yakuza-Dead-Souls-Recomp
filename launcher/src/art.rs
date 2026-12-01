//! The launcher's look (Dead Souls, after the cover: red Kamurocho, guns, brass): the Shippori Mincho faces (SIL OFL 1.1, subset to the characters used;
//! assets/OFL-ShipporiMincho.txt) and the hero panel, all drawn in code -- no art from the game.

use eframe::egui::{
    self, epaint::PathShape, Align2, Color32, CornerRadius, FontData, FontDefinitions, FontFamily,
    FontId, Pos2, Rect, Response, Sense, Shape, Stroke, StrokeKind, Ui, Vec2,
};
use std::sync::Arc;

pub const BG: Color32 = Color32::from_rgb(0x0F, 0x0C, 0x0C);
pub const PANEL: Color32 = Color32::from_rgb(0x15, 0x10, 0x10);
pub const CARD: Color32 = Color32::from_rgb(0x1C, 0x15, 0x15);
pub const FIELD: Color32 = Color32::from_rgb(0x26, 0x1C, 0x1C);
pub const LINE: Color32 = Color32::from_rgb(0x3C, 0x2A, 0x2A);
pub const CRIMSON: Color32 = Color32::from_rgb(0x9E, 0x10, 0x0E);
pub const CRIMSON_HI: Color32 = Color32::from_rgb(0xD8, 0x22, 0x1A);
pub const GOLD: Color32 = Color32::from_rgb(0xD0, 0xA6, 0x4C);
pub const GOLD_DIM: Color32 = Color32::from_rgb(0x7A, 0x62, 0x30);
pub const TEXT: Color32 = Color32::from_rgb(0xEE, 0xE8, 0xE4);
pub const MUTED: Color32 = Color32::from_rgb(0x9C, 0x90, 0x8C);
pub const BAD: Color32 = Color32::from_rgb(0xD8, 0x5A, 0x4C);

pub fn mincho() -> FontFamily {
    FontFamily::Name("mincho".into())
}
pub fn mincho_bold() -> FontFamily {
    FontFamily::Name("mincho-bold".into())
}
pub fn title(size: f32) -> FontId {
    FontId::new(size, mincho_bold())
}

pub fn setup_fonts(ctx: &egui::Context) {
    let mut f = FontDefinitions::default();
    f.font_data.insert(
        "mincho".into(),
        Arc::new(FontData::from_static(include_bytes!("../assets/ShipporiMincho-Regular.subset.ttf"))),
    );
    f.font_data.insert(
        "mincho-bold".into(),
        Arc::new(FontData::from_static(include_bytes!("../assets/ShipporiMincho-Bold.subset.ttf"))),
    );
    // egui's own faces stay behind each family for anything the subset lacks (the check marks)
    let fallback = f.families.get(&FontFamily::Proportional).cloned().unwrap_or_default();
    let with = |first: &str| {
        let mut v = vec![first.to_string()];
        v.extend(fallback.iter().cloned());
        v
    };
    f.families.insert(mincho(), with("mincho"));
    f.families.insert(mincho_bold(), with("mincho-bold"));
    f.families.insert(FontFamily::Proportional, with("mincho"));
    ctx.set_fonts(f);
}

/// A tiny deterministic hash -> [0,1): the embers' fixed traits.
fn h(i: u32, k: u32) -> f32 {
    let mut x = i.wrapping_mul(0x9E37_79B1) ^ k.wrapping_mul(0x85EB_CA77);
    x ^= x >> 15;
    x = x.wrapping_mul(0x2C1B_3C6D);
    x ^= x >> 12;
    (x & 0xFFFF) as f32 / 65536.0
}

fn vgradient(p: &egui::Painter, r: Rect, top: Color32, bottom: Color32) {
    let mut mesh = egui::Mesh::default();
    mesh.colored_vertex(r.left_top(), top);
    mesh.colored_vertex(r.right_top(), top);
    mesh.colored_vertex(r.right_bottom(), bottom);
    mesh.colored_vertex(r.left_bottom(), bottom);
    mesh.add_triangle(0, 1, 2);
    mesh.add_triangle(0, 2, 3);
    p.add(Shape::mesh(mesh));
}

fn rgba(r: u8, g: u8, b: u8, a: u8) -> Color32 {
    Color32::from_rgba_unmultiplied(r, g, b, a)
}

/// A soft glow: many faint discs, no visible steps.
fn glow(p: &egui::Painter, c: Pos2, rad: f32, spread: f32, col: (u8, u8, u8), strength: f32) {
    for k in (1..=40).rev() {
        let f = 1.0 - k as f32 / 40.0;
        let a = (strength * f.powf(2.0)).round() as u8;
        if a == 0 {
            continue;
        }
        p.circle_filled(c, rad + k as f32 * spread, rgba(col.0, col.1, col.2, a));
    }
}

/// A skyline layer: blocks of random width/height from `base` up, with lit windows (some flicker)
/// and rooftop details. `seed` picks the city block.
fn skyline(p: &egui::Painter, r: Rect, base: f32, max_h: f32, seed: u32, color: Color32, windows: bool, t: f32) {
    let ground = r.top() + r.height() * base;
    let mut x = r.left() - 10.0;
    let mut i = 0u32;
    while x < r.right() + 10.0 {
        let w = 26.0 + h(i, seed) * 44.0;
        let bh = max_h * (0.35 + h(i, seed + 1) * 0.65);
        let b = Rect::from_min_max(Pos2::new(x, ground - bh), Pos2::new(x + w - 2.0, ground + 2.0));
        p.rect_filled(b, CornerRadius::ZERO, color);
        // rooftop: water tank or antenna
        if h(i, seed + 2) > 0.6 {
            let ax = b.left() + w * (0.2 + h(i, seed + 3) * 0.6);
            p.line_segment([Pos2::new(ax, b.top()), Pos2::new(ax, b.top() - 10.0 - h(i, seed + 4) * 16.0)], Stroke::new(1.5, color));
            // the red aircraft light
            let blink = ((t * 1.3 + h(i, seed + 5) * 6.0).sin() > 0.6) as u8;
            if blink == 1 {
                p.circle_filled(Pos2::new(ax, b.top() - 10.0 - h(i, seed + 4) * 16.0), 1.6, rgba(0xFF, 0x30, 0x20, 220));
            }
        } else if h(i, seed + 2) > 0.35 {
            p.rect_filled(Rect::from_min_size(Pos2::new(b.left() + 4.0, b.top() - 7.0), Vec2::new(10.0, 7.0)), CornerRadius::ZERO, color);
        }
        if windows {
            let cols = ((w - 8.0) / 7.0) as u32;
            let rows = ((bh - 10.0) / 9.0) as u32;
            for cy in 0..rows {
                for cx in 0..cols {
                    let k = i * 977 + cy * 31 + cx;
                    let v = h(k, seed + 7);
                    if v < 0.78 {
                        continue; // dark window (most of the city is dead)
                    }
                    // a few flicker like a failing tube
                    let on = if v > 0.97 { (t * 9.0 + k as f32).sin() > -0.2 && (t * 23.0 + k as f32).sin() > -0.7 } else { true };
                    if !on {
                        continue;
                    }
                    let col = if h(k, seed + 8) > 0.8 { rgba(0xF0, 0xE8, 0xE0, 120) } else { rgba(0xFF, 0x70, 0x58, 110) };
                    let wx = b.left() + 5.0 + cx as f32 * 7.0;
                    let wy = b.top() + 7.0 + cy as f32 * 9.0;
                    p.rect_filled(Rect::from_min_size(Pos2::new(wx, wy), Vec2::new(3.5, 4.5)), CornerRadius::ZERO, col);
                }
            }
        }
        x += w;
        i += 1;
    }
}

/// One shambling figure: head, hunched torso, arms reaching forward, dragging legs.
/// `dir` = -1 walks left, `s` its scale, `ph` its gait phase.
fn zombie(p: &egui::Painter, foot: Pos2, s: f32, dir: f32, ph: f32, col: Color32) {
    zombie_shape(p, foot, s, dir, ph, rgba(0xE0, 0x40, 0x30, 60), 1.6);
    zombie_shape(p, foot, s, dir, ph, col, 0.0);
}

fn zombie_shape(p: &egui::Painter, foot: Pos2, s: f32, dir: f32, ph: f32, col: Color32, rim: f32) {
    let sway = (ph * 0.5).sin() * 2.0 * s;
    let hip = Pos2::new(foot.x + sway * 0.3, foot.y - 20.0 * s);
    let neck = Pos2::new(hip.x + dir * 6.0 * s + sway, hip.y - 17.0 * s);
    let head = Pos2::new(neck.x + dir * 3.5 * s, neck.y - 3.5 * s + (ph * 0.5).sin() * 0.8 * s);
    let st = |w: f32| Stroke::new(w * s + rim, col);
    // legs: one steps, one drags
    let step = ph.sin();
    p.line_segment([hip, Pos2::new(foot.x + dir * step * 6.0 * s, foot.y)], st(3.2));
    p.line_segment([hip, Pos2::new(foot.x - dir * (2.0 + step * 2.0) * s, foot.y)], st(3.2));
    // torso and head (tilted, one shoulder low)
    p.line_segment([hip, neck], st(5.5));
    p.circle_filled(head, 3.6 * s + rim * 0.5, col);
    // arms reaching ahead, bobbing out of step
    let reach = |o: f32, lift: f32| {
        let sh = Pos2::new(neck.x, neck.y + 2.0 * s + o);
        let hand = Pos2::new(sh.x + dir * 13.0 * s, sh.y + lift * s + (ph + o).cos() * 1.5 * s);
        p.line_segment([sh, hand], st(2.4));
    };
    reach(0.0, -1.0);
    reach(2.5, 2.5);
}

/// A part of a weapon: the rectangle (x, y)-(x+w, y+h) in the weapon's own frame (x along the
/// barrel, y down), rotated by `ang` around `o` and scaled by `s`. `taper` narrows the far end.
fn part(p: &egui::Painter, o: Pos2, ang: f32, s: f32, x: f32, y: f32, w: f32, hh: f32, taper: f32, col: Color32) {
    let (sn, cs) = ang.sin_cos();
    let tr = |lx: f32, ly: f32| Pos2::new(o.x + (lx * cs - ly * sn) * s, o.y + (lx * sn + ly * cs) * s);
    let mut m = egui::Mesh::default();
    m.colored_vertex(tr(x, y), col);
    m.colored_vertex(tr(x + w, y + taper), col);
    m.colored_vertex(tr(x + w, y + hh - taper), col);
    m.colored_vertex(tr(x, y + hh), col);
    m.add_triangle(0, 1, 2);
    m.add_triangle(0, 2, 3);
    p.add(Shape::mesh(m));
}

/// A line in a weapon's frame (edges, rails, bipod legs).
fn wline(p: &egui::Painter, o: Pos2, ang: f32, s: f32, a: (f32, f32), b: (f32, f32), w: f32, col: Color32) {
    let (sn, cs) = ang.sin_cos();
    let tr = |lx: f32, ly: f32| Pos2::new(o.x + (lx * cs - ly * sn) * s, o.y + (lx * sn + ly * cs) * s);
    p.line_segment([tr(a.0, a.1), tr(b.0, b.1)], Stroke::new(w * s, col));
}

fn wpos(o: Pos2, ang: f32, s: f32, x: f32, y: f32) -> Pos2 {
    let (sn, cs) = ang.sin_cos();
    Pos2::new(o.x + (x * cs - y * sn) * s, o.y + (x * sn + y * cs) * s)
}

const STEEL: Color32 = Color32::from_rgb(0x0A, 0x08, 0x08);
const STEEL_HI: Color32 = Color32::from_rgb(0x7A, 0x6C, 0x6A);

/// A scoped sniper rifle on a bipod; returns the muzzle.
fn sniper(p: &egui::Painter, o: Pos2, ang: f32, s: f32) -> Pos2 {
    part(p, o, ang, s, 0.0, -6.0, 70.0, 22.0, 3.0, STEEL); // stock
    part(p, o, ang, s, 62.0, -4.0, 90.0, 15.0, 0.0, STEEL); // receiver
    part(p, o, ang, s, 80.0, 10.0, 10.0, 22.0, -2.0, STEEL); // grip
    part(p, o, ang, s, 112.0, 10.0, 14.0, 26.0, 0.0, STEEL); // magazine
    part(p, o, ang, s, 150.0, 0.0, 170.0, 6.0, 1.0, STEEL); // barrel
    part(p, o, ang, s, 312.0, -1.5, 18.0, 9.0, 0.0, STEEL); // muzzle brake
    part(p, o, ang, s, 92.0, -20.0, 70.0, 11.0, 0.0, STEEL); // scope
    part(p, o, ang, s, 82.0, -22.0, 12.0, 15.0, 0.0, STEEL); // eyepiece
    part(p, o, ang, s, 158.0, -23.0, 16.0, 17.0, 0.0, STEEL); // objective
    wline(p, o, ang, s, (100.0, -9.0), (100.0, -4.0), 3.0, STEEL);
    wline(p, o, ang, s, (150.0, -9.0), (150.0, -4.0), 3.0, STEEL);
    wline(p, o, ang, s, (250.0, 6.0), (236.0, 46.0), 2.5, STEEL); // bipod
    wline(p, o, ang, s, (250.0, 6.0), (262.0, 46.0), 2.5, STEEL);
    // the steel catching the neon
    wline(p, o, ang, s, (4.0, -5.0), (150.0, -3.5), 1.0, STEEL_HI);
    wline(p, o, ang, s, (152.0, 0.5), (320.0, 0.8), 0.8, STEEL_HI);
    wline(p, o, ang, s, (94.0, -19.5), (160.0, -19.5), 1.0, STEEL_HI);
    p.circle_filled(wpos(o, ang, s, 174.0, -14.5), 3.2 * s, rgba(0xFF, 0x40, 0x30, 120)); // lens glint
    wpos(o, ang, s, 330.0, 3.0)
}

/// A six-barrel rotary gun; `spin` turns the barrels. Returns the muzzle.
fn gatling(p: &egui::Painter, o: Pos2, ang: f32, s: f32, spin: f32) -> Pos2 {
    part(p, o, ang, s, 0.0, -24.0, 78.0, 48.0, 4.0, STEEL); // housing
    part(p, o, ang, s, -26.0, -10.0, 28.0, 20.0, 0.0, STEEL); // motor
    part(p, o, ang, s, 18.0, 22.0, 34.0, 26.0, 0.0, STEEL); // ammo box
    wline(p, o, ang, s, (20.0, -24.0), (44.0, -40.0), 4.0, STEEL); // carry handle
    wline(p, o, ang, s, (44.0, -40.0), (66.0, -24.0), 4.0, STEEL);
    part(p, o, ang, s, 76.0, -16.0, 10.0, 32.0, 0.0, STEEL); // barrel clamp
    part(p, o, ang, s, 150.0, -14.0, 9.0, 28.0, 0.0, STEEL);
    for k in 0..6 {
        let y = (spin + k as f32 * std::f32::consts::TAU / 6.0).sin() * 10.0;
        part(p, o, ang, s, 78.0, y - 2.5, 140.0, 5.0, 0.0, STEEL);
        wline(p, o, ang, s, (80.0, y - 2.0), (216.0, y - 2.0), 0.7, STEEL_HI);
    }
    wline(p, o, ang, s, (-24.0, -23.0), (76.0, -23.0), 1.0, STEEL_HI);
    // the belt hanging out of the box: brass rounds
    for k in 0..7 {
        let q = wpos(o, ang, s, 30.0 - k as f32 * 6.0, 48.0 + k as f32 * 5.5);
        p.circle_filled(q, 2.6 * s, Color32::from_rgb(0x9A, 0x78, 0x30));
    }
    wpos(o, ang, s, 222.0, 0.0)
}

/// A semi-automatic pistol; returns the muzzle.
fn pistol(p: &egui::Painter, o: Pos2, ang: f32, s: f32) -> Pos2 {
    part(p, o, ang, s, 0.0, -14.0, 66.0, 14.0, 0.0, STEEL); // slide
    part(p, o, ang, s, 4.0, 0.0, 52.0, 7.0, 0.0, STEEL); // frame
    part(p, o, ang, s, 2.0, 4.0, 18.0, 34.0, -3.0, STEEL); // grip
    wline(p, o, ang, s, (24.0, 6.0), (36.0, 14.0), 2.0, STEEL); // trigger guard
    wline(p, o, ang, s, (36.0, 14.0), (40.0, 6.0), 2.0, STEEL);
    for k in 0..5 {
        wline(p, o, ang, s, (6.0 + k as f32 * 3.0, -13.0), (6.0 + k as f32 * 3.0, -3.0), 0.8, STEEL_HI); // slide serrations
    }
    wline(p, o, ang, s, (0.0, -13.5), (66.0, -13.5), 0.8, STEEL_HI);
    wpos(o, ang, s, 66.0, -7.0)
}

/// A muzzle flash: a star of hot spikes, `k` (0..1) its age.
fn flash(p: &egui::Painter, at: Pos2, ang: f32, size: f32, k: f32) {
    let a = ((1.0 - k) * 255.0) as u8;
    glow(p, at, size * 0.3, size * 0.05, (0xFF, 0x90, 0x30), 3.0 * (1.0 - k));
    for (da, len) in [(0.0, 1.0), (0.5, 0.55), (-0.5, 0.55), (0.25, 0.75), (-0.25, 0.75)] {
        let d = Vec2::angled(ang + da);
        let n = Vec2::new(-d.y, d.x) * size * 0.09;
        let tip = at + d * size * len * (0.6 + 0.4 * (1.0 - k));
        let mut m = egui::Mesh::default();
        m.colored_vertex(at + n, rgba(0xFF, 0xD0, 0x70, a));
        m.colored_vertex(at - n, rgba(0xFF, 0xD0, 0x70, a));
        m.colored_vertex(tip, rgba(0xFF, 0x60, 0x20, 0));
        m.add_triangle(0, 1, 2);
        p.add(Shape::mesh(m));
    }
    p.circle_filled(at, size * 0.12, rgba(0xFF, 0xF0, 0xC0, a));
}

/// A bullet hole in the glass: dark core, a pale ring and radial cracks.
fn bullet_hole(p: &egui::Painter, c: Pos2, s: f32, seed: u32) {
    for i in 0..7u32 {
        let a = h(i, seed) * std::f32::consts::TAU;
        let len = (14.0 + h(i, seed + 1) * 26.0) * s;
        let mid = c + Vec2::angled(a) * len * 0.5 + Vec2::angled(a + 1.4) * 3.0 * s;
        p.line_segment([c, mid], Stroke::new(0.8, rgba(0xE8, 0xE0, 0xD8, 60)));
        p.line_segment([mid, c + Vec2::angled(a) * len], Stroke::new(0.6, rgba(0xE8, 0xE0, 0xD8, 40)));
    }
    p.circle_stroke(c, 5.5 * s, Stroke::new(1.2, rgba(0xE8, 0xE0, 0xD8, 70)));
    p.circle_filled(c, 3.2 * s, rgba(0x02, 0x02, 0x02, 230));
}

/// A blood splatter: a blot, satellite drops and a few runs downward.
fn splatter(p: &egui::Painter, c: Pos2, s: f32, seed: u32, col: Color32) {
    p.circle_filled(c, 14.0 * s, col);
    for i in 0..16u32 {
        let a = h(i, seed) * std::f32::consts::TAU;
        let d = (14.0 + h(i, seed + 1) * 40.0) * s;
        let rr = (1.0 + h(i, seed + 2) * 5.0) * s * (1.0 - d / (60.0 * s)).max(0.25);
        p.circle_filled(c + Vec2::angled(a) * d, rr, col);
        if i < 6 {
            p.line_segment([c, c + Vec2::angled(a) * d * 0.8], Stroke::new(rr * 1.2, col));
        }
    }
    for i in 0..3u32 {
        let x = c.x + (h(i, seed + 3) - 0.5) * 20.0 * s;
        let len = (20.0 + h(i, seed + 4) * 40.0) * s;
        p.line_segment([Pos2::new(x, c.y), Pos2::new(x, c.y + len)], Stroke::new(2.5 * s, col));
        p.circle_filled(Pos2::new(x, c.y + len), 2.4 * s, col);
    }
}

/// The right-hand panel's backdrop, after the cover: Kamurocho at night washed in red, neon signs,
/// a few of the infected far down the street, and the guns -- a sniper rifle, a rotary gun firing
/// tracers, a pistol raised -- bullet holes, blood, brass casings falling.
pub fn hero_backdrop(ui: &Ui, r: Rect, t: f64) {
    let p = ui.painter_at(r);
    let tf = t as f32;
    vgradient(&p, r, Color32::from_rgb(0x52, 0x08, 0x06), Color32::from_rgb(0x08, 0x02, 0x02));
    glow(&p, Pos2::new(r.left() + r.width() * 0.55, r.top() + r.height() * 0.22), 90.0, 6.0, (0xF0, 0x30, 0x18), 4.0);
    // the searchlight
    let src = Pos2::new(r.left() + r.width() * 0.85 + (tf * 0.21).sin() * 30.0, r.top() - 10.0);
    let ang = (tf * 0.33).sin() * 0.45 - 0.2;
    let len = r.height() * 0.45;
    let dir = Vec2::new(ang.sin(), ang.cos());
    let side = Vec2::new(dir.y, -dir.x);
    let mut beam = egui::Mesh::default();
    beam.colored_vertex(src, rgba(0xFF, 0xE0, 0xD8, 30));
    beam.colored_vertex(src + dir * len + side * 60.0, rgba(0xFF, 0xE0, 0xD8, 0));
    beam.colored_vertex(src + dir * len - side * 60.0, rgba(0xFF, 0xE0, 0xD8, 0));
    beam.add_triangle(0, 1, 2);
    p.add(Shape::mesh(beam));
    // the city, red-black, its signs lit
    skyline(&p, r, 0.30, 170.0, 101, Color32::from_rgb(0x3E, 0x0B, 0x08), false, tf);
    for (i, (fx, fy, txt)) in [(0.30, 0.03, ["神", "室", "町"]), (0.08, 0.05, ["危", "険", "区"]), (0.92, 0.20, ["封", "鎖", "域"])].iter().enumerate() {
        let nx = r.left() + r.width() * fx;
        let ny = r.top() + r.height() * fy;
        let on = (tf * (11.0 + i as f32 * 3.0)).sin() > -0.9 && (tf * (2.3 + i as f32)).sin() > -0.97;
        p.rect_filled(Rect::from_min_size(Pos2::new(nx - 14.0, ny - 4.0), Vec2::new(28.0, 96.0)), CornerRadius::same(2), Color32::from_rgb(0x10, 0x04, 0x04));
        p.rect_stroke(Rect::from_min_size(Pos2::new(nx - 14.0, ny - 4.0), Vec2::new(28.0, 96.0)), CornerRadius::same(2), Stroke::new(1.0, if on { rgba(0xFF, 0x50, 0x50, 160) } else { rgba(0x60, 0x18, 0x18, 160) }), StrokeKind::Inside);
        for (k, ch) in txt.iter().enumerate() {
            let pos = Pos2::new(nx, ny + 12.0 + k as f32 * 30.0);
            if on {
                glow(&p, pos, 8.0, 0.5, (0xFF, 0x30, 0x30), 3.0);
            }
            p.text(pos, Align2::CENTER_CENTER, *ch, title(24.0), if on { Color32::from_rgb(0xFF, 0x8A, 0x80) } else { rgba(0x70, 0x20, 0x20, 220) });
        }
    }
    skyline(&p, r, 0.36, 110.0, 211, Color32::from_rgb(0x12, 0x03, 0x03), true, tf);
    // the street, and a few of the infected far down it
    let street = r.top() + r.height() * 0.36;
    p.rect_filled(Rect::from_min_max(Pos2::new(r.left(), street), r.right_bottom()), CornerRadius::ZERO, Color32::from_rgb(0x0A, 0x02, 0x02));
    for i in 0..3u32 {
        let span = r.width() + 80.0;
        let off = (tf * (4.0 + h(i, 32) * 4.0) + h(i, 34) * span) % span;
        let x = r.right() + 40.0 - off;
        zombie(&p, Pos2::new(x, street + 6.0 + h(i, 35) * 14.0), 0.7 + h(i, 31) * 0.3, -1.0, tf * 1.7 + i as f32, Color32::from_rgb(0x04, 0x01, 0x01));
    }
    // the guns
    let sway = (tf * 0.6).sin() * 0.015;
    let w = r.width();
    let m_sniper = sniper(&p, Pos2::new(r.left() + w * 0.04, r.top() + r.height() * 0.385), -0.13 + sway, w / 440.0);
    let spin = tf * 14.0;
    let g_ang = -0.40 + (tf * 0.8).sin() * 0.03;
    let m_gat = gatling(&p, Pos2::new(r.left() + w * 0.42, r.top() + r.height() * 0.25), g_ang, w / 400.0, spin);
    let m_pis = pistol(&p, Pos2::new(r.left() + w * 0.10, r.top() + r.height() * 0.33), -1.05 + sway * 2.0, w / 300.0);
    // the rotary gun fires in bursts: flashes and tracers
    let burst = (tf * 0.5).fract() < 0.45;
    if burst {
        let k = (tf * 18.0).fract();
        flash(&p, m_gat, g_ang, 44.0, k);
        for i in 0..4u32 {
            let d = ((tf * 3.0 + i as f32 * 0.25).fract()) * 420.0;
            let a = Vec2::angled(g_ang + (h(i, (tf * 3.0) as u32) - 0.5) * 0.06);
            let s0 = m_gat + a * d;
            p.line_segment([s0, s0 + a * 26.0], Stroke::new(1.6, rgba(0xFF, 0xC8, 0x70, 200)));
        }
    }
    // the sniper and the pistol fire now and then
    let shot = (tf * 0.27).fract();
    if shot < 0.06 {
        flash(&p, m_sniper, -0.13 + sway, 34.0, shot / 0.06);
    }
    let shot2 = (tf * 0.41 + 0.5).fract();
    if shot2 < 0.05 {
        flash(&p, m_pis, -1.05 + sway * 2.0, 26.0, shot2 / 0.05);
    }
    // bullet holes in the glass
    for (i, (fx, fy, s)) in [(0.78, 0.07, 1.0), (0.62, 0.48, 0.8), (0.18, 0.66, 1.1), (0.90, 0.56, 0.7)].iter().enumerate() {
        bullet_hole(&p, Pos2::new(r.left() + r.width() * fx, r.top() + r.height() * fy), *s, 60 + i as u32 * 5);
    }
    // shade under the title block so the text reads over the art
    vgradient(
        &p,
        Rect::from_min_max(Pos2::new(r.left(), r.top() + r.height() * 0.42), r.right_bottom()),
        Color32::TRANSPARENT,
        rgba(0x06, 0x02, 0x02, 235),
    );
    // blood on the lower left, behind the buttons
    splatter(&p, Pos2::new(r.left() + r.width() * 0.16, r.bottom() - 130.0), 1.3, 81, rgba(0x8C, 0x0A, 0x08, 200));
    splatter(&p, Pos2::new(r.left() + r.width() * 0.05, r.bottom() - 40.0), 0.8, 87, rgba(0x70, 0x08, 0x06, 180));
    // brass casings falling, spinning
    for i in 0..22u32 {
        let life = r.height() + 40.0;
        let speed = 70.0 + h(i, 11) * 90.0;
        let y = r.top() - 20.0 + (tf * speed + h(i, 13) * life) % life;
        let x = r.left() + h(i, 12) * r.width() + (tf * 0.7 + i as f32).sin() * 8.0;
        let a = tf * (3.0 + h(i, 14) * 6.0) + i as f32;
        let d = Vec2::angled(a) * 4.5;
        let n = Vec2::angled(a + std::f32::consts::FRAC_PI_2) * 1.6;
        let c = Pos2::new(x, y);
        let lit = 0.6 + 0.4 * (a * 2.0).cos().abs();
        let col = rgba((0xD8 as f32 * lit) as u8, (0xA8 as f32 * lit) as u8, (0x48 as f32 * lit) as u8, 210);
        let mut m = egui::Mesh::default();
        m.colored_vertex(c - d - n, col);
        m.colored_vertex(c + d - n, col);
        m.colored_vertex(c + d + n, col);
        m.colored_vertex(c - d + n, col);
        m.add_triangle(0, 1, 2);
        m.add_triangle(0, 2, 3);
        p.add(Shape::mesh(m));
    }
    // a scope's crosshair drifting over the street
    let cx = r.left() + r.width() * (0.5 + (tf * 0.17).sin() * 0.3);
    let cy = r.top() + r.height() * (0.33 + (tf * 0.23).cos() * 0.04);
    let red = rgba(0xFF, 0x40, 0x30, 110);
    p.circle_stroke(Pos2::new(cx, cy), 22.0, Stroke::new(1.2, red));
    for (dx, dy) in [(1.0, 0.0), (-1.0, 0.0), (0.0, 1.0), (0.0, -1.0)] {
        p.line_segment([Pos2::new(cx + dx * 8.0, cy + dy * 8.0), Pos2::new(cx + dx * 30.0, cy + dy * 30.0)], Stroke::new(1.0, red));
    }
    p.circle_filled(Pos2::new(cx, cy), 1.6, rgba(0xFF, 0x30, 0x20, 200));
}

/// The Play button: blood red, a toxic edge, drips under it, a glow on hover.
pub fn play_button(ui: &mut Ui, label: &str, enabled: bool) -> Response {
    let size = Vec2::new(250.0, 66.0);
    let (r, resp) = ui.allocate_exact_size(size, if enabled { Sense::click() } else { Sense::hover() });
    let p = ui.painter();
    let hot = enabled && resp.hovered();
    if hot {
        for k in 1..=6 {
            p.rect_filled(r.expand(k as f32 * 2.5), CornerRadius::same(4 + k as u8), rgba(0xE0, 0x20, 0x18, 16));
        }
    }
    let (top, bottom) = if !enabled {
        (Color32::from_rgb(0x34, 0x22, 0x22), Color32::from_rgb(0x22, 0x18, 0x18))
    } else if hot {
        (Color32::from_rgb(0xC8, 0x1E, 0x18), Color32::from_rgb(0x70, 0x08, 0x08))
    } else {
        (Color32::from_rgb(0xA4, 0x14, 0x12), Color32::from_rgb(0x5C, 0x06, 0x06))
    };
    vgradient(p, r, top, bottom);
    if enabled {
        // blood running off the bottom edge
        let t = ui.input(|i| i.time) as f32;
        for i in 0..7u32 {
            let x = r.left() + 14.0 + h(i, 91) * (r.width() - 28.0);
            let len = 4.0 + h(i, 92) * 12.0 + ((t * 0.5 + i as f32).sin() * 0.5 + 0.5) * 4.0;
            let w = 2.0 + h(i, 93) * 2.5;
            p.rect_filled(Rect::from_min_size(Pos2::new(x - w / 2.0, r.bottom() - 1.0), Vec2::new(w, len)), CornerRadius::same(1), bottom);
            p.circle_filled(Pos2::new(x, r.bottom() + len), w * 0.75, bottom);
        }
    }
    p.rect_stroke(r, CornerRadius::same(3), Stroke::new(1.5, if enabled { GOLD } else { GOLD_DIM }), StrokeKind::Inside);
    p.text(r.center(), Align2::CENTER_CENTER, label, title(28.0), if enabled { Color32::WHITE } else { MUTED });
    resp.on_hover_cursor(if enabled { egui::CursorIcon::PointingHand } else { egui::CursorIcon::NotAllowed })
}

/// A section heading: a gold diamond, the name in mincho, a hairline to the right.
pub fn section(ui: &mut Ui, name: &str) {
    ui.add_space(16.0);
    let (r, _) = ui.allocate_exact_size(Vec2::new(ui.available_width(), 26.0), Sense::hover());
    let p = ui.painter();
    let c = Pos2::new(r.left() + 6.0, r.center().y);
    p.add(PathShape::convex_polygon(
        vec![c + Vec2::new(0.0, -5.0), c + Vec2::new(5.0, 0.0), c + Vec2::new(0.0, 5.0), c + Vec2::new(-5.0, 0.0)],
        GOLD,
        Stroke::NONE,
    ));
    let g = p.text(Pos2::new(r.left() + 20.0, r.center().y), Align2::LEFT_CENTER, name, title(19.0), CRIMSON_HI);
    p.line_segment(
        [Pos2::new(g.right() + 12.0, r.center().y), Pos2::new(r.right(), r.center().y)],
        Stroke::new(1.0, LINE),
    );
    ui.add_space(4.0);
}

/// A card: a slightly lighter panel with a fine warm edge.
pub fn card<R>(ui: &mut Ui, add: impl FnOnce(&mut Ui) -> R) -> R {
    egui::Frame::new()
        .fill(CARD)
        .stroke(Stroke::new(1.0, LINE))
        .corner_radius(CornerRadius::same(6))
        .inner_margin(egui::Margin::symmetric(18, 14))
        .show(ui, |ui| {
            ui.set_width(ui.available_width());
            add(ui)
        })
        .inner
}

/// A tab of the bottom bar; the active one is gold with a crimson bar under it.
pub fn tab(ui: &mut Ui, name: &str, active: bool) -> Response {
    let font = title(17.0);
    let galley = ui.painter().layout_no_wrap(name.to_uppercase(), font.clone(), TEXT);
    let size = galley.size() + Vec2::new(24.0, 18.0);
    let (r, resp) = ui.allocate_exact_size(size, Sense::click());
    let col = if active {
        GOLD
    } else if resp.hovered() {
        TEXT
    } else {
        MUTED
    };
    ui.painter().text(r.center() - Vec2::new(0.0, 2.0), Align2::CENTER_CENTER, name.to_uppercase(), font, col);
    if active {
        ui.painter().line_segment(
            [Pos2::new(r.left() + 8.0, r.bottom() - 1.5), Pos2::new(r.right() - 8.0, r.bottom() - 1.5)],
            Stroke::new(3.0, CRIMSON_HI),
        );
    }
    resp.on_hover_cursor(egui::CursorIcon::PointingHand)
}
