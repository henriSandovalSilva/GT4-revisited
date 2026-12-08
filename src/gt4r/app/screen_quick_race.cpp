// Quick race: any event of the game with any car, nothing to unlock, nothing written to the saved game. Gran Turismo mode's events
// (each race of its event lists, championships' races one at a time), the license tests (the test itself, or a free run on its
// course), the missions and Arcade's single race on any course, each with the player's choice of car and color (car_picker.h).
//
// Custom / Time Trial VR pages (Page::Custom, Page::Courses, Page::Cars) use the AAA V4 full-stage Track | Car selector
// (gt4r::ui_v4 + gt4r::ShowroomStage + gt4r::read_car_specs). Classic GT4 event lists (Page::Top, Page::List, Page::Setup),
// TextKeyboard, 1-click "Time Trial VR · Mods AC" and GT4R_QUICKRACE scripting are preserved intact.
//
// The last choices are kept in config.ini [quickrace] (`event`, `car`, `paint`, `mt`, `level`, `laps`, `run`).
//
// Scripted runs (tests, pictures):
//   GT4R_QUICKRACE="event=am_sunday_0001,car=ka_01,paint=1,mt=1,start"
// selects the event (a race's label; `arcade:<course>` Arcade's single race there; `license:<test>` a test, `mission:<label>`)
// and the car; `level=<n>` Arcade's difficulty (the slider's value), `laps=<n>` its laps, `run=free` a license test's free run;
// `page=setup` / `page=cars` opens that page; `start` starts the race at once.
// A custom race: `page=custom` (or `race=<saved name>`) with `course=<label>`, `car`, `paint`, `mt`, `laps=<n>`, `place=<n>` (1
// pole), `grid=<car>:<paint>/...` (the opponents), `fill=<level>` (drawn as Arcade draws them), `save=<name>`, `tab=track|car`, `start`.

#include "gt4r/app/app.h"
#include "gt4r/app/car_picker.h"
#include "gt4r/app/car_specs_helper.h"
#include "gt4r/app/mod_car_pictures.h"
#include "gt4r/app/page.h"
#include "gt4r/app/showroom_stage.h"
#include "gt4r/app/ui/ui_tokens.h"
#include "gt4r/app/ui_lang.h"

#include "app/text_keyboard.h"
#include "base/file.h"
#include "base/log.h"
#include "formats/gs_memory.h"
#include "formats/tex1.h"
#include "gt4r/formats/course/ai_line.h"
#include "gt4r/formats/db/mod_cars.h"
#include "gt4r/formats/db/mod_courses.h"
#include "gt4r/formats/db/race_events.h"
#include "gt4r/formats/db/race_labels.h"
#include "gt4r/menu/game.h"
#include "gt4r/menu/project.h"
#include "gt4r/menu/race_natives.h"
#include "gt4r/menu/runtime.h"
#include "gt4r/menu/save_editor.h"
#include "gt4r/race/drive_camera.h"
#include "gt4r/script/vm.h"
#include "xr/xr_loft_rooms.h"

#include <SDL3/SDL_render.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace gt4r {

namespace {

using gt3r::UiRect;
using script::Value;

enum class Kind { Event, License, Mission, Arcade };

struct QuickEvent {
    std::string id;       // [quickrace] event: the race's label, or "arcade:<course>"
    std::string race;     // the RACE label as the menus give it ("am_sunday_0001", "l0b0001"; Arcade: none)
    std::string name;     // as listed
    std::string course;   // its course's label (crs/<course>)
    std::string course_name;
    Kind kind = Kind::Event;
    int laps = 0, grid = 0; // the event row's (0: none)
};

struct Category {
    std::string title, group; // group: the heading it is listed under
    std::vector<size_t> events;
};

constexpr const char* kSection = "quickrace";
constexpr const char* kCustomSection = "quickrace_custom";
constexpr const char* kSavedSection = "quickrace_race";
constexpr int kMaxLaps = 99;
constexpr int kCarouselWin = 5;
constexpr int kPaintWindow = 8;
constexpr double kCourseSettleSec = 0.35;

// A script function called with these values.
Value call(script::Vm& vm, const Value& fn, std::vector<Value> args) { return vm.call(fn, args); }
Value call(script::Vm& vm, const std::string& path, std::vector<Value> args) { return vm.call(vm.lookup(path), args); }

menu::RuntimeConfig menus_config(App& app) {
    menu::RuntimeConfig config;
    gt3r::Vfs* vfs = app.vfs();
    config.list = [vfs](const std::string& folder) { return vfs->list_dir(folder); };
    if (Disc* disc = app.disc()) {
        config.program_image = [disc] { return disc->program_image(); };
        config.region = disc->info().region, config.product = disc->info().product;
    }
    const bool prologue = app.db() && app.db()->prologue();
    if (const std::vector<std::string> languages = menu::project_languages(config.list, prologue ? "prologue" : "boot"); !languages.empty()) {
        config.language = languages[0];
        if (Disc* disc = app.disc(); disc && std::find(languages.begin(), languages.end(), disc->info().language) != languages.end())
            config.language = disc->info().language;
    }
    return config; // (no data folder: no options file, no memory card; nothing is written)
}

std::string config_get(App& app, const char* key, const std::string& fallback = {}) {
    const std::optional<std::string> v = app.config().get(kSection, key);
    return v ? *v : fallback;
}
int config_int(App& app, const char* key, int fallback) {
    const std::string v = config_get(app, key);
    return v.empty() ? fallback : std::atoi(v.c_str());
}

gt3r::xr::LoftTheme current_loft_theme(App& app) {
#if GT3R_XR
    if (gt3r::xr::Session* xr = app.xr()) return xr->settings().loft_theme;
#endif
    return gt3r::xr::parse_loft_theme(app.config().get("vr", "loft_theme").value_or("f1_garage"));
}

// Uppercases ASCII + Latin-1 UTF-8 lowercase letters (PT-BR accents like á, ã, ç, é, ê, í, ó, ô, õ, ú).
std::string upper_utf8(std::string_view s) {
    std::string out;
    out.reserve(s.size());
    for (size_t i = 0; i < s.size(); ++i) {
        const u8 b = u8(s[i]);
        if (b >= 'a' && b <= 'z') {
            out.push_back(char(b - ('a' - 'A')));
        } else if (b == 0xC3u && i + 1 < s.size()) {
            const u8 c = u8(s[i + 1]);
            out.push_back(char(b));
            out.push_back(char((c >= 0xA0u && c <= 0xBEu && c != 0xB7u) ? (c - 0x20u) : c));
            ++i;
        } else {
            out.push_back(char(b));
        }
    }
    return out;
}

std::string format_km(float km, bool pt) {
    char buf[32];
    std::snprintf(buf, sizeof(buf), "%.2f", double(km));
    std::string s(buf);
    if (pt) {
        for (char& ch : s)
            if (ch == '.') ch = ',';
    }
    return s + " km";
}

std::string format_int_grouped(int value, bool pt) {
    const std::string raw = std::to_string(std::max(0, value));
    if (raw.size() <= 3) return raw;
    std::string out;
    out.reserve(raw.size() + raw.size() / 3);
    const char sep = pt ? '.' : ',';
    const size_t rem = raw.size() % 3;
    for (size_t i = 0; i < raw.size(); ++i) {
        if (i > 0 && ((i - rem) % 3 == 0)) out.push_back(sep);
        out.push_back(raw[i]);
    }
    return out;
}

std::string localize_drivetrain(std::string_view code, bool pt) {
    if (code == "FR") return tr(pt, "Tração traseira (FR)", "Rear-wheel drive (FR)");
    if (code == "FF") return tr(pt, "Tração dianteira (FF)", "Front-wheel drive (FF)");
    if (code == "4WD") return tr(pt, "Tração integral (4WD)", "All-wheel drive (4WD)");
    if (code == "MR") return tr(pt, "Motor central (MR)", "Mid-engine (MR)");
    if (code == "RR") return tr(pt, "Motor traseiro (RR)", "Rear-engine (RR)");
    return std::string(code);
}

std::string localize_aspiration(std::string_view raw, bool pt) {
    std::string low;
    low.reserve(raw.size());
    for (char c : raw) low.push_back(char(std::tolower(static_cast<unsigned char>(c))));
    if (low == "na" || low == "n/a" || low == "naturally aspirated") return tr(pt, "Aspirado", "Naturally aspirated");
    if (low.find("twin") != std::string::npos || low.find("bi-turbo") != std::string::npos || low.find("biturbo") != std::string::npos)
        return tr(pt, "Biturbo", "Twin-turbo");
    if (low == "turbo" || low == "tb" || low.find("turbo") != std::string::npos) return "Turbo";
    if (low == "sc" || low.find("supercharg") != std::string::npos) return tr(pt, "Compressor", "Supercharged");
    if (low == "ev" || low.find("electr") != std::string::npos) return tr(pt, "Elétrico", "Electric");
    if (low.find("hybrid") != std::string::npos) return tr(pt, "Híbrido", "Hybrid");
    return std::string(raw);
}

std::string localize_paint_name(const std::string& raw, size_t total_paints, bool pt) {
    if (raw.rfind("Color ", 0) == 0 && raw.size() > 6) {
        bool all_digits = true;
        for (size_t i = 6; i < raw.size(); ++i) {
            if (!std::isdigit(static_cast<unsigned char>(raw[i]))) {
                all_digits = false;
                break;
            }
        }
        if (all_digits) {
            if (total_paints <= 1) return tr(pt, "Pintura padrão", "Default livery");
            return pt ? ("Cor " + raw.substr(6)) : raw;
        }
    }
    return raw;
}

const char* surface_name(u8 surface, bool pt) {
    switch (surface) {
    case 1: return tr(pt, "Molhado", "Wet");
    case 2: return tr(pt, "Terra", "Dirt");
    case 3: return tr(pt, "Neve", "Snow");
    default: return tr(pt, "Asfalto", "Asphalt");
    }
}

u8 clamp_u8(float v) { return u8(std::clamp(int(std::lround(v)), 0, 255)); }

struct HoverCursor {
    bool active = false;
    float x = -1000.0f;
    float y = -1000.0f;
    bool over(const UiRect& r) const { return active && r.contains(x, y); }
};

struct PolylineSpan {
    size_t start = 0;
    size_t seg_count = 0;
    bool closed = false;
    float thickness = 1.5f;
    Color color{};
};

// Soft radial atmospheric glow drawn in one SDL_RenderGeometry triangle fan (zero blur).
void draw_radial_glow(SDL_Renderer* r, float cx, float cy, float rx, float ry, Color center_c, Color edge_c) {
    if (!r || rx <= 1.0f || ry <= 1.0f || (center_c.a == 0 && edge_c.a == 0)) return;
    constexpr int kSegs = 28;
    const SDL_FColor fc0{center_c.r / 255.0f, center_c.g / 255.0f, center_c.b / 255.0f, center_c.a / 255.0f};
    const SDL_FColor fc1{edge_c.r / 255.0f, edge_c.g / 255.0f, edge_c.b / 255.0f, edge_c.a / 255.0f};

    std::array<SDL_Vertex, kSegs + 2> verts{};
    std::array<int, kSegs * 3> indices{};
    verts[0] = {{cx, cy}, fc0, {0.0f, 0.0f}};
    constexpr float kTwoPi = 6.28318530718f;
    for (int i = 0; i <= kSegs; ++i) {
        const float a = float(i) * kTwoPi / float(kSegs);
        verts[size_t(i + 1)] = {{cx + std::cos(a) * rx, cy + std::sin(a) * ry}, fc1, {0.0f, 0.0f}};
    }
    for (int i = 0; i < kSegs; ++i) {
        indices[size_t(i * 3 + 0)] = 0;
        indices[size_t(i * 3 + 1)] = i + 1;
        indices[size_t(i * 3 + 2)] = i + 2;
    }
    SDL_SetRenderDrawBlendMode(r, SDL_BLENDMODE_BLEND);
    SDL_RenderGeometry(r, nullptr, verts.data(), int(verts.size()), indices.data(), int(indices.size()));
}

// Thick vector polyline with bevel/round vertex joins drawn in one SDL_RenderGeometry call.
void draw_polyline_strip(SDL_Renderer* r, const std::vector<SDL_FPoint>& pts, const PolylineSpan& span) {
    if (!r || pts.size() < 2 || span.seg_count == 0 || span.thickness <= 0.0f || span.color.a == 0) return;
    const size_t n = pts.size();
    const float half = span.thickness * 0.5f;
    const SDL_FColor fc{span.color.r / 255.0f, span.color.g / 255.0f, span.color.b / 255.0f, span.color.a / 255.0f};

    std::vector<SDL_Vertex> verts;
    std::vector<int> indices;
    verts.reserve(span.seg_count * 10);
    indices.reserve(span.seg_count * 18);

    auto push_cap = [&](const SDL_FPoint& c) {
        constexpr int kSides = 6;
        constexpr float kStep = 6.28318530718f / float(kSides);
        const int center_idx = int(verts.size());
        verts.push_back({c, fc, {0.0f, 0.0f}});
        for (int k = 0; k < kSides; ++k) {
            const float a = float(k) * kStep;
            verts.push_back({{c.x + std::cos(a) * half, c.y + std::sin(a) * half}, fc, {0.0f, 0.0f}});
        }
        for (int k = 0; k < kSides; ++k) {
            indices.push_back(center_idx);
            indices.push_back(center_idx + 1 + k);
            indices.push_back(center_idx + 1 + ((k + 1) % kSides));
        }
    };

    for (size_t s = 0; s < span.seg_count; ++s) {
        const size_t i0 = (span.start + s) % n;
        const size_t i1 = (span.start + s + 1) % n;
        if (!span.closed && i1 <= i0) break;
        const SDL_FPoint p0 = pts[i0];
        const SDL_FPoint p1 = pts[i1];
        const float dx = p1.x - p0.x;
        const float dy = p1.y - p0.y;
        const float len = std::hypot(dx, dy);
        if (len < 1e-4f) continue;
        const float nx = -dy / len * half;
        const float ny = dx / len * half;

        const int base = int(verts.size());
        verts.push_back({{p0.x + nx, p0.y + ny}, fc, {0.0f, 0.0f}});
        verts.push_back({{p0.x - nx, p0.y - ny}, fc, {0.0f, 0.0f}});
        verts.push_back({{p1.x - nx, p1.y - ny}, fc, {0.0f, 0.0f}});
        verts.push_back({{p1.x + nx, p1.y + ny}, fc, {0.0f, 0.0f}});
        indices.push_back(base + 0);
        indices.push_back(base + 1);
        indices.push_back(base + 2);
        indices.push_back(base + 0);
        indices.push_back(base + 2);
        indices.push_back(base + 3);
        if (half >= 0.75f) push_cap(p0);
    }
    if (!span.closed && half >= 0.75f && span.start + span.seg_count < n) {
        push_cap(pts[span.start + span.seg_count]);
    }

    if (!indices.empty()) {
        SDL_SetRenderDrawBlendMode(r, SDL_BLENDMODE_BLEND);
        SDL_RenderGeometry(r, nullptr, verts.data(), int(verts.size()), indices.data(), int(indices.size()));
    }
}

struct TrackPreview {
    std::vector<SDL_FPoint> outline; // normalized to [0..aspect_w] x [0..aspect_h], aspect-preserved
    float aspect_w = 1.0f;
    float aspect_h = 1.0f;
    size_t sector1_end = 0;
    std::optional<float> length_km;
    std::vector<float> elevation; // normalized [0..1] along lap (empty if flat/unavailable)
    float elevation_delta_m = 0.0f;
    std::optional<bool> clockwise; // true = clockwise, false = counter-clockwise
    std::array<float, 3> sky_tint{0.20f, 0.30f, 0.46f};
    bool has_sky_tint = false;
    u8 surface = 0;
    int max_cars = 1;
    std::string mod_name;
    bool loaded = false;
};

struct OutlineStyle {
    float thickness = 1.2f;
    float opacity = 1.0f;
    bool hero = false;
    bool pt = true;
};

float point_to_rect_dist(const SDL_FPoint& p, const UiRect& r) {
    const float dx = std::max({r.x - p.x, 0.0f, p.x - r.right()});
    const float dy = std::max({r.y - p.y, 0.0f, p.y - r.bottom()});
    return std::hypot(dx, dy);
}

void draw_track_outline(Ui& ui, const UiRect& box, const TrackPreview& meta, const OutlineStyle& st) {
    SDL_Renderer* r = ui.renderer();
    if (!r || meta.outline.size() < 4 || box.w <= 4.0f || box.h <= 4.0f) return;
    const float pad_x = st.hero ? 16.0f : 2.0f;
    const float pad_y = st.hero ? 12.0f : 1.5f;
    const float avail_w = std::max(1.0f, box.w - pad_x * 2.0f);
    const float avail_h = std::max(1.0f, box.h - pad_y * 2.0f);
    const float aw = std::max(0.05f, meta.aspect_w);
    const float ah = std::max(0.05f, meta.aspect_h);
    const float scale = std::min(avail_w / aw, avail_h / ah);
    const float draw_w = aw * scale;
    const float draw_h = ah * scale;
    const float ox = box.x + (box.w - draw_w) * 0.5f;
    const float oy = box.y + (box.h - draw_h) * 0.5f;

    std::vector<SDL_FPoint> mapped;
    mapped.reserve(meta.outline.size());
    for (const SDL_FPoint& p : meta.outline) {
        mapped.push_back({ox + p.x * scale, oy + p.y * scale});
    }

    const size_t n = mapped.size();
    const size_t s1 = std::clamp<size_t>(meta.sector1_end, 1, n - 1);

    // Clean V4 vector ribbon: dark contrast halo only (never thick flat gray outline).
    if (st.hero) {
        draw_polyline_strip(r, mapped, {0, n, true, st.thickness * 2.55f, Color{5, 7, 11, 192}});
    }
    const u8 main_a = clamp_u8((st.hero ? 242.0f : 218.0f) * st.opacity);
    draw_polyline_strip(r, mapped, {0, n, true, st.thickness, Color{245, 247, 251, main_a}});

    Color s1_c = ui_v4::kGtRed;
    s1_c.a = clamp_u8(255.0f * st.opacity);
    draw_polyline_strip(r, mapped, {0, s1, false, st.thickness * (st.hero ? 1.28f : 1.26f), s1_c});

    if (st.hero && n >= 3) {
        const SDL_FPoint p_prev = mapped[n - 1];
        const SDL_FPoint p0 = mapped[0];
        const SDL_FPoint p1 = mapped[1];
        float dx = p1.x - p_prev.x;
        float dy = p1.y - p_prev.y;
        float len = std::hypot(dx, dy);
        if (len < 1e-4f) {
            dx = p1.x - p0.x;
            dy = p1.y - p0.y;
            len = std::hypot(dx, dy);
        }
        if (len > 1e-4f) {
            const float nx = -dy / len;
            const float ny = dx / len;
            const float gate_len = 5.5f;
            const std::vector<SDL_FPoint> gate{{p0.x - nx * gate_len, p0.y - ny * gate_len},
                                               {p0.x + nx * gate_len, p0.y + ny * gate_len}};
            draw_polyline_strip(r, gate, {0, 1, false, 2.2f, ui_v4::kGtRed});
            draw_polyline_strip(r, gate, {0, 1, false, 0.9f, ui_v4::kWhite});

            // Displaced START / FINISH plaque positioned automatically outside the track with zero collision.
            const char* sf_lbl = tr(st.pt, "LARGADA", "START / FINISH");
            const float tw = std::ceil(Ui::text_scaled_width(sf_lbl, TextScale::Meta));
            const float th = Ui::text_scaled_height(TextScale::Meta);
            const float tag_w = tw + 10.0f;
            const float tag_h = std::max(12.0f, th + 5.0f);

            const std::array<SDL_FPoint, 8> dirs{{
                {nx, ny}, {-nx, -ny},
                {0.7071f * (nx + dx / len), 0.7071f * (ny + dy / len)},
                {0.7071f * (-nx + dx / len), 0.7071f * (-ny + dy / len)},
                {0.7071f * (nx - dx / len), 0.7071f * (ny - dy / len)},
                {0.7071f * (-nx - dx / len), 0.7071f * (-ny - dy / len)},
                {1.0f, 0.0f}, {-1.0f, 0.0f},
            }};

            UiRect best_tag{p0.x + 14.0f, p0.y - tag_h * 0.5f, tag_w, tag_h};
            float best_score = -1e9f;
            for (const SDL_FPoint& d : dirs) {
                for (float dist : {22.0f, 32.0f}) {
                    const float cx = p0.x + d.x * (dist + tag_w * 0.35f);
                    const float cy = p0.y + d.y * (dist + tag_h * 0.35f);
                    const UiRect cand{std::floor(cx - tag_w * 0.5f), std::floor(cy - tag_h * 0.5f), tag_w, tag_h};
                    float min_d = 1e9f;
                    for (const SDL_FPoint& mp : mapped) {
                        min_d = std::min(min_d, point_to_rect_dist(mp, cand));
                    }
                    float penalty = 0.0f;
                    if (cand.x < box.x + 2.0f) penalty += (box.x + 2.0f - cand.x) * 4.0f;
                    if (cand.right() > box.right() - 2.0f) penalty += (cand.right() - (box.right() - 2.0f)) * 4.0f;
                    if (cand.y < box.y + 2.0f) penalty += (box.y + 2.0f - cand.y) * 4.0f;
                    if (cand.bottom() > box.bottom() - 2.0f) penalty += (cand.bottom() - (box.bottom() - 2.0f)) * 4.0f;
                    const float score = min_d - penalty - dist * 0.08f;
                    if (score > best_score) {
                        best_score = score;
                        best_tag = cand;
                    }
                }
            }

            const float anchor_x = std::clamp(p0.x, best_tag.x, best_tag.right());
            const float anchor_y = std::clamp(p0.y, best_tag.y, best_tag.bottom());
            const std::vector<SDL_FPoint> leader{p0, {anchor_x, anchor_y}};
            draw_polyline_strip(r, leader, {0, 1, false, 0.9f, Color{245, 247, 251, 145}});

            ui.fill_round(best_tag.x, best_tag.y, best_tag.w, best_tag.h, ui_v4::kRadius, Color{6, 9, 15, 232});
            ui.frame_round(best_tag.x, best_tag.y, best_tag.w, best_tag.h, ui_v4::kRadius, 1.0f, ui_v4::kHair2);
            ui.text_scaled_center_in(best_tag.x, best_tag.w, std::floor(best_tag.y + (best_tag.h - th) * 0.5f),
                                     sf_lbl, TextScale::Meta, ui_v4::kInk1);
        }
    }
}

void draw_elevation_panel(Ui& ui, const UiRect& panel, const TrackPreview& meta, bool pt) {
    SDL_Renderer* r = ui.renderer();
    if (!r || meta.elevation.size() < 4 || panel.w < 40.0f || panel.h < 22.0f) return;

    ui.fill_round(panel.x, panel.y, panel.w, panel.h, ui_v4::kRadius, Color{7, 10, 16, 224});
    ui.frame_round(panel.x, panel.y, panel.w, panel.h, ui_v4::kRadius, 1.0f, ui_v4::kHair2);

    const float meta_h = Ui::text_scaled_height(TextScale::Meta);
    const float pad_x = 8.0f;
    const float gx = panel.x + pad_x;
    const float gw = std::max(10.0f, panel.w - pad_x * 2.0f);
    const float gy = panel.y + 5.0f;
    const float gh = std::max(8.0f, panel.h - meta_h - 11.0f);
    const float base_y = gy + gh;

    const size_t n = meta.elevation.size();
    std::vector<SDL_FPoint> pts;
    pts.reserve(n);
    size_t peak_idx = 0;
    float peak_val = -1.0f;
    for (size_t i = 0; i < n; ++i) {
        const float v = std::clamp(meta.elevation[i], 0.0f, 1.0f);
        if (v > peak_val) {
            peak_val = v;
            peak_idx = i;
        }
        pts.push_back({gx + (float(i) / float(n - 1)) * gw, gy + (1.0f - v) * gh});
    }

    // Subtle vertical gradient fill under the real elevation curve.
    std::vector<SDL_Vertex> verts;
    std::vector<int> indices;
    verts.reserve(n * 2);
    indices.reserve((n - 1) * 6);
    const SDL_FColor top_c{245.0f / 255.0f, 247.0f / 255.0f, 251.0f / 255.0f, 0.24f};
    const SDL_FColor bot_c{245.0f / 255.0f, 247.0f / 255.0f, 251.0f / 255.0f, 0.03f};
    for (size_t i = 0; i < n; ++i) {
        verts.push_back({pts[i], top_c, {0.0f, 0.0f}});
        verts.push_back({{pts[i].x, base_y}, bot_c, {0.0f, 0.0f}});
    }
    for (size_t i = 0; i + 1 < n; ++i) {
        const int a = int(i * 2);
        const int b = a + 2;
        indices.push_back(a);
        indices.push_back(a + 1);
        indices.push_back(b + 1);
        indices.push_back(a);
        indices.push_back(b + 1);
        indices.push_back(b);
    }
    SDL_SetRenderDrawBlendMode(r, SDL_BLENDMODE_BLEND);
    SDL_RenderGeometry(r, nullptr, verts.data(), int(verts.size()), indices.data(), int(indices.size()));

    ui.fill(gx, base_y, gw, 1.0f, ui_v4::kHair1);
    draw_polyline_strip(r, pts, {0, n - 1, false, 1.15f, ui_v4::kWhite});
    ui.fill_circle(pts[peak_idx].x, pts[peak_idx].y, 2.0f, ui_v4::kGtRed);

    const float ly = std::floor(panel.bottom() - meta_h - 3.5f);
    ui.text_scaled(gx, ly, tr(pt, "PERFIL ALTIMÉTRICO", "ELEVATION PROFILE"), TextScale::Meta, ui_v4::kInk2);
    const std::string delta_txt = std::to_string(int(std::lround(meta.elevation_delta_m))) + " m";
    ui.text_scaled_right(gx + gw, ly, delta_txt, TextScale::Meta, ui_v4::kInk1);
}

void extract_csv_elevation(std::string_view csv, TrackPreview& out) {
    if (csv.size() >= 3 && u8(csv[0]) == 0xEF && u8(csv[1]) == 0xBB && u8(csv[2]) == 0xBF) csv.remove_prefix(3);
    std::vector<float> ys;
    ys.reserve(256);
    bool first_data = true;
    size_t pos = 0;
    while (pos < csv.size()) {
        size_t end = csv.find('\n', pos);
        if (end == std::string_view::npos) end = csv.size();
        std::string_view line = csv.substr(pos, end - pos);
        pos = end + 1;
        while (!line.empty() && std::isspace(static_cast<unsigned char>(line.front()))) line.remove_prefix(1);
        while (!line.empty() && std::isspace(static_cast<unsigned char>(line.back()))) line.remove_suffix(1);
        if (line.empty() || line[0] == '#' || line[0] == ';') continue;

        const size_t c1 = line.find(',');
        if (c1 == std::string_view::npos) continue;
        const size_t c2 = line.find(',', c1 + 1);
        if (c2 == std::string_view::npos) continue;

        const std::string tok(line.substr(c1 + 1, c2 - (c1 + 1)));
        char* stop = nullptr;
        const double v = std::strtod(tok.c_str(), &stop);
        if (!stop || stop == tok.c_str() || !std::isfinite(v)) {
            if (first_data) {
                first_data = false;
                continue;
            }
            continue;
        }
        first_data = false;
        ys.push_back(float(v));
    }
    if (ys.size() < 8) return;

    float min_y = ys[0], max_y = ys[0];
    for (float y : ys) {
        min_y = std::min(min_y, y);
        max_y = std::max(max_y, y);
    }
    const float delta = max_y - min_y;
    if (delta < 1.5f) return; // Flat track or missing elevation data -> omit elevation profile

    constexpr size_t kElevPts = 56;
    out.elevation.clear();
    out.elevation.reserve(kElevPts);
    const size_t n = ys.size();
    for (size_t i = 0; i < kElevPts; ++i) {
        const size_t idx = (i * n) / kElevPts;
        const float y0 = ys[(idx + n - 1) % n];
        const float y1 = ys[idx];
        const float y2 = ys[(idx + 1) % n];
        const float avg = (y0 + y1 * 2.0f + y2) * 0.25f;
        out.elevation.push_back(std::clamp((avg - min_y) / delta, 0.0f, 1.0f));
    }
    out.elevation_delta_m = delta;
}

void extract_track_outline(const course::AiData& ai, TrackPreview& out) {
    const std::vector<course::AiLinePoint>* best = nullptr;
    if (ai.lines[6].size() >= 4) {
        best = &ai.lines[6];
    } else {
        for (const auto& line : ai.lines) {
            if (line.size() >= 4 && (!best || line.size() > best->size())) best = &line;
        }
    }
    if (!best || best->size() < 4) return;

    const auto& pts = *best;
    double total_m = 0.0;
    for (size_t i = 0; i + 1 < pts.size(); ++i) {
        total_m += std::hypot(double(pts[i + 1].x) - double(pts[i].x), double(pts[i + 1].y) - double(pts[i].y));
    }
    const double close_d = std::hypot(double(pts.front().x) - double(pts.back().x),
                                      double(pts.front().y) - double(pts.back().y));
    if (close_d < 400.0) total_m += close_d;
    if (total_m >= 100.0 && total_m <= 100000.0) out.length_km = float(total_m * 0.001);

    float min_x = pts[0].x, max_x = pts[0].x;
    float min_y = pts[0].y, max_y = pts[0].y;
    for (const auto& p : pts) {
        min_x = std::min(min_x, p.x);
        max_x = std::max(max_x, p.x);
        min_y = std::min(min_y, p.y);
        max_y = std::max(max_y, p.y);
    }
    const float span_x = std::max(1.0f, max_x - min_x);
    const float span_y = std::max(1.0f, max_y - min_y);
    const float span = std::max(span_x, span_y);
    out.aspect_w = span_x / span;
    out.aspect_h = span_y / span;

    constexpr size_t kMaxPts = 76;
    out.outline.clear();
    if (pts.size() <= kMaxPts) {
        out.outline.reserve(pts.size());
        for (const auto& p : pts) {
            out.outline.push_back({(p.x - min_x) / span, (max_y - p.y) / span});
        }
    } else {
        out.outline.reserve(kMaxPts);
        for (size_t i = 0; i < kMaxPts; ++i) {
            const size_t idx = (i * pts.size()) / kMaxPts;
            const auto& p = pts[idx];
            out.outline.push_back({(p.x - min_x) / span, (max_y - p.y) / span});
        }
    }
    if (out.outline.size() >= 4) {
        out.sector1_end = std::clamp<size_t>(out.outline.size() * 28 / 100, 2, out.outline.size() - 1);
        // Screen-space (Y-down) signed area: > 0 clockwise, < 0 counter-clockwise.
        double area2 = 0.0;
        const size_t n = out.outline.size();
        for (size_t i = 0; i < n; ++i) {
            const SDL_FPoint& a = out.outline[i];
            const SDL_FPoint& b = out.outline[(i + 1) % n];
            area2 += double(a.x) * double(b.y) - double(b.x) * double(a.y);
        }
        if (std::fabs(area2) > 0.025) out.clockwise = (area2 > 0.0);
    }
}

// Bounded LRU texture pool (keyed by car label) using real CarIcon decoding (piece/car_mini/<label>.img + mod_car_picture).
class CarIconPool {
public:
    static constexpr size_t kCapacity = 8;

    struct DrawBox {
        float right_x = 0.0f;
        float top_y = 0.0f;
        float max_w = 36.0f;
        float max_h = 20.0f;
        u8 alpha = 255;
    };

    CarIconPool() = default;
    CarIconPool(const CarIconPool&) = delete;
    CarIconPool& operator=(const CarIconPool&) = delete;
    ~CarIconPool() { clear(); }

    void clear() {
        for (Entry& e : entries_) {
            if (e.tex) SDL_DestroyTexture(e.tex);
            e = Entry{};
        }
        clock_ = 0;
    }

    void draw(App& app, const std::string& label, const DrawBox& box) {
        if (label.empty()) return;
        Entry* hit = nullptr;
        Entry* victim = &entries_[0];
        for (Entry& e : entries_) {
            if (e.used && e.label == label) {
                hit = &e;
                break;
            }
            if (!e.used) {
                if (victim->used) victim = &e;
            } else if (victim->used && e.last_used < victim->last_used) {
                victim = &e;
            }
        }
        if (!hit) {
            hit = victim;
            load_entry(app, *hit, label);
        }
        hit->last_used = ++clock_;
        if (!hit->tex || hit->w == 0 || hit->h == 0) return;

        const float aspect = float(hit->w) / float(hit->h);
        float dh = box.max_h;
        float dw = dh * aspect;
        if (dw > box.max_w) {
            dw = box.max_w;
            dh = dw / aspect;
        }
        const SDL_FRect dst{std::floor(box.right_x - dw), std::floor(box.top_y + (box.max_h - dh) * 0.5f), dw, dh};
        SDL_SetTextureAlphaMod(hit->tex, box.alpha);
        SDL_RenderTexture(app.renderer(), hit->tex, nullptr, &dst);
    }

private:
    struct Entry {
        std::string label;
        SDL_Texture* tex = nullptr;
        u32 w = 0, h = 0;
        u64 last_used = 0;
        bool used = false;
    };

    void load_entry(App& app, Entry& e, const std::string& label) {
        e.label = label;
        e.used = true;
        if (e.tex) {
            SDL_DestroyTexture(e.tex);
            e.tex = nullptr;
        }
        e.w = e.h = 0;
        if (label.empty() || !app.vfs() || !app.renderer()) return;

        auto decode = [&app](const std::string& path) -> std::optional<gt3r::Tex1::Image> {
            try {
                const std::optional<Bytes> data = app.vfs()->read(path);
                if (!data || !gt3r::Tex1::is_tex1(*data)) return std::nullopt;
                const gt3r::Tex1 set = gt3r::Tex1::parse(*data);
                if (set.textures.empty()) return std::nullopt;
                gt3r::GsMemory gs;
                set.upload(*data, gs);
                return set.decode(gs, 0);
            } catch (const std::exception&) {
                return std::nullopt;
            }
        };

        const std::string path = "piece/car_mini/" + label + ".img";
        std::optional<gt3r::Tex1::Image> img = decode(path);
        if (!img) img = mod_car_picture(app, path, decode);
        if (!img || !img->width || !img->height) return;

        // Soften opaque black studio backgrounds on mod thumbnails (e.g. AC .png thumbs) so cars
        // sit cleanly on the graphite tile instead of looking like a hard black box pasted inside a card.
        const u32 iw = img->width;
        const u32 ih = img->height;
        const size_t n_px = size_t(iw) * size_t(ih);
        if (img->rgba.size() >= n_px && iw >= 8 && ih >= 8) {
            u8* const rgba_bytes = reinterpret_cast<u8*>(img->rgba.data());
            auto px_at = [&](u32 x, u32 y) -> u8* { return rgba_bytes + (size_t(y) * size_t(iw) + size_t(x)) * 4; };
            auto is_dark_corner = [&](u32 x, u32 y) -> bool {
                const u8* p = px_at(x, y);
                return p[3] >= 240 && std::max({p[0], p[1], p[2]}) <= 26;
            };
            const bool dark_studio_bg = is_dark_corner(0, 0) && is_dark_corner(iw - 1, 0) &&
                                        is_dark_corner(0, ih - 1) && is_dark_corner(iw - 1, ih - 1);
            if (dark_studio_bg) {
                std::vector<u8> bg(n_px, 0);
                std::vector<u32> q;
                q.reserve(n_px / 2);
                auto try_seed = [&](u32 x, u32 y) {
                    const size_t idx = size_t(y) * size_t(iw) + size_t(x);
                    if (bg[idx]) return;
                    const u8* p = rgba_bytes + idx * 4;
                    if (std::max({p[0], p[1], p[2]}) <= 30) {
                        bg[idx] = 1;
                        q.push_back(u32(idx));
                    }
                };
                for (u32 x = 0; x < iw; ++x) try_seed(x, 0), try_seed(x, ih - 1);
                for (u32 y = 1; y + 1 < ih; ++y) try_seed(0, y), try_seed(iw - 1, y);

                for (size_t head = 0; head < q.size(); ++head) {
                    const u32 cur = q[head];
                    const u32 cx = cur % iw;
                    const u32 cy = cur / iw;
                    if (cx > 0) try_seed(cx - 1, cy);
                    if (cx + 1 < iw) try_seed(cx + 1, cy);
                    if (cy > 0) try_seed(cx, cy - 1);
                    if (cy + 1 < ih) try_seed(cx, cy + 1);
                }

                // Compute average luminance of remaining foreground pixels to gently lift very dark cars.
                double fg_luma_sum = 0.0;
                size_t fg_count = 0;
                for (size_t idx = 0; idx < n_px; ++idx) {
                    if (bg[idx]) continue;
                    const u8* p = rgba_bytes + idx * 4;
                    fg_luma_sum += 0.299 * p[0] + 0.587 * p[1] + 0.114 * p[2];
                    ++fg_count;
                }
                const bool very_dark_car = (fg_count > 0) && (fg_luma_sum / double(fg_count) < 72.0);
                const float gamma_exp = very_dark_car ? 0.76f : 0.92f;

                for (u32 y = 0; y < ih; ++y) {
                    for (u32 x = 0; x < iw; ++x) {
                        const size_t idx = size_t(y) * size_t(iw) + size_t(x);
                        u8* p = rgba_bytes + idx * 4;
                        if (bg[idx]) {
                            p[3] = 0;
                            continue;
                        }
                        // Soften 1px silhouette edge adjacent to knocked-out studio background.
                        int bg_neighbors = 0;
                        if (x > 0 && bg[idx - 1]) ++bg_neighbors;
                        if (x + 1 < iw && bg[idx + 1]) ++bg_neighbors;
                        if (y > 0 && bg[idx - iw]) ++bg_neighbors;
                        if (y + 1 < ih && bg[idx + iw]) ++bg_neighbors;
                        if (bg_neighbors > 0) {
                            const int peak = std::max({int(p[0]), int(p[1]), int(p[2])});
                            const float edge_a = std::clamp((float(peak) - 18.0f) / 48.0f, 0.22f, 1.0f);
                            p[3] = clamp_u8(float(p[3]) * edge_a);
                        }
                        // Subtle shadow lift so dark bodywork (e.g. RS6 Avant C8, RS3 TCR) stays readable at 2 m.
                        for (int c = 0; c < 3; ++c) {
                            const float norm = float(p[c]) / 255.0f;
                            const float lifted = std::pow(norm, gamma_exp) * 255.0f + (very_dark_car ? 7.0f : 2.0f);
                            p[c] = clamp_u8(lifted);
                        }
                    }
                }
            }
        }

        e.tex = SDL_CreateTexture(app.renderer(), SDL_PIXELFORMAT_RGBA32, SDL_TEXTUREACCESS_STATIC,
                                  int(img->width), int(img->height));
        if (!e.tex) return;
        SDL_UpdateTexture(e.tex, nullptr, img->rgba.data(), int(img->width) * 4);
        SDL_SetTextureBlendMode(e.tex, SDL_BLENDMODE_BLEND);
        e.w = img->layout_width();
        e.h = img->layout_height();
    }

    std::array<Entry, kCapacity> entries_{};
    u64 clock_ = 0;
};

// A custom race (config.ini: the last one in [quickrace_custom], saved ones in [quickrace_race<n>] with `name`).
struct CustomRace {
    std::string name; // a saved race's ("" : not saved)
    std::string course;
    int laps = 2, place = -1; // the player's start place (0 the front; -1 the back)
    PickedCar car;
    std::vector<PickedCar> opponents;
    bool opponents_explicit = false; // true once user or config explicitly set opponent count (allows 0 = Time Trial)

    static PickedCar parse(const std::string& t) {
        PickedCar c;
        const size_t colon = t.find(':');
        c.label = t.substr(0, colon);
        if (colon != std::string::npos) c.paint = std::max(0, std::atoi(t.c_str() + colon + 1));
        return c;
    }
    void read(const gt3r::IniDocument& cfg, const std::string& section) {
        const auto get = [&](const char* k) { return cfg.get(section, k).value_or(""); };
        name = get("name"), course = get("course");
        if (const std::string v = get("laps"); !v.empty()) laps = std::clamp(std::atoi(v.c_str()), 1, kMaxLaps);
        if (const std::string v = get("place"); !v.empty()) place = std::atoi(v.c_str());
        car = parse(get("car"));
        opponents.clear();
        const std::string opp = get("opponents");
        opponents_explicit = !opp.empty();
        const int n = std::clamp(std::atoi(opp.c_str()), 0, 63);
        for (int k = 1; k <= n; ++k) opponents.push_back(parse(cfg.get(section, "opponent" + std::to_string(k)).value_or("")));
    }
    void write(gt3r::IniDocument& cfg, const std::string& section) const {
        cfg.set(section, "name", name), cfg.set(section, "course", course), cfg.set(section, "laps", std::to_string(laps));
        cfg.set(section, "place", std::to_string(place)), cfg.set(section, "car", car.label + ":" + std::to_string(car.paint));
        cfg.set(section, "opponents", std::to_string(opponents.size()));
        for (size_t k = 0; k < opponents.size(); ++k) cfg.set(section, "opponent" + std::to_string(k + 1), opponents[k].label + ":" + std::to_string(opponents[k].paint));
    }
    // Each entry's start place by its number (0 the player's): the player's place, the opponents in order in the others.
    std::vector<int> grid_slots() const {
        const int n = int(opponents.size()) + 1;
        const int mine = place < 0 ? n - 1 : std::min(place, n - 1);
        std::vector<int> out{mine};
        for (int k = 0; k < n - 1; ++k) out.push_back(k < mine ? k : k + 1);
        return out;
    }
};

class QuickRaceScreen : public Screen {
public:
    explicit QuickRaceScreen(App& app, bool mods_time_trial = false) : app_(app) {
        db::SpecDb* sdb = app.db();
        if (!sdb || !app.vfs()) throw FormatError("This disc's events are not read yet.");
        prologue_ = sdb->prologue();
        cars_ = CarCatalog::of(app);
        if (prologue_) read_prologue(app);
        else read_events(app);
        collect_mods(app);
        index_car_categories(sdb);
        index_course_surfaces(sdb);
        // The last choices.
        car_.label = config_get(app, "car");
        car_.paint = config_int(app, "paint", 0);
        if (!cars_->find(car_.label) && !cars_->cars().empty()) car_ = {cars_->cars().front().label, 0};
        if (prologue_ && !prologue_races_.count(car_.label) && !prologue_races_.empty()) car_ = {prologue_races_.begin()->first, 0};
        manual_ = config_int(app, "mt", 0) != 0;
        level_ = config_int(app, "level", 0);
        laps_ = std::clamp(config_int(app, "laps", 0), 0, 99);
        free_run_ = config_get(app, "run") == "free";
        const std::string last = config_get(app, "event");
        for (size_t i = 0; i < events_.size(); ++i)
            if (events_[i].id == last) event_ = int(i);
        custom_.read(app.config(), kCustomSection);
        if (!cars_->find(custom_.car.label)) custom_.car = car_;
        read_saved();
        if (mods_time_trial && !prologue_ && !SDL_getenv("GT4R_QUICKRACE")) {
            open_mods_time_trial();
            return;
        }
        pages_.push_back({Page::Top});
        script_from_env();
    }

    ~QuickRaceScreen() override {
        release_stage();
    }

    void update(App& app, double dt) override {
        if (typing_) return edit(app);
        if (!error_.empty() && app.menu().pressed(PadButton::Cross)) error_.clear();
        if (script_start_) {
            script_start_ = false;
            start(app);
            return;
        }
        if (std::exchange(script_cars_, false)) {
            app.push(make_car_picker(app, cars_, {"QUICK RACE: YOUR CAR", car_}, [this](const PickedCar& c) { car_ = c, keep(); }));
            return;
        }
        if (script_custom_start_) {
            script_custom_start_ = false;
            start_custom(app);
            return;
        }
        Page& p = pages_.back();
        if (is_selector_page(p)) {
            update_selector(app, dt);
            if (go_) {
                const std::function<void()> go = std::exchange(go_, {});
                go();
            }
            return;
        }
        if (p.kind == Page::Setup) build_ahead(app);
        build(p);
        p.rows.update(app);
        if (go_) {
            const std::function<void()> go = std::exchange(go_, {});
            go();
            return;
        }
        if (app.menu().pressed(PadButton::Triangle)) {
            if (pages_.size() > 1) {
                pages_.pop_back();
            } else {
                release_stage();
                app.course_ahead().drop();
                app.pop();
            }
        }
    }

    void on_event(App&, const SDL_Event& e) override {
        if (!typing_) return;
        if (e.type == SDL_EVENT_TEXT_INPUT) keys_.close(); // (a real keyboard types: ours is not needed)
        const gt3r::TextKeyboard::Result r = gt3r::text_field_event(e, typed_text_, !keys_.is_open());
        if (r != gt3r::TextKeyboard::Result::None) typed_ = r;
    }

    void render(App& app, Ui& ui) override {
        const bool pt = ui_pt(app.config());
        Page& p = pages_.back();
        const char* back_lbl = tr(pt, "< Voltar", "< Back");
        if (typing_ && keys_.is_open()) {
            page_header(app, ui, tr(pt, "CORRIDA RÁPIDA", "QUICK RACE"), tr(pt, "Salvar corrida", "Save the custom race"), back_lbl);
            return keys_.draw(ui, typed_text_);
        }
        if (is_selector_page(p)) {
            render_selector(app, ui, pt);
            return;
        }
        build(p);
        page_header(app, ui, tr(pt, "CORRIDA RÁPIDA", "QUICK RACE"), title(p, pt), back_lbl);
        p.rows.render(ui, {20, 28, 410, 17 * 18 + 1});
        float y = 34;
        const auto line = [&](const std::string& t, Color c = colors::kText) {
            for (const std::string& l : Ui::wrap(t, 180)) ui.text(446, y, l, c), y += 12;
        };
        const QuickEvent* e = shown_event(p);
        if (e) {
            line(e->name);
            line(e->course_name, colors::kDim);
            if (e->kind == Kind::Event && e->laps > 0) line(std::to_string(e->laps) + (e->laps == 1 ? tr(pt, " volta", " lap") : tr(pt, " voltas", " laps")), colors::kDim);
            if (e->kind == Kind::Event && e->grid > 1) line(std::to_string(e->grid - 1) + tr(pt, " oponentes", " opponents"), colors::kDim);
            y += 8;
        }
        if (p.kind == Page::Top) {
            line(tr(pt, "Qualquer pista ou carro na hora, sem alterar seu save.", "Any course or car right away. Nothing is unlocked and nothing is saved."), colors::kDim);
        } else if (p.kind == Page::Setup) {
            line(tr(pt, "Sem exigências de entrada e sem salvar resultados.", "Entry rules are not required. Results are not saved."), colors::kDim);
        }
        if (!error_.empty()) y += 8, line(error_, colors::kBad);
        const std::string hint = p.rows.hint(pt);
        ui.footer(hint + (hint.empty() ? "" : "  ") + tr(pt, "{Triangle}: voltar", "{Triangle}: back"));
    }

private:
    enum class StageTab { Track, Car };
    enum class FocusZone { Filters, Paint, Carousel, LaunchBar };

    struct Page {
        enum Kind { Top, List, Setup, Custom, Courses, Cars } kind = Top;
        size_t category = 0;
        PageRows rows;
        int car_slot = -1;
    };

    struct SelectorHitMap {
        UiRect back{};
        UiRect tab_track{};
        UiRect tab_car{};
        std::vector<UiRect> filters;
        std::vector<UiRect> paint_chips;
        std::vector<int> paint_indices;
        UiRect paint_prev{};
        UiRect paint_next{};
        UiRect carousel_prev{};
        UiRect carousel_next{};
        std::vector<UiRect> tiles;
        std::vector<std::string> tile_labels;
        UiRect knob_opp{};
        UiRect knob_laps{};
        UiRect knob_gear{};
        UiRect race_btn{};
        UiRect error_box{};
        UiRect drag_area{0.0f, 32.0f, 640.0f, 214.0f};
    };

    struct CarouselWindow {
        int total = 0;
        int start = 0;
        int visible = 0;
    };

    static bool is_selector_page(const Page& p) {
        return p.kind == Page::Custom || p.kind == Page::Courses || p.kind == Page::Cars;
    }

    void release_stage() {
        stage_.release();
        car_icons_.clear();
        stage_framing_snapped_ = false;
    }

    // ---- Metadata & caches (zero .glb loading, O(1) category lookup) ---------------------------------------------------
    void index_car_categories(db::SpecDb* sdb) {
        car_categories_.clear();
        if (!sdb) return;
        const db::Table* gc = sdb->table("GENERIC_CAR");
        const db::Labels* gl = sdb->labels("GENERIC_CAR");
        if (gc && gl) {
            for (const auto& [label, id] : gl->entries) {
                const ByteSpan row = gc->row(id);
                if (row.size() > 0x11) {
                    const int cat = int(row[0x11] % 100);
                    if (cat < 4) car_categories_[label] = cat;
                }
            }
        }
        try {
            for (const std::string& label : sdb->mod_cars().labels()) {
                if (const db::ModCarDef* m = sdb->mod_cars().def(label); m && m->category && *m->category < 4) {
                    car_categories_[label] = int(*m->category);
                }
            }
        } catch (const std::exception& e) {
            LOG_WARN("Quick race: mod car category index failed: %s", e.what());
        }
    }

    void index_course_surfaces(db::SpecDb* sdb) {
        course_surfaces_.clear();
        if (!sdb) return;
        const db::Table* ct = sdb->table("COURSE");
        const db::Labels* cl = sdb->labels("COURSE");
        if (ct && cl) {
            for (const auto& [label, id] : cl->entries) {
                const ByteSpan row = ct->row(id);
                if (row.size() > 0x10) course_surfaces_[label] = row[0x10];
            }
        }
        try {
            for (const std::string& label : sdb->mod_courses().labels()) {
                if (const db::ModCourseDef* mc = sdb->mod_course(label); mc && mc->surface) {
                    course_surfaces_[label] = *mc->surface;
                }
            }
        } catch (const std::exception& e) {
            LOG_WARN("Quick race: mod course surface index failed: %s", e.what());
        }
    }

    const CarSpecs& specs_of(const std::string& label) {
        const auto it = specs_cache_.find(label);
        if (it != specs_cache_.end()) return it->second;
        return specs_cache_.emplace(label, read_car_specs(app_.db(), label)).first->second;
    }

    // Custom-model AC mods without an explicit [paints] section inherit dummy GT4 donor color tables;
    // hide those fake swatches instead of presenting donor grays/oranges on baked AC liveries.
    bool car_has_real_paints(const std::string& label) const {
        if (!app_.db()) return true;
        const db::ModCarDef* mc = app_.db()->mod_cars().def(label);
        if (!mc) return true;
        const bool has_own_model = !mc->model_file.empty() || !mc->model_menu.empty() || !mc->model_race.empty() ||
                                   !mc->model_time[0].empty() || !mc->model_time[1].empty() || !mc->model_time[2].empty();
        return !(has_own_model && mc->paints.empty());
    }

    const TrackPreview& track_meta(const std::string& label) {
        auto it = track_cache_.find(label);
        if (it != track_cache_.end() && it->second.loaded) return it->second;

        TrackPreview& meta = track_cache_[label];
        meta.loaded = true;
        meta.max_cars = 1;
        meta.surface = 0;

        db::SpecDb* sdb = app_.db();
        if (!sdb) return meta;

        if (const db::Table* ct = sdb->table("COURSE"); ct) {
            if (const db::Labels* cl = sdb->labels("COURSE"); cl) {
                if (const std::optional<u32> id = cl->id(label)) {
                    const ByteSpan row = ct->row(*id);
                    if (row.size() > 0x10) meta.surface = row[0x10];
                    if (row.size() > 0x11 && row[0x11] > 0) meta.max_cars = int(row[0x11]);
                }
            }
        }
        if (const db::ModCourseDef* mc = sdb->mod_course(label)) {
            meta.mod_name = mc->mod;
            meta.sky_tint = mc->sky_color;
            meta.has_sky_tint = true;
            if (mc->surface) meta.surface = *mc->surface;
            if (mc->max_cars && *mc->max_cars > 0) meta.max_cars = int(*mc->max_cars);
            // Lightweight AI line only (.csv or .ad) — never loads the track's .glb in the carousel.
            if (!mc->ai_line_path.empty()) {
                if (const std::optional<Bytes> raw = gt3r::read_host_file(mc->ai_line_path)) {
                    try {
                        std::optional<course::AiData> ai;
                        if (course::AiData::looks_like(*raw)) {
                            ai = course::AiData::parse(*raw);
                        } else {
                            const std::string_view txt(reinterpret_cast<const char*>(raw->data()), raw->size());
                            ai = course::AiData::from_csv(txt);
                            extract_csv_elevation(txt, meta);
                        }
                        if (ai) extract_track_outline(*ai, meta);
                    } catch (const std::exception& e) {
                        LOG_WARN("Quick race: track outline '%s' skipped: %s", label.c_str(), e.what());
                    }
                }
            }
        } else if (gt3r::Vfs* vfs = app_.vfs()) {
            // Native GT4 disc course: read tiny crs/<label>.ad (~5..20 KB) for outline + real length.
            auto try_ad = [&](const std::string& ad_label) -> bool {
                const std::optional<Bytes> raw = vfs->read("crs/" + ad_label + ".ad");
                if (!raw || !course::AiData::looks_like(*raw)) return false;
                try {
                    const course::AiData ai = course::AiData::parse(*raw);
                    extract_track_outline(ai, meta);
                    return !meta.outline.empty();
                } catch (const std::exception& e) {
                    LOG_WARN("Quick race: disc outline '%s' skipped: %s", ad_label.c_str(), e.what());
                    return false;
                }
            };
            if (!try_ad(label) && label.rfind("r_", 0) == 0) {
                (void)try_ad(label.substr(2));
            }
        }
        return meta;
    }

    int fast_field_size(const std::string& course) {
        if (course.empty()) return 1;
        if (const auto it = fields_.find(course); it != fields_.end()) return it->second;
        const TrackPreview& m = track_meta(course);
        if (m.max_cars > 0) return fields_[course] = m.max_cars;
        return field_size(course);
    }

    // ---- Unified AAA V4 Selector: filters, lists & state transitions ---------------------------------------------------
    std::vector<std::string_view> track_filter_labels(bool pt) const {
        if (!mod_courses_.empty()) {
            return {tr(pt, "Todos", "All"), "Assetto Corsa", "GT4"};
        }
        return {tr(pt, "Todos", "All"), tr(pt, "Asfalto", "Asphalt"), tr(pt, "Terra / Neve", "Dirt / Snow")};
    }

    std::vector<std::string_view> car_filter_labels(bool pt) const {
        if (!mod_cars_.empty()) {
            return {tr(pt, "Todos", "All"), tr(pt, "Mods AC", "AC Mods"), tr(pt, "Corrida", "Racing"), tr(pt, "Rua", "Road")};
        }
        return {tr(pt, "Todos", "All"), tr(pt, "Corrida", "Racing"), tr(pt, "Rua", "Road"), tr(pt, "Preparados", "Tuned")};
    }

    std::vector<std::string> filtered_tracks() {
        ensure_course_list();
        std::vector<std::string> out;
        if (!mod_courses_.empty()) {
            if (track_filter_ == 0 || track_filter_ == 1) {
                out.insert(out.end(), mod_courses_.begin(), mod_courses_.end());
            }
            if (track_filter_ == 0 || track_filter_ == 2) {
                out.insert(out.end(), native_courses_.begin(), native_courses_.end());
            }
            return out;
        }
        for (const std::string& c : native_courses_) {
            if (track_filter_ == 0) {
                out.push_back(c);
            } else {
                const auto it = course_surfaces_.find(c);
                const u8 surf = (it != course_surfaces_.end()) ? it->second : u8(0);
                const bool offroad = (surf == 2 || surf == 3);
                if ((track_filter_ == 1 && !offroad) || (track_filter_ == 2 && offroad)) out.push_back(c);
            }
        }
        return out;
    }

    std::vector<std::string> filtered_cars() const {
        std::vector<std::string> out;
        const bool has_mods = !mod_cars_.empty();
        auto matches = [&](const std::string& label) -> bool {
            if (car_filter_ == 0) return true;
            if (has_mods) {
                if (car_filter_ == 1) return is_mod_car(label);
                const auto it = car_categories_.find(label);
                const int cat = (it != car_categories_.end()) ? it->second : -1;
                if (car_filter_ == 2) return cat == 1;
                if (car_filter_ == 3) return cat == 0;
                return true;
            }
            const auto it = car_categories_.find(label);
            const int cat = (it != car_categories_.end()) ? it->second : -1;
            if (car_filter_ == 1) return cat == 1;
            if (car_filter_ == 2) return cat == 0;
            if (car_filter_ == 3) return cat == 2;
            return true;
        };

        // Mod AC cars come first in "All" so Time Trial VR users see them immediately on page 1.
        for (const std::string& label : mod_cars_) {
            if (matches(label)) out.push_back(label);
        }
        if (has_mods && car_filter_ == 1) return out;
        for (const CarCatalog::Car& c : cars_->cars()) {
            if (is_mod_car(c.label)) continue;
            if (matches(c.label)) out.push_back(c.label);
        }
        return out;
    }

    void select_track(const std::string& label) {
        if (label.empty() || label == custom_.course) return;
        custom_.course = label;
        track_win_anchor_ = true;
        fit_field();
        keep_custom();
        course_settle_timer_ = 0.0;
        settled_course_.clear();
    }

    void select_car(const std::string& label) {
        if (label.empty() || label == custom_.car.label) return;
        custom_.car.label = label;
        custom_.car.paint = 0;
        car_win_anchor_ = true;
        if (focus_zone_ == FocusZone::Paint && (!car_has_real_paints(label) || cars_->paints(label).size() <= 1)) {
            focus_zone_ = FocusZone::Carousel;
        }
        keep_custom();
    }

    void select_paint(int idx) {
        if (!car_has_real_paints(custom_.car.label)) return;
        const std::vector<CarCatalog::Paint>& paints = cars_->paints(custom_.car.label);
        if (paints.empty()) return;
        const int clamped = std::clamp(idx, 0, int(paints.size()) - 1);
        if (custom_.car.paint == clamped) return;
        custom_.car.paint = clamped;
        keep_custom();
    }

    void step_opponents(int dir) {
        const int most = std::max(0, fast_field_size(custom_.course) - 1);
        if (most <= 0) return;
        const int cur = std::clamp(int(custom_.opponents.size()), 0, most);
        const int next = (cur + dir + (most + 1)) % (most + 1);
        custom_.opponents_explicit = true;
        if (next == 0) {
            custom_.opponents.clear();
        } else if (next < int(custom_.opponents.size())) {
            custom_.opponents.resize(size_t(next));
        } else if (next > int(custom_.opponents.size())) {
            fill_like_arcade(next);
        }
        fit_field();
        keep_custom();
    }

    void step_laps(int dir) {
        const int most = std::max(0, fast_field_size(custom_.course) - 1);
        if (custom_.opponents.empty() || most <= 0) return; // locked to Unlimited in solo Time Trial
        static constexpr int kPresets[] = {1, 2, 3, 5, 10, 15, 20};
        constexpr int kCount = int(sizeof(kPresets) / sizeof(kPresets[0]));
        int idx = 0;
        for (int i = 0; i < kCount; ++i) {
            if (custom_.laps >= kPresets[i]) idx = i;
        }
        if (dir > 0) idx = (idx + 1) % kCount;
        else if (custom_.laps == kPresets[idx]) idx = (idx + kCount - 1) % kCount;
        custom_.laps = kPresets[idx];
        keep_custom();
    }

    void toggle_gearbox() {
        manual_ = !manual_;
        keep();
    }

    void switch_stage_tab(StageTab tab) {
        if (stage_tab_ == tab) return;
        stage_tab_ = tab;
        if (focus_zone_ == FocusZone::Paint && tab == StageTab::Track) focus_zone_ = FocusZone::Carousel;
        filter_focus_ = (tab == StageTab::Track) ? track_filter_ : car_filter_;
    }

    void close_selector(App& app) {
        if (pages_.size() > 1) {
            pages_.pop_back();
            if (!is_selector_page(pages_.back())) release_stage();
        } else {
            release_stage();
            app.course_ahead().drop();
            app.pop();
        }
    }

    // ---- Unified AAA V4 Selector: update -------------------------------------------------------------------------------
    bool handle_selector_pointer(App& app, const std::vector<std::string>& items) {
        const bool is_track = (stage_tab_ == StageTab::Track);
        int& win_start = is_track ? track_win_start_ : car_win_start_;
        bool& win_anchor = is_track ? track_win_anchor_ : car_win_anchor_;

        using Action = gt3r::PointerInput::Action;
        for (const Action& a : app.pointer()) {
            if (a.kind == Action::Kind::Back) {
                close_selector(app);
                return true;
            }
            if (a.kind == Action::Kind::Wheel) {
                if (!is_track && hits_.drag_area.contains(a.x, a.y)) continue; // ShowroomStage handles zoom
                if (a.y >= 242.0f) {
                    const int max_s = std::max(0, int(items.size()) - kCarouselWin);
                    win_start = std::clamp(win_start + (a.wheel > 0.0f ? -1 : 1), 0, max_s);
                    win_anchor = false;
                }
                continue;
            }
            if (a.kind != Action::Kind::Click) continue;

            if (!error_.empty() && hits_.error_box.contains(a.x, a.y)) {
                error_.clear();
                continue;
            }
            if (hits_.back.contains(a.x, a.y)) {
                close_selector(app);
                return true;
            }
            if (hits_.tab_track.contains(a.x, a.y)) {
                switch_stage_tab(StageTab::Track);
                return true;
            }
            if (hits_.tab_car.contains(a.x, a.y)) {
                switch_stage_tab(StageTab::Car);
                return true;
            }
            for (size_t i = 0; i < hits_.filters.size(); ++i) {
                if (hits_.filters[i].contains(a.x, a.y)) {
                    if (is_track) track_filter_ = int(i), track_win_start_ = 0, track_win_anchor_ = false;
                    else car_filter_ = int(i), car_win_start_ = 0, car_win_anchor_ = false;
                    filter_focus_ = int(i);
                    focus_zone_ = FocusZone::Carousel;
                    return true;
                }
            }
            if (!is_track) {
                if (hits_.paint_prev.w > 0 && hits_.paint_prev.contains(a.x, a.y)) {
                    select_paint(custom_.car.paint - 1);
                    return true;
                }
                if (hits_.paint_next.w > 0 && hits_.paint_next.contains(a.x, a.y)) {
                    select_paint(custom_.car.paint + 1);
                    return true;
                }
                for (size_t i = 0; i < hits_.paint_chips.size() && i < hits_.paint_indices.size(); ++i) {
                    if (hits_.paint_chips[i].contains(a.x, a.y)) {
                        select_paint(hits_.paint_indices[i]);
                        return true;
                    }
                }
            }
            if (hits_.carousel_prev.w > 0 && hits_.carousel_prev.contains(a.x, a.y)) {
                win_start = std::max(0, win_start - kCarouselWin);
                win_anchor = false;
                return true;
            }
            if (hits_.carousel_next.w > 0 && hits_.carousel_next.contains(a.x, a.y)) {
                const int max_s = std::max(0, int(items.size()) - kCarouselWin);
                win_start = std::min(max_s, win_start + kCarouselWin);
                win_anchor = false;
                return true;
            }
            for (size_t i = 0; i < hits_.tiles.size() && i < hits_.tile_labels.size(); ++i) {
                if (hits_.tiles[i].contains(a.x, a.y)) {
                    focus_zone_ = FocusZone::Carousel;
                    if (is_track) select_track(hits_.tile_labels[i]);
                    else select_car(hits_.tile_labels[i]);
                    return true;
                }
            }
            if (hits_.knob_opp.contains(a.x, a.y)) {
                focus_zone_ = FocusZone::LaunchBar;
                launch_focus_ = 0;
                step_opponents(1);
                return true;
            }
            if (hits_.knob_laps.contains(a.x, a.y)) {
                focus_zone_ = FocusZone::LaunchBar;
                launch_focus_ = 1;
                step_laps(1);
                return true;
            }
            if (hits_.knob_gear.contains(a.x, a.y)) {
                focus_zone_ = FocusZone::LaunchBar;
                launch_focus_ = 2;
                toggle_gearbox();
                return true;
            }
            if (hits_.race_btn.contains(a.x, a.y)) {
                focus_zone_ = FocusZone::LaunchBar;
                launch_focus_ = 3;
                go_ = [this] { start_custom(app_); };
                return true;
            }
        }
        return false;
    }

    void handle_selector_pad(App& app, const std::vector<std::string>& items, int active_pos) {
        const bool pt = ui_pt(app.config());
        const bool is_track = (stage_tab_ == StageTab::Track);
        int& win_start = is_track ? track_win_start_ : car_win_start_;
        const MenuInput& m = app.menu();

        if (m.pressed(PadButton::Triangle)) {
            close_selector(app);
            return;
        }
        if (m.pressed(PadButton::L1)) {
            switch_stage_tab(StageTab::Track);
            return;
        }
        if (m.pressed(PadButton::R1)) {
            switch_stage_tab(StageTab::Car);
            return;
        }
        if (m.pressed(PadButton::Start)) {
            go_ = [this] { start_custom(app_); };
            return;
        }
        if (m.pressed(PadButton::Select)) {
            ask_name();
            return;
        }
        if (!is_track && focus_zone_ != FocusZone::LaunchBar && m.pressed(PadButton::Square) &&
            car_has_real_paints(custom_.car.label)) {
            const std::vector<CarCatalog::Paint>& paints = cars_->paints(custom_.car.label);
            if (paints.size() > 1) select_paint((custom_.car.paint + 1) % int(paints.size()));
            return;
        }
        if ((m.pressed(PadButton::L2) || m.pressed(PadButton::R2)) && items.size() > size_t(kCarouselWin)) {
            const int max_s = std::max(0, int(items.size()) - kCarouselWin);
            win_start = m.pressed(PadButton::L2) ? std::max(0, win_start - kCarouselWin)
                                                 : std::min(max_s, win_start + kCarouselWin);
            if (win_start < int(items.size())) {
                if (is_track) select_track(items[size_t(win_start)]);
                else select_car(items[size_t(win_start)]);
            }
            return;
        }

        const bool has_paints = !is_track && car_has_real_paints(custom_.car.label) &&
                                cars_->paints(custom_.car.label).size() > 1;
        if (focus_zone_ == FocusZone::Paint && !has_paints) focus_zone_ = FocusZone::Carousel;
        const int vert = m.vertical();
        if (vert != 0) {
            if (vert < 0) {
                if (focus_zone_ == FocusZone::LaunchBar) focus_zone_ = FocusZone::Carousel;
                else if (focus_zone_ == FocusZone::Carousel) focus_zone_ = has_paints ? FocusZone::Paint : FocusZone::Filters;
                else if (focus_zone_ == FocusZone::Paint) focus_zone_ = FocusZone::Filters;
            } else {
                if (focus_zone_ == FocusZone::Filters) focus_zone_ = has_paints ? FocusZone::Paint : FocusZone::Carousel;
                else if (focus_zone_ == FocusZone::Paint) focus_zone_ = FocusZone::Carousel;
                else if (focus_zone_ == FocusZone::Carousel) {
                    focus_zone_ = FocusZone::LaunchBar;
                    launch_focus_ = 3;
                }
            }
            if (focus_zone_ == FocusZone::Filters) filter_focus_ = is_track ? track_filter_ : car_filter_;
            return;
        }

        const int horiz = m.horizontal();
        if (focus_zone_ == FocusZone::Filters) {
            const int n_filters = int(is_track ? track_filter_labels(pt).size() : car_filter_labels(pt).size());
            if (horiz != 0 && n_filters > 0) {
                filter_focus_ = (filter_focus_ + horiz + n_filters) % n_filters;
                if (is_track) track_filter_ = filter_focus_, track_win_start_ = 0, track_win_anchor_ = false;
                else car_filter_ = filter_focus_, car_win_start_ = 0, car_win_anchor_ = false;
            } else if (m.pressed(PadButton::Cross)) {
                focus_zone_ = FocusZone::Carousel;
            }
            return;
        }

        if (focus_zone_ == FocusZone::Paint) {
            const std::vector<CarCatalog::Paint>& paints = cars_->paints(custom_.car.label);
            if (horiz != 0 && !paints.empty()) {
                const int n = int(paints.size());
                select_paint((custom_.car.paint + horiz + n) % n);
            } else if (m.pressed(PadButton::Cross)) {
                focus_zone_ = FocusZone::Carousel;
            }
            return;
        }

        if (focus_zone_ == FocusZone::Carousel) {
            if (horiz != 0 && !items.empty()) {
                int next_pos = active_pos;
                if (next_pos < 0) next_pos = horiz > 0 ? 0 : int(items.size()) - 1;
                else next_pos = (next_pos + horiz + int(items.size())) % int(items.size());
                if (is_track) select_track(items[size_t(next_pos)]);
                else select_car(items[size_t(next_pos)]);
                if (next_pos < win_start) win_start = next_pos;
                if (next_pos >= win_start + kCarouselWin) win_start = next_pos - kCarouselWin + 1;
                win_start = std::clamp(win_start, 0, std::max(0, int(items.size()) - kCarouselWin));
            } else if (m.pressed(PadButton::Cross)) {
                if (is_track) {
                    switch_stage_tab(StageTab::Car);
                } else {
                    focus_zone_ = FocusZone::LaunchBar;
                    launch_focus_ = 3;
                }
            }
            return;
        }

        const int most = std::max(0, fast_field_size(custom_.course) - 1);
        const bool laps_locked = custom_.opponents.empty() || most <= 0;
        const bool opp_locked = most <= 0;
        auto slot_enabled = [&](int slot) { return !((slot == 0 && opp_locked) || (slot == 1 && laps_locked)); };
        if (!slot_enabled(launch_focus_)) launch_focus_ = 3;

        if (horiz != 0) {
            for (int tries = 0; tries < 4; ++tries) {
                launch_focus_ = (launch_focus_ + horiz + 4) % 4;
                if (slot_enabled(launch_focus_)) break;
            }
        } else if (m.pressed(PadButton::Cross)) {
            if (launch_focus_ == 0) step_opponents(1);
            else if (launch_focus_ == 1) step_laps(1);
            else if (launch_focus_ == 2) toggle_gearbox();
            else if (launch_focus_ == 3) go_ = [this] { start_custom(app_); };
        } else if (m.pressed(PadButton::Square)) {
            if (launch_focus_ == 0) step_opponents(-1);
            else if (launch_focus_ == 1) step_laps(-1);
            else if (launch_focus_ == 2) toggle_gearbox();
        }
    }

    void update_selector(App& app, double dt) {
        ensure_course_list();

        if (stage_tab_ == StageTab::Car) {
            stage_.set_theme(current_loft_theme(app));
            // Shift car cleanly to ~69% of the stage with gentle pullback so the left spec column
            // never collides with the front bumper (fixes BMW M4 GT3 overlap on 1280x720 / 1366x768).
            if (!stage_framing_snapped_) {
                stage_.snap_framing(+0.38f, +0.15f, 0.94f);
                stage_framing_snapped_ = true;
            } else {
                stage_.set_framing(+0.38f, +0.15f, 0.94f);
            }
            stage_.request_car(app, custom_.car.label, custom_.car.paint);
            stage_.update(app, dt, ShowroomStage::InputOptions{hits_.drag_area, true, true});
        }

        // Only pre-build native disc courses after the user settles on a track (never loads .glb in carousel).
        if (!custom_.course.empty() && !is_mod_course(custom_.course) && settled_course_ != custom_.course) {
            course_settle_timer_ += std::clamp(dt, 0.0, 0.1);
            if (course_settle_timer_ >= kCourseSettleSec) {
                settled_course_ = custom_.course;
                app.course_ahead().want(app.vfs(), app.gpu(), custom_.course);
            }
        }

        const bool is_track = (stage_tab_ == StageTab::Track);
        const std::vector<std::string> items = is_track ? filtered_tracks() : filtered_cars();
        const std::string& active_label = is_track ? custom_.course : custom_.car.label;
        int active_pos = -1;
        for (size_t i = 0; i < items.size(); ++i) {
            if (items[i] == active_label) {
                active_pos = int(i);
                break;
            }
        }

        if (handle_selector_pointer(app, items)) return;
        handle_selector_pad(app, items, active_pos);
    }

    // ---- Unified AAA V4 Selector: rendering ----------------------------------------------------------------------------
    void render_track_backdrop(App& app, Ui& ui, const TrackPreview& meta) {
        // Subtle atmospheric motorsport backdrop calibrated by track sky/surface so the stage never reads
        // as an empty black void while keeping the vector track map crisp and legible.
        float tr_c = 0.24f, tg_c = 0.36f, tb_c = 0.54f;
        if (meta.surface == 2) {
            tr_c = 0.44f, tg_c = 0.32f, tb_c = 0.22f; // Dirt: restrained warm earth dusk
        } else if (meta.surface == 3) {
            tr_c = 0.32f, tg_c = 0.44f, tb_c = 0.56f; // Snow: cool alpine slate
        } else if (meta.surface == 1) {
            tr_c = 0.22f, tg_c = 0.30f, tb_c = 0.42f; // Wet: overcast pit-wall blue
        } else if (meta.has_sky_tint) {
            tr_c = std::clamp(meta.sky_tint[0] * 0.55f + 0.10f, 0.14f, 0.44f);
            tg_c = std::clamp(meta.sky_tint[1] * 0.55f + 0.12f, 0.16f, 0.48f);
            tb_c = std::clamp(meta.sky_tint[2] * 0.55f + 0.16f, 0.20f, 0.58f);
        } else {
            const gt3r::xr::LoftLighting lit = gt3r::xr::loft_room_lighting(current_loft_theme(app));
            tr_c = std::clamp(lit.clear[0] * 1.6f + 0.16f, 0.16f, 0.36f);
            tg_c = std::clamp(lit.clear[1] * 1.6f + 0.22f, 0.20f, 0.40f);
            tb_c = std::clamp(lit.clear[2] * 1.8f + 0.30f, 0.28f, 0.52f);
        }

        const Color sky_top{clamp_u8(12.0f + tr_c * 34.0f), clamp_u8(16.0f + tg_c * 38.0f),
                            clamp_u8(24.0f + tb_c * 48.0f), 255};
        const Color horizon{clamp_u8(10.0f + tr_c * 24.0f), clamp_u8(14.0f + tg_c * 28.0f),
                            clamp_u8(21.0f + tb_c * 36.0f), 255};
        const Color ground{7, 10, 15, 255};
        ui.fill_scrim_v(0.0f, 0.0f, ui.width(), ui.height(), {
            {0.00f, sky_top},
            {0.46f, horizon},
            {0.70f, ground},
            {1.00f, ui_v4::kCanvas},
        });

        // Soft telemetry spotlight behind the right-hand circuit layout.
        const Color glow_c{clamp_u8(36.0f + tr_c * 90.0f), clamp_u8(48.0f + tg_c * 96.0f),
                           clamp_u8(68.0f + tb_c * 110.0f), 38};
        draw_radial_glow(ui.renderer(), 446.0f, 124.0f, 210.0f, 118.0f, glow_c, Color{glow_c.r, glow_c.g, glow_c.b, 0});

        const bool has_elev = meta.elevation.size() >= 4;
        const float gx0 = 266.0f, gx1 = 618.0f, gy0 = 36.0f;
        const float gy1 = has_elev ? 194.0f : 238.0f;
        const Color grid_c{255, 255, 255, 14};
        for (float gx = gx0; gx <= gx1 + 0.5f; gx += 29.33f) ui.fill(std::floor(gx), gy0, 1.0f, gy1 - gy0, grid_c);
        for (float gy = gy0; gy <= gy1 + 0.5f; gy += 26.0f) ui.fill(gx0, std::floor(gy), gx1 - gx0, 1.0f, grid_c);
        // Subtle horizon/frame hairlines anchoring the technical map bay.
        ui.fill(gx0, gy0, gx1 - gx0, 1.0f, Color{255, 255, 255, 22});
        ui.fill(gx0, gy1, gx1 - gx0, 1.0f, Color{255, 255, 255, 22});
    }

    void render_track_hero_overlay(Ui& ui, const TrackPreview& meta, bool pt) {
        const bool has_elev = meta.elevation.size() >= 4;
        const float gx0 = 266.0f, gx1 = 618.0f, gy0 = 36.0f;
        const float gy1 = has_elev ? 194.0f : 238.0f;
        if (!meta.outline.empty()) {
            const UiRect map_box{gx0 + 6.0f, gy0 + 4.0f, (gx1 - gx0) - 12.0f, (gy1 - gy0) - 8.0f};
            draw_track_outline(ui, map_box, meta, OutlineStyle{2.0f, 1.0f, true, pt});
        }
        if (has_elev) {
            const UiRect elev_box{gx0 + 8.0f, 200.0f, (gx1 - gx0) - 16.0f, 38.0f};
            draw_elevation_panel(ui, elev_box, meta, pt);
        }
    }

    void render_selector_top_chrome(App& app, Ui& ui, const HoverCursor& cursor, const std::vector<UiRect>& prev_filters) {
        const bool pt = ui_pt(app.config());
        const bool is_track = (stage_tab_ == StageTab::Track);

        // Standardize top-left navigation to "(B) Hub" across the main V4 Selector (matches Settings).
        const Page& cur_page = pages_.back();
        const std::string_view back_text = (cur_page.kind == Page::Custom) ? std::string_view("Hub")
                                                                           : std::string_view(tr(pt, "Voltar", "Back"));
        const UiRect back_probe{ui_v4::kMarginX, ui_v4::kTopY, 62.0f, ui_v4::kTopStripH};
        hits_.back = ui_v4::draw_nav_back(ui, ui_v4::kMarginX, ui_v4::kTopY, back_text, cursor.over(back_probe), "B");
        app.set_back_button(hits_.back);

        const float tab_cy = ui_v4::kTopY + ui_v4::kTopStripH * 0.5f;
        const float tab_ty = std::floor(tab_cy - Ui::text_scaled_height(TextScale::Title) * 0.5f);
        float tx = hits_.back.right() + 9.0f;
        tx += ui_v4::draw_pad_glyph(ui, tx, tab_cy, "LB", false) + 6.0f;

        auto draw_stage_tab = [&](std::string_view label, bool active, UiRect& out_r) {
            const float tw = std::ceil(Ui::text_scaled_width(label, TextScale::Title));
            const UiRect r{tx, ui_v4::kTopY, tw + 14.0f, ui_v4::kTopStripH};
            const Color tc = active ? ui_v4::kInk1 : (cursor.over(r) ? ui_v4::kInk2 : ui_v4::kInk3);
            ui.text_scaled_center_in(r.x, r.w, tab_ty, label, TextScale::Title, tc);
            if (active) ui.fill(r.x + 6.0f, r.bottom() - 1.5f, r.w - 12.0f, 1.5f, ui_v4::kGtRed);
            out_r = r;
            tx = r.right() + 2.0f;
        };

        draw_stage_tab(tr(pt, "PISTA", "TRACK"), is_track, hits_.tab_track);
        draw_stage_tab(tr(pt, "CARRO", "CAR"), !is_track, hits_.tab_car);
        (void)ui_v4::draw_pad_glyph(ui, tx + 4.0f, tab_cy, "RB", false);

        const std::vector<std::string_view> filter_lbls = is_track ? track_filter_labels(pt) : car_filter_labels(pt);
        ui_v4::TopStripState fstate{};
        fstate.active = is_track ? track_filter_ : car_filter_;
        fstate.focused = (focus_zone_ == FocusZone::Filters) ? filter_focus_ : -1;
        for (size_t i = 0; i < prev_filters.size() && i < filter_lbls.size(); ++i) {
            if (cursor.over(prev_filters[i])) fstate.hovered = int(i);
        }
        ui_v4::draw_top_strip(ui, ui.width() - ui_v4::kMarginX, ui_v4::kTopY, filter_lbls, fstate, &hits_.filters);
    }

    CarouselWindow render_selector_carousel(App& app, Ui& ui, const HoverCursor& cursor) {
        const bool pt = ui_pt(app.config());
        const bool is_track = (stage_tab_ == StageTab::Track);
        const std::vector<std::string> items = is_track ? filtered_tracks() : filtered_cars();
        int& win_start = is_track ? track_win_start_ : car_win_start_;
        bool& win_anchor = is_track ? track_win_anchor_ : car_win_anchor_;
        const std::string& active_label = is_track ? custom_.course : custom_.car.label;

        int active_pos = -1;
        for (size_t i = 0; i < items.size(); ++i) {
            if (items[i] == active_label) {
                active_pos = int(i);
                break;
            }
        }
        if (win_anchor && active_pos >= 0) {
            if (active_pos < win_start) win_start = active_pos;
            if (active_pos >= win_start + kCarouselWin) win_start = active_pos - kCarouselWin + 1;
        }
        win_anchor = false;
        const int max_start = std::max(0, int(items.size()) - kCarouselWin);
        win_start = std::clamp(win_start, 0, max_start);
        const int vis_count = std::min(kCarouselWin, std::max(0, int(items.size()) - win_start));

        const float car_y = 245.0f;
        const float car_h = 54.0f;
        const bool show_nav = int(items.size()) > kCarouselWin;
        const float nav_w = 17.0f;
        const float nav_gap = 4.0f;
        const float strip_x = ui_v4::kMarginX + (show_nav ? (nav_w + nav_gap) : 0.0f);
        const float strip_right = (ui.width() - ui_v4::kMarginX) - (show_nav ? (nav_w + nav_gap) : 0.0f);
        const float strip_w = std::max(40.0f, strip_right - strip_x);

        if (show_nav) {
            hits_.carousel_prev = {ui_v4::kMarginX, car_y, nav_w, car_h};
            hits_.carousel_next = {ui.width() - ui_v4::kMarginX - nav_w, car_y, nav_w, car_h};
            const auto draw_nav = [&](const UiRect& r, const char* sym, bool enabled) {
                const bool hov = enabled && cursor.over(r);
                ui.fill_round(r.x, r.y, r.w, r.h, ui_v4::kRadius, hov ? ui_v4::kRowFocus : ui_v4::kTileBg);
                ui.frame_round(r.x, r.y, r.w, r.h, ui_v4::kRadius, 1.0f, ui_v4::kHair2);
                const float th = Ui::text_scaled_height(TextScale::Title);
                ui.text_scaled_center_in(r.x, r.w, std::floor(r.y + (r.h - th) * 0.5f), sym, TextScale::Title,
                                         !enabled ? ui_v4::kHair2 : (hov ? ui_v4::kInk1 : ui_v4::kInk2));
            };
            draw_nav(hits_.carousel_prev, "<", win_start > 0);
            draw_nav(hits_.carousel_next, ">", win_start < max_start);
        }

        if (vis_count == 0) {
            const float th = Ui::text_scaled_height(TextScale::Body);
            ui.text_scaled(strip_x, std::floor(car_y + (car_h - th) * 0.5f),
                           tr(pt, "Nenhum item neste filtro.", "No items match this filter."), TextScale::Body, ui_v4::kInk3);
            return {int(items.size()), win_start, 0};
        }

        const int cols = std::min(kCarouselWin, vis_count);
        const float tile_gap = 5.0f;
        float tile_w = (strip_w - tile_gap * float(cols - 1)) / float(cols);
        if (cols == 1) tile_w = std::min(tile_w, 134.0f);

        hits_.tiles.reserve(size_t(vis_count));
        hits_.tile_labels.reserve(size_t(vis_count));
        for (int i = 0; i < vis_count; ++i) {
            const std::string& label = items[size_t(win_start + i)];
            const float x = std::floor(strip_x + float(i) * (tile_w + tile_gap));
            const bool active = (label == active_label);
            const UiRect r{x, active ? (car_y - 1.0f) : car_y, std::floor(tile_w), car_h};
            const bool hov = cursor.over(r);
            hits_.tiles.push_back(r);
            hits_.tile_labels.push_back(label);

            const Color bg = active ? ui_v4::kTileActive : (hov ? ui_v4::kTileHover : ui_v4::kTileBg);
            const Color brd = active ? ui_v4::kHair3 : (hov ? ui_v4::kHair2 : ui_v4::kHair1);
            ui.fill_round(r.x, r.y, r.w, r.h, ui_v4::kRadius, bg);
            ui.frame_round(r.x, r.y, r.w, r.h, ui_v4::kRadius, 1.0f, brd);

            if (active) {
                const bool car_focus = (focus_zone_ == FocusZone::Carousel);
                ui.fill(r.x + 1.0f, r.y + 1.0f, r.w - 2.0f, car_focus ? 2.0f : 1.5f,
                        car_focus ? ui_v4::kGtRed : ui_v4::kAppliedLine);
            }

            if (is_track) render_track_tile(ui, r, label, active, pt);
            else render_car_tile(app, ui, r, label, active);
        }
        return {int(items.size()), win_start, vis_count};
    }

    void render_selector(App& app, Ui& ui, bool pt) {
        ensure_course_list();
        const std::vector<UiRect> prev_filters = hits_.filters;
        hits_ = SelectorHitMap{};

        HoverCursor cursor{};
        cursor.active = app.mouse_at(cursor.x, cursor.y);
        const bool is_track = (stage_tab_ == StageTab::Track);
        const TrackPreview& cur_track = track_meta(custom_.course);

        if (is_track) {
            render_track_backdrop(app, ui, cur_track);
            ui_v4::draw_scrim_selector_track(ui);
            render_track_hero_overlay(ui, cur_track, pt);
        } else {
            stage_.render(app, ui, {0.0f, 0.0f, ui.width(), ui.height()});
            ui_v4::draw_scrim_selector_car(ui);
            // Extra left scrim reinforcement behind compact spec bars so text never competes with bodywork.
            ui.fill_scrim_h(0.0f, 0.0f, ui.width(), ui.height(), {
                {0.00f, {5, 7, 11, 138}},
                {0.31f, {5, 7, 11,  92}},
                {0.44f, {5, 7, 11,   0}},
            });
        }

        render_selector_top_chrome(app, ui, cursor, prev_filters);

        if (is_track) render_track_stage_meta(ui, pt, cur_track);
        else render_car_stage_meta(ui, pt, cursor);

        const CarouselWindow win = render_selector_carousel(app, ui, cursor);
        render_launch_bar(ui, pt, win, cursor);

        if (!error_.empty()) {
            const float ew = std::min(420.0f, Ui::text_scaled_width(error_, TextScale::Body) + 28.0f);
            const UiRect er{std::floor((ui.width() - ew) * 0.5f), 34.0f, ew, 20.0f};
            hits_.error_box = er;
            ui.fill_round(er.x, er.y, er.w, er.h, ui_v4::kRadius, ui_v4::kDrawerBg);
            ui.frame_round(er.x, er.y, er.w, er.h, ui_v4::kRadius, 1.0f, ui_v4::kHair2);
            ui.fill(er.x + 1.0f, er.y + 1.0f, 2.5f, er.h - 2.0f, ui_v4::kCoral);
            const float th = Ui::text_scaled_height(TextScale::Body);
            ui.text_scaled(er.x + 10.0f, std::floor(er.y + (er.h - th) * 0.5f),
                           Ui::clip_scaled(error_, er.w - 18.0f, TextScale::Body), TextScale::Body, ui_v4::kInk1);
        }
    }

    void render_track_stage_meta(Ui& ui, bool pt, const TrackPreview& meta) {
        const float x = ui_v4::kMarginX;
        const float max_w = 248.0f;

        const bool mod = is_mod_course(custom_.course);
        const std::string kicker = mod ? std::string(tr(pt, "ASSETTO CORSA · CIRCUITO", "ASSETTO CORSA · CIRCUIT"))
                                       : std::string(tr(pt, "GT4 · CIRCUITO", "GT4 · CIRCUIT"));
        const std::string track_name = course_name(custom_.course);
        const std::string title_u = upper_utf8(track_name);
        std::vector<std::string> title_lines = Ui::wrap_scaled(title_u, max_w, TextScale::Hero);
        if (title_lines.size() > 2) {
            title_lines.resize(2);
            title_lines[1] = Ui::clip_scaled(title_lines[1], max_w, TextScale::Hero);
        }

        // Build factual track subline from real geometry only (never leak raw internal mod folder slug).
        std::string sub;
        if (meta.clockwise.has_value()) {
            sub = *meta.clockwise ? tr(pt, "Sentido horário", "Clockwise")
                                  : tr(pt, "Sentido anti-horário", "Counter-clockwise");
        }
        if (meta.elevation_delta_m >= 1.5f) {
            if (!sub.empty()) sub += " · ";
            sub += std::string(tr(pt, "Desnível ", "Elevation ")) + std::to_string(int(std::lround(meta.elevation_delta_m))) + " m";
        }

        const float hero_h = Ui::text_scaled_height(TextScale::Hero);
        const float kicker_h = Ui::text_scaled_height(TextScale::Meta);
        const float body_h = Ui::text_scaled_height(TextScale::Body);
        const float title_h = Ui::text_scaled_height(TextScale::Title);
        const float sub_h = sub.empty() ? 0.0f : (5.0f + body_h);

        const float block_h = kicker_h + 4.0f + float(title_lines.size()) * (hero_h + 1.0f) + sub_h + 12.0f + 1.0f + 8.0f + kicker_h + 3.0f + title_h;
        float y = std::floor(38.0f + std::max(0.0f, (202.0f - block_h) * 0.5f));

        ui_v4::draw_kicker(ui, x, y, kicker);
        y += kicker_h + 4.0f;

        for (const std::string& l : title_lines) {
            ui.text_scaled(x, y, l, TextScale::Hero, ui_v4::kInk1);
            y += hero_h + 1.0f;
        }
        if (!sub.empty()) {
            y += 5.0f;
            ui.text_scaled(x, y, Ui::clip_scaled(sub, max_w, TextScale::Body), TextScale::Body, ui_v4::kInk2);
            y += body_h;
        }
        y += 12.0f;

        // Structured track specs under 1px hairline (zero duplication with tile length).
        ui.fill(x, y, max_w, 1.0f, ui_v4::kHair2);
        y += 8.0f;

        const int max_grid = std::max(1, fast_field_size(custom_.course));
        const float vy = y + kicker_h + 3.0f;

        ui.text_scaled(x, y, tr(pt, "GRID MÁX.", "MAX GRID"), TextScale::Meta, ui_v4::kInk3);
        const std::string grid_num = std::to_string(max_grid);
        ui.text_scaled(x, vy, grid_num, TextScale::Title, ui_v4::kInk1);
        const float nw = Ui::text_scaled_width(grid_num, TextScale::Title);
        const char* cars_u = max_grid == 1 ? tr(pt, " carro", " car") : tr(pt, " carros", " cars");
        ui.text_scaled(x + nw + 1.0f, vy + (title_h - kicker_h), cars_u, TextScale::Meta, ui_v4::kInk2);

        const float col2_x = x + 108.0f;
        ui.text_scaled(col2_x, y, tr(pt, "SUPERFÍCIE", "SURFACE"), TextScale::Meta, ui_v4::kInk3);
        ui.text_scaled(col2_x, vy, surface_name(meta.surface, pt), TextScale::Title, ui_v4::kInk1);
    }

    void render_car_stage_meta(Ui& ui, bool pt, const HoverCursor& cursor) {
        const float x = ui_v4::kMarginX;
        const float max_w = 206.0f;

        const CarCatalog::Car* car = cars_->find(custom_.car.label);
        const CarSpecs& specs = specs_of(custom_.car.label);

        std::string kicker;
        if (car && !car->maker.empty()) kicker = upper_utf8(car->maker);
        else if (const std::string cat = specs.category_label(pt); !cat.empty()) kicker = upper_utf8(cat);
        else kicker = is_mod_car(custom_.car.label) ? "ASSETTO CORSA" : "GRAN TURISMO 4";
        const int yr = specs.year.value_or(car ? car->year : 0);
        if (yr >= 1880 && yr <= 2100) kicker += " · " + std::to_string(yr);

        const std::string title_u = upper_utf8(car ? car->name : custom_.car.label);
        std::vector<std::string> title_lines = Ui::wrap_scaled(title_u, max_w + 18.0f, TextScale::Hero);
        if (title_lines.size() > 2) {
            title_lines.resize(2);
            title_lines[1] = Ui::clip_scaled(title_lines[1], max_w + 18.0f, TextScale::Hero);
        }

        // Real localized drivetrain / engine metadata (never displays donor-inherited false "NA").
        std::string subline;
        if (specs.drivetrain && !specs.drivetrain->empty()) subline = localize_drivetrain(*specs.drivetrain, pt);
        if (specs.aspiration && !specs.aspiration->empty()) {
            if (!subline.empty()) subline += " · ";
            subline += localize_aspiration(*specs.aspiration, pt);
        } else if (specs.torque_nm && *specs.torque_nm > 0) {
            if (!subline.empty()) subline += " · ";
            subline += format_int_grouped(*specs.torque_nm, pt) + " N\xC2\xB7m";
        }
        if (subline.empty()) {
            if (const std::string cat = specs.category_label(pt); !cat.empty()) subline = cat;
        }

        const float hero_h = Ui::text_scaled_height(TextScale::Hero);
        const float meta_h = Ui::text_scaled_height(TextScale::Meta);
        const float body_h = Ui::text_scaled_height(TextScale::Body);
        const float tab_h = Ui::text_scaled_height(TextScale::Tab);

        const bool real_paints = car_has_real_paints(custom_.car.label);
        const std::vector<CarCatalog::Paint>& paints = cars_->paints(custom_.car.label);
        const bool has_paints = real_paints && !paints.empty();

        const float perf_row_h = std::max(tab_h, 12.0f) + 2.0f;
        const float sub_block = subline.empty() ? 0.0f : (body_h + 8.0f);
        const float paint_block = has_paints ? 20.0f : 0.0f;
        const float block_h = meta_h + 4.0f + float(title_lines.size()) * (hero_h + 1.0f) + 4.0f + sub_block + perf_row_h * 3.0f + 10.0f + paint_block;
        float y = std::floor(36.0f + std::max(0.0f, (204.0f - block_h) * 0.5f));

        ui_v4::draw_kicker(ui, x, y, kicker);
        y += meta_h + 4.0f;

        for (const std::string& l : title_lines) {
            ui.text_scaled(x, y, l, TextScale::Hero, ui_v4::kInk1);
            y += hero_h + 1.0f;
        }
        y += 4.0f;

        if (!subline.empty()) {
            ui.text_scaled(x, y, Ui::clip_scaled(subline, max_w + 18.0f, TextScale::Body), TextScale::Body, ui_v4::kInk2);
            y += body_h + 8.0f;
        }

        const float lbl_w = 46.0f;
        const float val_w = 58.0f;
        const float bar_x = x + lbl_w;
        const float bar_w = max_w - lbl_w - val_w - 8.0f;
        const float val_right = x + max_w;

        auto draw_perf_row = [&](std::string_view name, std::optional<float> frac, const std::string& val_text, bool accent) {
            ui.text_scaled(x, std::floor(y + (perf_row_h - meta_h) * 0.5f), name, TextScale::Meta, ui_v4::kInk3);
            ui_v4::draw_perf_bar(ui, bar_x, std::floor(y + (perf_row_h - 3.0f) * 0.5f), bar_w, frac.value_or(0.0f), accent);
            ui.text_scaled_right(val_right, std::floor(y + (perf_row_h - tab_h) * 0.5f), val_text, TextScale::Tab, ui_v4::kInk1);
            y += perf_row_h;
        };

        const std::string weight_str = (specs.weight_kg && *specs.weight_kg > 0)
                                           ? (format_int_grouped(*specs.weight_kg, pt) + " kg")
                                           : specs.weight_text();
        draw_perf_row(tr(pt, "POTÊNCIA", "POWER"), specs.power_bar_fraction(), specs.power_text(pt), true);
        draw_perf_row(tr(pt, "PESO", "WEIGHT"), specs.lightness_bar_fraction(), weight_str, false);
        draw_perf_row(tr(pt, "RELAÇÃO", "RATIO"), specs.ratio_bar_fraction(), specs.ratio_text(pt), false);

        if (has_paints) {
            render_paint_bar(ui, x, y + 8.0f, max_w, paints, cursor, pt);
        }

        const char* orbit_lbl = tr(pt, "Girar câmera 3D", "Orbit 3D camera");
        const float gw = ui_v4::measure_pad_glyph("RS", true);
        const float lw = std::ceil(Ui::text_scaled_width(orbit_lbl, TextScale::Meta));
        const float pill_w = gw + 4.0f + lw + 12.0f;
        const float pill_h = 18.0f;
        const UiRect pill{ui.width() - ui_v4::kMarginX - pill_w, 222.0f, pill_w, pill_h};
        ui.fill_round(pill.x, pill.y, pill.w, pill.h, ui_v4::kRadius, ui_v4::kPlateDark);
        ui.frame_round(pill.x, pill.y, pill.w, pill.h, ui_v4::kRadius, 1.0f, ui_v4::kHair1);
        (void)ui_v4::draw_prompt_pair(ui, pill.x + 6.0f, pill.y + pill.h * 0.5f, "RS", orbit_lbl, true);
    }

    void render_paint_bar(Ui& ui, float x, float y, float max_w, const std::vector<CarCatalog::Paint>& paints,
                          const HoverCursor& cursor, bool pt) {
        const float meta_h = Ui::text_scaled_height(TextScale::Meta);
        const int cur_p = std::clamp(custom_.car.paint, 0, int(paints.size()) - 1);
        const float chip_w = 14.0f;
        const float chip_h = 9.0f;
        const float chip_gap = 4.5f;
        const float row_cy = y + chip_h * 0.5f;

        const char* p_lbl = tr(pt, "PINTURA", "PAINT");
        ui.text_scaled(x, std::floor(row_cy - meta_h * 0.5f), p_lbl, TextScale::Meta,
                       focus_zone_ == FocusZone::Paint ? ui_v4::kInk1 : ui_v4::kInk3);
        float px = x + std::ceil(Ui::text_scaled_width(p_lbl, TextScale::Meta)) + 7.0f;

        const int total_p = int(paints.size());
        const int shown_p = std::min(kPaintWindow, total_p);
        int p_start = 0;
        if (total_p > kPaintWindow) {
            p_start = std::clamp(cur_p - kPaintWindow / 2, 0, total_p - kPaintWindow);
            hits_.paint_prev = {px, y - 1.0f, 10.0f, chip_h + 2.0f};
            ui.text_scaled_center_in(hits_.paint_prev.x, hits_.paint_prev.w, std::floor(row_cy - meta_h * 0.5f), "<",
                                     TextScale::Meta, cursor.over(hits_.paint_prev) ? ui_v4::kInk1 : ui_v4::kInk3);
            px += 11.0f;
        }

        hits_.paint_chips.reserve(size_t(shown_p));
        hits_.paint_indices.reserve(size_t(shown_p));
        for (int i = 0; i < shown_p; ++i) {
            const int pi = p_start + i;
            const auto& rgb = paints[size_t(pi)].rgb;
            const UiRect cr{px, y, chip_w, chip_h};
            const bool active = (pi == cur_p);
            const bool hov = cursor.over(cr);
            hits_.paint_chips.push_back(cr);
            hits_.paint_indices.push_back(pi);

            if (active) {
                const Color ring = (focus_zone_ == FocusZone::Paint) ? ui_v4::kGtRed : ui_v4::kHair3;
                ui.frame_round(cr.x - 2.0f, cr.y - 2.0f, cr.w + 4.0f, cr.h + 4.0f, 1.5f, 1.25f, ring);
            }
            ui.fill(cr.x, cr.y, cr.w, cr.h, Color{rgb[0], rgb[1], rgb[2], 255});
            ui.frame(cr.x, cr.y, cr.w, cr.h, active ? ui_v4::kWhite : (hov ? ui_v4::kInk2 : Color{255, 255, 255, 82}));
            px += chip_w + chip_gap;
        }

        if (total_p > kPaintWindow) {
            hits_.paint_next = {px - 1.5f, y - 1.0f, 10.0f, chip_h + 2.0f};
            ui.text_scaled_center_in(hits_.paint_next.x, hits_.paint_next.w, std::floor(row_cy - meta_h * 0.5f), ">",
                                     TextScale::Meta, cursor.over(hits_.paint_next) ? ui_v4::kInk1 : ui_v4::kInk3);
            px += 11.0f;
        }

        const std::string pname = localize_paint_name(paints[size_t(cur_p)].name, paints.size(), pt);
        if (!pname.empty()) {
            const float rem = (x + max_w + 18.0f) - px;
            if (rem > 24.0f) {
                ui.text_scaled(px + 2.0f, std::floor(row_cy - meta_h * 0.5f),
                               Ui::clip_scaled(pname, rem, TextScale::Meta), TextScale::Meta, ui_v4::kInk2);
            }
        }
    }

    void render_track_tile(Ui& ui, const UiRect& r, const std::string& label, bool active, bool pt) {
        const TrackPreview& meta = track_meta(label);
        const float pad_x = 6.0f;
        const float pad_top = 5.0f;
        const float pad_bot = 4.5f;

        const char* origin = is_mod_course(label) ? "AC MOD" : "GT4";
        ui.text_scaled(r.x + pad_x, r.y + pad_top, origin, TextScale::Meta, active ? ui_v4::kInk2 : ui_v4::kInk3);

        if (!meta.outline.empty()) {
            const UiRect mini_box{r.right() - 36.0f, r.y + 3.0f, 30.0f, 17.0f};
            draw_track_outline(ui, mini_box, meta, OutlineStyle{1.2f, active ? 1.0f : 0.80f, false, pt});
        }

        const float tab_h = Ui::text_scaled_height(TextScale::Tab);
        const float meta_h = Ui::text_scaled_height(TextScale::Meta);
        const float text_w = std::max(24.0f, r.w - pad_x * 2.0f);
        const bool has_len = meta.length_km.has_value();
        const float meta_y = r.bottom() - pad_bot - meta_h;

        std::vector<std::string> lines = Ui::wrap_scaled(course_name(label), text_w, TextScale::Tab);
        if (lines.empty()) lines.push_back(course_name(label));
        if (lines.size() > 2) {
            lines.resize(2);
            lines[1] = Ui::clip_scaled(lines[1], text_w, TextScale::Tab);
        }
        const float line_step = tab_h + 1.8f;
        const float block_h = float(lines.size()) * tab_h + (lines.size() > 1 ? 1.8f : 0.0f);
        const float name_bottom = has_len ? (meta_y - 2.5f) : (r.bottom() - pad_bot);
        const float name_y = std::floor(name_bottom - block_h);
        for (size_t li = 0; li < lines.size(); ++li) {
            ui.text_scaled(r.x + pad_x, name_y + float(li) * line_step, lines[li], TextScale::Tab, ui_v4::kInk1);
        }

        if (has_len) {
            const std::string len_txt = format_km(*meta.length_km, pt);
            ui.text_scaled(r.x + pad_x, meta_y, Ui::clip_scaled(len_txt, text_w, TextScale::Meta),
                           TextScale::Meta, active ? ui_v4::kInk2 : ui_v4::kInk3);
        }
    }

    void render_car_tile(App& app, Ui& ui, const UiRect& r, const std::string& label, bool active) {
        const bool pt = ui_pt(app.config());
        const CarCatalog::Car* car = cars_->find(label);
        const bool real_paints = car_has_real_paints(label);
        const std::vector<CarCatalog::Paint>& paints = cars_->paints(label);
        const int p_idx = (label == custom_.car.label) ? std::clamp(custom_.car.paint, 0, std::max(0, int(paints.size()) - 1)) : 0;

        Color liv = active ? ui_v4::kGtRed : ui_v4::kHair3;
        if (real_paints && !paints.empty()) {
            const auto& rgb = paints[size_t(p_idx)].rgb;
            liv = Color{rgb[0], rgb[1], rgb[2], 255};
        }
        ui.fill(r.x + 1.0f, r.y + 1.0f, 2.5f, r.h - 2.0f, liv);

        const float pad_l = 7.0f;
        const float pad_r = 5.0f;
        const float pad_top = 5.0f;
        const float pad_bot = 4.5f;

        std::string tag = is_mod_car(label) ? std::string("AC MOD")
                                            : (car && !car->maker.empty() ? upper_utf8(car->maker) : std::string("GT4"));
        const float tag_max = std::max(28.0f, r.w - pad_l - 42.0f);
        ui.text_scaled(r.x + pad_l, r.y + pad_top, Ui::clip_scaled(tag, tag_max, TextScale::Meta), TextScale::Meta,
                       active ? ui_v4::kInk2 : ui_v4::kInk3);

        car_icons_.draw(app, label, {r.right() - pad_r, r.y + 2.5f, 36.0f, 17.5f, u8(active ? 255 : 228)});

        const float tab_h = Ui::text_scaled_height(TextScale::Tab);
        const float meta_h = Ui::text_scaled_height(TextScale::Meta);
        const float text_w = std::max(24.0f, r.w - pad_l - pad_r);
        const float meta_y = r.bottom() - pad_bot - meta_h;

        const std::string display_name = car ? car->name : label;
        std::vector<std::string> lines = Ui::wrap_scaled(display_name, text_w, TextScale::Tab);
        if (lines.empty()) lines.push_back(display_name);
        if (lines.size() > 2) {
            lines.resize(2);
            lines[1] = Ui::clip_scaled(lines[1], text_w, TextScale::Tab);
        }
        const float line_step = tab_h + 1.8f;
        const float block_h = float(lines.size()) * tab_h + (lines.size() > 1 ? 1.8f : 0.0f);
        const float name_y = std::floor(meta_y - 2.5f - block_h);
        for (size_t li = 0; li < lines.size(); ++li) {
            ui.text_scaled(r.x + pad_l, name_y + float(li) * line_step, lines[li], TextScale::Tab, ui_v4::kInk1);
        }

        const CarSpecs& sp = specs_of(label);
        const int yr = sp.year.value_or(car ? car->year : 0);
        std::string meta_txt;
        if (yr >= 1880 && yr <= 2100) meta_txt = std::to_string(yr);
        if (real_paints) {
            const int pc = int(paints.size());
            if (!meta_txt.empty()) meta_txt += " · ";
            meta_txt += std::to_string(pc) + (pc == 1 ? tr(pt, " pintura", " paint") : tr(pt, " pinturas", " paints"));
        } else {
            const std::string pwr = sp.power_text(pt);
            if (!pwr.empty() && pwr != "\xE2\x80\x94") {
                if (!meta_txt.empty()) meta_txt += " · ";
                meta_txt += pwr;
            }
        }
        ui.text_scaled(r.x + pad_l, meta_y, Ui::clip_scaled(meta_txt, text_w, TextScale::Meta),
                       TextScale::Meta, active ? ui_v4::kInk2 : ui_v4::kInk3);
    }

    void render_launch_bar(Ui& ui, bool pt, const CarouselWindow& win, const HoverCursor& cursor) {
        const float bar_y = 304.0f;
        const float x0 = ui_v4::kMarginX;
        const float x1 = ui.width() - ui_v4::kMarginX;
        ui.fill(x0, bar_y, x1 - x0, 1.0f, ui_v4::kHair2);

        const float meta_h = Ui::text_scaled_height(TextScale::Meta);
        const float tab_h = Ui::text_scaled_height(TextScale::Tab);
        const float knob_y = bar_y + 8.0f;
        const float knob_h = 28.0f;

        const int most = std::max(0, fast_field_size(custom_.course) - 1);
        const int opp_n = std::clamp(int(custom_.opponents.size()), 0, most);
        const bool solo = (opp_n == 0 || most <= 0);

        const std::string opp_val = solo ? std::string("0 (Time Trial)") : std::to_string(opp_n);
        const std::string laps_val = solo ? std::string(tr(pt, "Ilimitado", "Unlimited"))
                                          : (std::to_string(custom_.laps) + (custom_.laps == 1 ? tr(pt, " volta", " lap") : tr(pt, " voltas", " laps")));
        const std::string gear_val = manual_ ? std::string("Manual") : std::string(tr(pt, "Automático", "Automatic"));

        float kx = x0;
        auto draw_knob = [&](int slot, std::string_view k_lbl, const std::string& v_lbl, bool locked, UiRect& out_r) {
            const float kw = std::max(Ui::text_scaled_width(k_lbl, TextScale::Meta),
                                      Ui::text_scaled_width(v_lbl, TextScale::Tab)) + 12.0f;
            const UiRect r{kx, knob_y, std::ceil(kw), knob_h};
            out_r = r;
            const bool focused = (!locked && focus_zone_ == FocusZone::LaunchBar && launch_focus_ == slot);
            const bool hov = (!locked && cursor.over(r));
            if (focused) {
                ui.fill_round(r.x, r.y, r.w, r.h, ui_v4::kRadius, ui_v4::kRowFocus);
                ui.fill(r.x, r.y, r.w, 2.0f, ui_v4::kGtRed);
            } else if (hov) {
                ui.fill_round(r.x, r.y, r.w, r.h, ui_v4::kRadius, ui_v4::kRowHover);
            }
            const Color kc = locked ? Color{155, 167, 188, 155} : ui_v4::kInk3;
            const Color vc = locked ? Color{203, 212, 226, 165} : ui_v4::kInk1;
            ui.text_scaled(r.x + 5.0f, r.y + 4.0f, k_lbl, TextScale::Meta, kc);
            ui.text_scaled(r.x + 5.0f, r.y + 4.0f + meta_h + 2.0f, v_lbl, TextScale::Tab, vc);
            kx = r.right() + 10.0f;
        };

        draw_knob(0, tr(pt, "OPONENTES", "OPPONENTS"), opp_val, most <= 0, hits_.knob_opp);
        draw_knob(1, tr(pt, "VOLTAS", "LAPS"), laps_val, solo, hits_.knob_laps);
        draw_knob(2, tr(pt, "CÂMBIO", "GEARBOX"), gear_val, false, hits_.knob_gear);

        ui.fill(kx, knob_y + 4.0f, 1.0f, knob_h - 8.0f, ui_v4::kHair1);
        const std::string counter = win.visible > 0
                                        ? (std::to_string(win.start + 1) + "\xE2\x80\x93" + std::to_string(win.start + win.visible) + " / " + std::to_string(win.total))
                                        : "0 / 0";
        ui.text_scaled(kx + 8.0f, std::floor(knob_y + (knob_h - meta_h) * 0.5f), counter, TextScale::Meta, ui_v4::kInk3);

        const char* cta_lbl = tr(pt, "IR PARA PISTA", "GO TO TRACK");
        const float cta_w = std::max(98.0f, std::ceil(Ui::text_scaled_width(cta_lbl, TextScale::Tab)) + 34.0f);
        const float cta_y = bar_y + 9.0f;
        hits_.race_btn = {std::floor(x1 - cta_w), cta_y, cta_w, ui_v4::kBtnRaceH};
        const bool cta_focused = (focus_zone_ == FocusZone::LaunchBar && launch_focus_ == 3);
        ui_v4::draw_btn_race(ui, hits_.race_btn, cta_lbl, cta_focused, cursor.over(hits_.race_btn), false);

        const float pair_right = hits_.race_btn.x - 10.0f;
        const float pair_avail = std::max(40.0f, pair_right - (kx + 56.0f));
        if (pair_avail >= 48.0f) {
            const std::string pair_track = Ui::clip_scaled(upper_utf8(course_name(custom_.course)), pair_avail, TextScale::Tab);
            const std::string pair_car = Ui::clip_scaled(cars_->name(custom_.car.label), pair_avail, TextScale::Meta);
            const float py = std::floor(cta_y + (ui_v4::kBtnRaceH - (tab_h + 2.0f + meta_h)) * 0.5f);
            ui.text_scaled_right(pair_right, py, pair_track, TextScale::Tab, ui_v4::kInk1);
            ui.text_scaled_right(pair_right, py + tab_h + 2.0f, pair_car, TextScale::Meta, ui_v4::kInk2);
        }
    }

    // ---- The events ----------------------------------------------------------------------------------------------------
    // Gran Turismo 4 Prologue: its arcade's courses and cars (the configuration script's main::prologue ArcadeCourseList and
    // ArcadeCarList), the race as its arcade's setupRace sets it up.
    void read_prologue(App& app) {
        probe_ = new_menus(app);
        script::Vm& vm = probe_->vm();
        std::map<std::string, std::string> names;
        for (const db::CourseEntry& c : app.db()->courses())
            if (!c.name.empty() && latin_text(c.name)) names[c.label] = c.name;
        Category cat{"Single Race", "Arcade", {}};
        if (const std::vector<Value>* crs = vm.attribute(vm.lookup("main::prologue::ArcadeCourseList"), "crs_list").items())
            for (const Value& c : *crs) {
                QuickEvent q;
                q.kind = Kind::Arcade, q.course = vm.attribute(c, "code").to_string();
                if (q.course.empty() || !app.vfs()->exists("crs/" + q.course)) continue;
                std::string name = names.count(q.course) ? names[q.course] : q.course; // (the label, where the disc's name is not Latin)
                if (!name.empty()) name[0] = char(std::toupper(static_cast<unsigned char>(name[0])));
                q.id = "arcade:" + q.course, q.name = q.course_name = name;
                q.grid = std::max(1, int(vm.attribute(c, "max_entry").as_float()));
                prologue_dirt_[q.course] = vm.attribute(c, "is_dirt").truthy();
                cat.events.push_back(events_.size());
                events_.push_back(std::move(q));
            }
        if (const std::vector<Value>* cars = vm.attribute(vm.lookup("main::prologue::ArcadeCarList"), "car_list").items())
            for (const Value& c : *cars) prologue_races_[vm.attribute(c, "car_code").to_string()] = vm.attribute(c, "race_code").to_string();
        if (!cat.events.empty()) categories_.push_back(std::move(cat));
        LOG_INFO("Quick race: Prologue's arcade, %zu courses, %zu cars", events_.size(), prologue_races_.size());
    }

    void read_events(App& app) {
        gt3r::Vfs* vfs = app.vfs();
        const auto read = [vfs](const std::string& path) { return vfs->read(path); };
        menu::SaveEditor editor(read, menus_config(app));
        editor.start(menu::GameState{});
        const db::RaceEvents rows(*app.db(), read);
        const std::string region = app.disc() ? app.disc()->info().region : std::string("us");
        std::map<std::string, std::string> course_names;
        // (names the app's pages cannot show, the Japanese disc's, are made of the database's American names or the labels)
        for (const menu::SaveEditor::Course& c : editor.courses())
            if (latin_text(c.name)) course_names[c.label] = c.name;
        for (const db::CourseEntry& c : app.db()->courses())
            if (!course_names.count(c.label) && !c.name.empty() && latin_text(c.name)) course_names[c.label] = c.name;
        const auto course_name = [&](const std::string& label) {
            const auto it = course_names.find(label);
            return it != course_names.end() ? it->second : label;
        };
        const auto row = [&](const std::string& label) -> std::optional<db::RaceEvent> {
            for (const std::string& l : db::race_labels(label, region))
                if (std::optional<db::RaceEvent> e = rows.event(l)) return e;
            return std::nullopt;
        };
        const auto has_course = [&](const std::string& label) {
            return app.vfs()->exists("crs/" + label) || (app.db() && app.db()->mod_course(label) != nullptr);
        };
        const auto add = [&](Category& cat, QuickEvent q) {
            if (const std::optional<db::RaceEvent> e = row(q.race)) {
                q.course = e->course, q.laps = e->laps, q.grid = e->grid;
                if (q.course_name.empty() || !latin_text(q.course_name)) q.course_name = course_name(e->course);
            }
            if (!latin_text(q.name)) q.name = cat.title + " " + std::to_string(cat.events.size() + 1) + ": " + q.course_name;
            if (q.course.empty() || !has_course(q.course)) return; // (an event without a course of the disc's)
            cat.events.push_back(events_.size());
            events_.push_back(std::move(q));
        };
        // Gran Turismo mode's event lists, each race of an event.
        for (const menu::SaveEditor::EventList& l : editor.events()) {
            Category cat{latin_text(l.title) ? l.title : "Events " + std::to_string(categories_.size() + 1), "Gran Turismo mode", {}};
            for (const menu::SaveEditor::Event& e : l.events)
                for (size_t r = 0; r < e.races.size(); ++r) {
                    QuickEvent q;
                    q.kind = Kind::Event, q.race = q.id = e.races[r].label, q.course_name = e.races[r].name;
                    q.name = e.races.size() > 1 ? e.name + " " + std::to_string(r + 1) + ": " + e.races[r].name : e.name;
                    add(cat, std::move(q));
                }
            if (!cat.events.empty()) categories_.push_back(std::move(cat));
        }
        // The license tests.
        for (const menu::SaveEditor::License& l : editor.licenses()) {
            std::string license = l.name;
            if (!latin_text(license)) { // ("l0b" .. : the license's letters)
                license = l.category.size() > 2 ? l.category.substr(2) : l.category;
                for (char& ch : license) ch = char(std::toupper(static_cast<unsigned char>(ch)));
                license += " License";
            }
            Category cat{license, "License tests", {}};
            for (const menu::SaveEditor::LicenseTest& t : l.tests) {
                QuickEvent q;
                q.kind = Kind::License, q.race = t.label, q.id = "license:" + t.label, q.name = t.name;
                add(cat, std::move(q));
            }
            if (!cat.events.empty()) categories_.push_back(std::move(cat));
        }
        // The missions.
        {
            Category cat{"Missions", "Missions", {}};
            for (const menu::SaveEditor::Mission& m : editor.missions()) {
                QuickEvent q;
                q.kind = Kind::Mission, q.race = m.label, q.id = "mission:" + m.label, q.name = m.name;
                add(cat, std::move(q));
            }
            if (!cat.events.empty()) categories_.push_back(std::move(cat));
        }
        // Arcade's single race: every course of the disc's lists that has a course file.
        {
            Category cat{"Single Race", "Arcade", {}};
            std::set<std::string> seen;
            for (const menu::SaveEditor::Course& c : editor.courses()) {
                if (!seen.insert(c.label).second || !has_course(c.label)) continue;
                QuickEvent q;
                q.kind = Kind::Arcade, q.id = "arcade:" + c.label, q.course = c.label, q.name = q.course_name = course_name(c.label);
                cat.events.push_back(events_.size());
                events_.push_back(std::move(q));
            }
            // Custom tracks from mods/<id>/courses/*.ini
            if (app.db())
                for (const std::string& label : app.db()->mod_courses().labels()) {
                    if (!seen.insert(label).second) continue;
                    const db::ModCourseDef* mc = app.db()->mod_course(label);
                    QuickEvent q;
                    q.kind = Kind::Arcade, q.id = "arcade:" + label, q.course = label;
                    q.name = q.course_name = mc && !mc->name.empty() ? mc->name : label;
                    cat.events.push_back(events_.size());
                    events_.push_back(std::move(q));
                }
            if (!cat.events.empty()) categories_.push_back(std::move(cat));
        }
        LOG_INFO("Quick race: %zu events in %zu lists", events_.size(), categories_.size());
    }

    // ---- Mods AC (tracks & cars) ---------------------------------------------------------------------------------------
    void collect_mods(App& app) {
        mod_courses_.clear(), mod_course_set_.clear();
        mod_cars_.clear(), mod_car_set_.clear();
        db::SpecDb* sdb = app.db();
        if (!sdb) return;
        for (const std::string& label : sdb->mod_courses().labels()) {
            if (mod_course_set_.insert(label).second) mod_courses_.push_back(label);
        }
        std::sort(mod_courses_.begin(), mod_courses_.end(), [this](const std::string& a, const std::string& b) {
            return course_name(a) < course_name(b);
        });
        for (const std::string& label : sdb->mod_cars().labels()) {
            if (cars_->find(label) && mod_car_set_.insert(label).second) mod_cars_.push_back(label);
        }
        std::sort(mod_cars_.begin(), mod_cars_.end(), [this](const std::string& a, const std::string& b) {
            return cars_->name(a) < cars_->name(b);
        });
    }
    bool is_mod_course(const std::string& label) const { return mod_course_set_.count(label) > 0; }
    bool is_mod_car(const std::string& label) const { return mod_car_set_.count(label) > 0; }
    std::string mods_summary(bool pt) const {
        const size_t t = mod_courses_.size(), c = mod_cars_.size();
        if (t > 0 && c > 0)
            return std::to_string(t) + (t == 1 ? tr(pt, " pista · ", " track · ") : tr(pt, " pistas · ", " tracks · ")) +
                   std::to_string(c) + (c == 1 ? tr(pt, " carro", " car") : tr(pt, " carros", " cars"));
        if (t > 0) return std::to_string(t) + (t == 1 ? tr(pt, " pista AC", " AC track") : tr(pt, " pistas AC", " AC tracks"));
        if (c > 0) return std::to_string(c) + (c == 1 ? tr(pt, " carro AC", " AC car") : tr(pt, " carros AC", " AC cars"));
        return tr(pt, "Solo · 0 oponentes", "Solo · 0 opponents");
    }

    // ---- Classic GT4 event pages (Top / List / Setup) ------------------------------------------------------------------
    std::string title(const Page& p, bool pt) const {
        if (p.kind == Page::List) return categories_[p.category].group + ": " + categories_[p.category].title;
        if (p.kind == Page::Setup && event_ >= 0) return events_[size_t(event_)].name;
        return tr(pt, "Escolha um evento", "Choose an event");
    }
    const QuickEvent* shown_event(const Page& p) const {
        if (p.kind == Page::Setup) return event_ >= 0 ? &events_[size_t(event_)] : nullptr;
        if (p.kind == Page::List) {
            const std::vector<size_t>& list = categories_[p.category].events;
            if (p.rows.selected >= 0 && p.rows.selected < int(list.size())) return &events_[list[size_t(p.rows.selected)]];
        }
        return nullptr;
    }

    void build(Page& p) {
        const bool pt = ui_pt(app_.config());
        PageRows& r = p.rows;
        r.rows.clear();
        if (p.kind == Page::Top) {
            if (!prologue_) {
                r.heading(tr(pt, "Pistas & Carros AC", "AC Tracks & Cars"));
                r.action(tr(pt, "Time Trial VR · Mods AC", "VR Time Trial · AC Mods"), mods_summary(pt),
                         tr(pt, "correr solo com mods AC", "solo time trial with AC mods"),
                         [this] { go_ = [this] { open_mods_time_trial(); }; });
                r.heading(tr(pt, "Corrida personalizada", "Custom race"));
                r.action(tr(pt, "Corrida personalizada", "Custom race"), custom_.name.empty() ? course_name(custom_.course) : custom_.name,
                         tr(pt, "configurar", "set it up"), [this] {
                    go_ = [this] { open_custom(); };
                });
            }
            for (size_t i = 0; i < saved_.size() && !prologue_; ++i) {
                PageRow& row = r.action(saved_[i].name, course_name(saved_[i].course), tr(pt, "configurar", "set it up"), [this, i] {
                    go_ = [this, i] { custom_ = saved_[i], open_custom(); };
                });
                row.other = [this, i] { go_ = [this, i] { remove_saved(i); }; }, row.other_hint = tr(pt, "apagar", "delete it");
            }
            if (event_ >= 0) r.action(tr(pt, "Último evento", "Last event"), events_[size_t(event_)].name, tr(pt, "configurar", "set it up"), [this] { go_ = [this] { open_setup(); }; });
            std::string group = prologue_ ? std::string() : std::string("Custom race");
            for (size_t i = 0; i < categories_.size(); ++i) {
                if (categories_[i].group != group) r.heading(group = categories_[i].group);
                r.action(categories_[i].title, std::to_string(categories_[i].events.size()), tr(pt, "ver eventos", "list its events"), [this, i] {
                    go_ = [this, i] {
                        Page n{Page::List, i, {}};
                        const std::vector<size_t>& list = categories_[i].events;
                        for (size_t k = 0; k < list.size(); ++k)
                            if (int(list[k]) == event_) n.rows.selected = int(k), n.rows.scroll.first = std::max(0, int(k) - 8);
                        pages_.push_back(std::move(n));
                    };
                });
            }
            return;
        }
        if (p.kind == Page::List) {
            for (size_t k : categories_[p.category].events) {
                const QuickEvent& e = events_[k];
                r.action(e.name, e.kind == Kind::Arcade || e.name.find(e.course_name) != std::string::npos ? std::string() : e.course_name, tr(pt, "configurar", "set it up"), [this, k] {
                    go_ = [this, k] { event_ = int(k), open_setup(); };
                });
            }
            return;
        }
        // The setup.
        if (event_ < 0) return;
        const QuickEvent& e = events_[size_t(event_)];
        r.info("Course", e.course_name);
        r.action("Car", cars_->name(car_.label), "choose another", [this] {
            go_ = [this] {
                CarPickerOptions o;
                o.title = "QUICK RACE: YOUR CAR", o.now = car_;
                if (prologue_) o.allowed = [this](const CarCatalog::Car& c) { return prologue_races_.count(c.label) > 0; }; // (its arcade's cars)
                app_.push(make_car_picker(app_, cars_, o, [this](const PickedCar& c) { car_ = c, keep(); }));
            };
        });
        {
            const std::vector<CarCatalog::Paint>& paints = cars_->paints(car_.label);
            std::vector<std::string> names;
            for (const CarCatalog::Paint& c : paints) names.push_back(c.name);
            r.choice("Color", names, size_t(std::clamp(car_.paint, 0, int(names.size()) - 1)), [this](size_t i) { car_.paint = int(i), keep(); });
        }
        r.choice("Transmission", {"Automatic", "Manual"}, manual_ ? 1 : 0, [this](size_t i) { manual_ = i == 1, keep(); });
        if (e.kind == Kind::Arcade && prologue_) {
            r.choice("Difficulty", {"1", "2", "3"}, size_t(std::clamp(level_, 0, 2)), [this](size_t i) { level_ = int(i), keep(); });
            std::vector<std::string> laps{"The race's"};
            for (int n = 1; n <= 99; ++n) laps.push_back(std::to_string(n));
            r.choice("Laps", laps, size_t(laps_), [this](size_t i) { laps_ = int(i), keep(); });
        } else if (e.kind == Kind::Arcade) {
            // The difficulty as Arcade's slider has it: -1 .. 1 for a car with races of its own on this kind of course, else -10 .. 10.
            const int lo = arcade_has_races() ? -1 : -10, hi = -lo;
            std::vector<std::string> names;
            for (int v = lo; v <= hi; ++v) names.push_back(v > 0 ? "+" + std::to_string(v) : std::to_string(v));
            r.choice("Difficulty", names, size_t(std::clamp(level_, lo, hi) - lo), [this, lo](size_t i) { level_ = int(i) + lo, keep(); });
            std::vector<std::string> laps{"Your option's"};
            for (int n = 1; n <= 99; ++n) laps.push_back(std::to_string(n));
            r.choice("Laps", laps, size_t(laps_), [this](size_t i) { laps_ = int(i), keep(); });
        } else if (e.kind == Kind::License) {
            r.choice("Run", {"The test", "A free run on its course"}, free_run_ ? 1 : 0, [this](size_t i) { free_run_ = i == 1, keep(); });
        } else {
            if (e.laps > 0) r.info("Laps", std::to_string(e.laps));
            if (e.grid > 1) r.info("Opponents", std::to_string(e.grid - 1));
        }
        r.action("Start", "", "start the race", [this] { go_ = [this] { start(app_); }; });
    }

    // ---- The custom race ------------------------------------------------------------------------------------------------
    void ensure_course_list() {
        if (!course_list_.empty()) return;
        for (const QuickEvent& e : events_)
            if (e.kind == Kind::Arcade) course_list_.push_back(e.course);
        native_courses_.clear();
        for (const std::string& c : course_list_)
            if (!is_mod_course(c)) native_courses_.push_back(c);
    }
    void open_mods_time_trial() {
        ensure_course_list();
        custom_.opponents.clear();
        custom_.opponents_explicit = true;
        if (!mod_courses_.empty() && !is_mod_course(custom_.course)) custom_.course = mod_courses_.front();
        if (!mod_cars_.empty() && !is_mod_car(custom_.car.label)) custom_.car = {mod_cars_.front(), 0};
        if (custom_.course.empty() && !course_list_.empty()) custom_.course = course_list_.front();
        if (!cars_->find(custom_.car.label)) custom_.car = car_;
        fit_field();
        stage_tab_ = StageTab::Track;
        focus_zone_ = FocusZone::Carousel;
        track_filter_ = 0;
        car_filter_ = 0;
        track_win_start_ = 0;
        car_win_start_ = 0;
        track_win_anchor_ = true;
        car_win_anchor_ = true;
        stage_framing_snapped_ = false;
        course_settle_timer_ = 0.0;
        settled_course_.clear();
        pages_.push_back({Page::Custom});
        keep_custom();
    }
    void open_custom(StageTab initial_tab = StageTab::Track) {
        ensure_course_list();
        if (custom_.course.empty() && !course_list_.empty())
            custom_.course = !mod_courses_.empty() ? mod_courses_.front() : course_list_.front();
        if (!cars_->find(custom_.car.label)) custom_.car = car_;
        fit_field();
        if (!custom_.opponents_explicit && custom_.opponents.empty() && field_size(custom_.course) > 1) fill_like_arcade(std::min(5, field_size(custom_.course) - 1));
        stage_tab_ = initial_tab;
        focus_zone_ = FocusZone::Carousel;
        track_filter_ = 0;
        car_filter_ = 0;
        track_win_start_ = 0;
        car_win_start_ = 0;
        track_win_anchor_ = true;
        car_win_anchor_ = true;
        stage_framing_snapped_ = false;
        course_settle_timer_ = 0.0;
        settled_course_.clear();
        pages_.push_back({Page::Custom});
        keep_custom();
    }
    std::string course_name(const std::string& label) const {
        for (const QuickEvent& e : events_)
            if (e.kind == Kind::Arcade && e.course == label) return e.course_name;
        return label;
    }
    // The course's most cars (MCourseData.GetMaxCarNum: COURSE +0x11), the player's included.
    int field_size(const std::string& course) {
        if (course.empty()) return 1;
        if (const auto it = fields_.find(course); it != fields_.end()) return it->second;
        int n = 1;
        try {
            if (!probe_) probe_ = new_menus(app_);
            script::Vm& vm = probe_->vm();
            n = std::max(1, int(call(vm, "main::menu::MCourseData::GetMaxCarNum", {Value::string(course)}).as_float()));
        } catch (const std::exception& e) {
            LOG_WARN("Quick race: the course's field: %s", e.what());
        }
        return fields_[course] = n;
    }
    void fit_field() {
        const int most = field_size(custom_.course) - 1;
        if (int(custom_.opponents.size()) > most) custom_.opponents.resize(size_t(std::max(0, most)));
        if (custom_.place > int(custom_.opponents.size())) custom_.place = -1;
    }
    // `count` opponents as Arcade draws them for the player's car on the course at Arcade's level (GameRoot.set_enemy_cars in
    // Arcade's own script: MCarData.PickUpEnemyCars around the car's evaluation); places past what it drew keep their cars.
    void fill_like_arcade(int count) {
        try {
            if (!probe_) probe_ = new_menus(app_);
            menu::Runtime& rt = *probe_;
            if (!probe_arcade_) rt.start_project("arcade"), probe_arcade_ = true;
            script::Vm& vm = rt.vm();
            const auto set = [&](const char* module, const char* name, const Value& v) {
                if (std::shared_ptr<script::Reference> m = vm.member(vm.lookup(module), name)) m->set(vm, v);
            };
            menu::RaceRequest& q = rt.game().race;
            set("ArcadeProject::CourseRoot", "current_crs", Value::string(custom_.course));
            set("ArcadeProject::CarRoot", "current_car", Value::string(custom_.car.label));
            set("ArcadeProject::CarRoot", "current_col", Value::integer(custom_.car.paint));
            set("ArcadeProject::GameRoot", "current_game", Value::string("SingleRace"));
            q.course = custom_.course, q.car = custom_.car.label, q.paint = custom_.car.paint, q.enemy_level = std::clamp(fill_level_, -10, 10);
            q.difficulty = "NORMAL", q.overwrite_enemy_num = 0, q.max_entry = count + 1, q.entries.clear(), q.entry_paints.clear();
            call(vm, "ArcadeProject::GameRoot::set_enemy_cars", {Value::string(custom_.course)});
            std::vector<PickedCar> drawn;
            for (int i = 1; i <= q.overwrite_enemy_num && i < int(q.entries.size()); ++i)
                if (!q.entries[size_t(i)].empty()) drawn.push_back({q.entries[size_t(i)], i < int(q.entry_paints.size()) ? q.entry_paints[size_t(i)] : 0});
            if (drawn.empty()) {
                error_ = "Arcade draws no opponents for this car: choose them one by one.";
                return;
            }
            std::vector<PickedCar> out = drawn;
            for (size_t k = out.size(); k < size_t(count) && k < custom_.opponents.size(); ++k) out.push_back(custom_.opponents[k]);
            while (int(out.size()) < count) out.push_back(drawn[out.size() % drawn.size()]);
            custom_.opponents = out;
        } catch (const std::exception& e) {
            error_ = std::string("Arcade's draw failed: ") + e.what();
            LOG_WARN("Quick race: %s", error_.c_str());
        }
    }
    void keep_custom() {
        custom_.write(app_.config(), kCustomSection);
        keep();
    }
    void read_saved() {
        saved_.clear();
        for (int n = 1; n < 1000; ++n) {
            const std::string section = kSavedSection + std::to_string(n);
            if (!app_.config().find(section)) break;
            CustomRace c;
            c.read(app_.config(), section);
            if (!c.name.empty()) saved_.push_back(std::move(c));
        }
    }
    void write_saved() {
        std::vector<gt3r::IniDocument::Section>& all = app_.config().sections();
        all.erase(std::remove_if(all.begin(), all.end(), [](const gt3r::IniDocument::Section& s) { return s.name.rfind(kSavedSection, 0) == 0; }), all.end());
        for (size_t i = 0; i < saved_.size(); ++i) saved_[i].write(app_.config(), kSavedSection + std::to_string(i + 1));
        app_.save_config();
    }
    void save_as(const std::string& name) {
        custom_.name = name;
        bool replaced = false;
        for (CustomRace& c : saved_)
            if (c.name == name) c = custom_, replaced = true; // (the same name replaces it)
        if (!replaced) saved_.push_back(custom_);
        write_saved(), keep_custom();
    }
    void remove_saved(size_t i) {
        if (i >= saved_.size()) return;
        if (custom_.name == saved_[i].name) custom_.name.clear(), keep_custom();
        saved_.erase(saved_.begin() + long(i));
        write_saved();
    }
    void ask_name() {
        typed_text_ = custom_.name, typed_ = gt3r::TextKeyboard::Result::None;
        typing_ = true, typing_started_ = false;
        if (!Ui::prompts_keyboard()) keys_.open("Name of this race", "Save", true);
    }
    void edit(App& app) {
        if (!typing_started_) {
            typing_started_ = true;
            window_ = SDL_GetRenderWindow(app.renderer());
            if (window_) SDL_StartTextInput(window_);
            return; // (the press that opened it is not its first key)
        }
        gt3r::TextKeyboard::Result r = std::exchange(typed_, gt3r::TextKeyboard::Result::None);
        if (keys_.is_open())
            if (const gt3r::TextKeyboard::Result pressed = keys_.update(app.menu(), {}, typed_text_); pressed != gt3r::TextKeyboard::Result::None) r = pressed;
        if (r == gt3r::TextKeyboard::Result::None) return;
        typing_ = false;
        keys_.close();
        if (window_) SDL_StopTextInput(window_), window_ = nullptr;
        const std::string t(gt3r::trim(typed_text_));
        if (r == gt3r::TextKeyboard::Result::Done && !t.empty()) save_as(t);
    }

    // Arcade's single race (its race row sample_entry_6: its start, tires and drivers) with the custom race's cars and places.
    void start_custom(App& app) {
        if (custom_.course.empty() || !cars_->find(custom_.car.label)) return;
        release_stage();
        app.course_ahead().want(app.vfs(), app.gpu(), custom_.course);
        try {
            std::unique_ptr<menu::Runtime> rt = new_menus(app);
            rt->start_project("arcade");
            menu::GameState& g = rt->game();
            menu::RaceRequest& q = g.race;
            q = menu::RaceRequest{};
            const int most = std::max(0, field_size(custom_.course) - 1);
            const int n = std::min(int(custom_.opponents.size()), most);
            const bool time_trial = n == 0;
            q.sequence = time_trial ? "time_trial" : "single_race";
            q.race = "sample_entry_6", q.course = custom_.course;
            q.laps = time_trial ? 0 : std::clamp(custom_.laps, 1, kMaxLaps);
            q.car = custom_.car.label, q.paint = custom_.car.paint, q.manual = manual_ ? 1 : 0, q.garage_slot = -1;
            q.assist_asm = g.option_int("assist_asm", 0), q.assist_tcs = g.option_int("assist_tcs", 0);
            q.max_entry = n + 1, q.overwrite_enemy_num = 0;
            script::Vm& vm = rt->vm();
            const Value game = vm.lookup("main::game");
            const Value shift = vm.lookup("main::menu::MCarData::ShiftCarCode");
            // The entry table as Arcade's doGame leaves it: every entry through ShiftCarCode (the dirt and snow versions).
            for (int i = 0; i <= n; ++i) {
                const PickedCar& c = i == 0 ? custom_.car : custom_.opponents[size_t(i - 1)];
                Value car = Value::string(c.label);
                try {
                    const Value shifted = call(vm, shift, {Value::string(c.label), Value::string(custom_.course)});
                    if (!shifted.as_string().empty()) car = shifted;
                } catch (const std::exception&) {
                }
                call(vm, vm.attribute(game, "setEntryCarCode"), {Value::integer(i), car, Value::integer(c.paint)});
            }
            q.overwrite_enemy_num = n;
            bool loose = false;
            try {
                const Value type = call(vm, "main::menu::MCourseData::GetType", {Value::string(custom_.course)});
                loose = type.as_string() == "dirt" || type.as_string() == "snow";
            } catch (const std::exception&) {
            }
            bool normal = true;
            try {
                normal = call(vm, "main::menu::MCarData::IsTireNormal", {Value::string(custom_.car.label)}).truthy();
            } catch (const std::exception&) {
            }
            q.tire = loose ? 11 : normal ? 4 : 1 + 6;
            g.major_menu_project = "arcade", g.next_sequence = q.sequence, g.next_menu_project = "arcade";
            g.options["automatic_gear"] = s32(manual_ ? 0 : 1);
            menu::start_quick_work(*rt, q);
            RaceStart s;
            s.course = q.course, s.car = q.car, s.paint = q.paint, s.cars = n + 1, s.laps = q.laps;
            s.menus = rt.get(), s.sequence = q.sequence;
            custom_.place = std::min(custom_.place, n);
            s.grid_slots = time_trial ? std::vector<int>{0} : custom_.grid_slots();
            LOG_INFO("Quick race: custom %s at %s, %d laps, %s and %d opponents, the player %d", time_trial ? "time trial" : "race", q.course.c_str(), q.laps, q.car.c_str(), n, s.grid_slots[0] + 1);
            std::unique_ptr<Screen> race = make_race_screen(app, s);
            race_menus_ = std::move(rt);
            error_.clear();
            app.push(std::move(race));
        } catch (const std::exception& ex) {
            error_ = std::string("The race could not be started: ") + ex.what();
            LOG_WARN("Quick race: %s", error_.c_str());
        }
    }

    void open_setup() {
        Page n{Page::Setup, 0, {}};
        pages_.push_back(std::move(n));
        keep();
    }

    void keep() {
        gt3r::IniDocument& c = app_.config();
        if (event_ >= 0) c.set(kSection, "event", events_[size_t(event_)].id);
        c.set(kSection, "car", car_.label), c.set(kSection, "paint", std::to_string(car_.paint));
        c.set(kSection, "mt", manual_ ? "1" : "0"), c.set(kSection, "level", std::to_string(level_)), c.set(kSection, "laps", std::to_string(laps_));
        c.set(kSection, "run", free_run_ ? "free" : "test");
        app_.save_config();
    }

    // ---- The race ------------------------------------------------------------------------------------------------------
    std::unique_ptr<menu::Runtime> new_menus(App& app) {
        gt3r::Vfs* vfs = app.vfs();
        auto rt = std::make_unique<menu::Runtime>([vfs](const std::string& path) { return vfs->read(path); }, menus_config(app));
        rt->boot();
        menu::hold_every_license(*rt); // (nothing to unlock: an event that asks for a license offers A-spec)
        // The player's options (the view, the units, the sound's volumes) as the data folder keeps them, read only.
        if (std::FILE* f = std::fopen((app.save_dir() + "/gt4r-options.txt").c_str(), "rb")) {
            std::string t;
            char buf[4096];
            for (size_t n; (n = std::fread(buf, 1, sizeof buf, f)) > 0;) t.append(buf, n);
            std::fclose(f);
            rt->game().options_from_text(t);
        }
        // The first view: the one the last race was left in ([cameras] last_view, kept by every race), as in the player's game.
        if (const std::string last = app.config().get("cameras", "last_view").value_or(""); !last.empty())
            rt->game().options["view_type"] = std::string(race::DriveCamera::option(std::atoi(last.c_str())));
        return rt;
    }

    // Arcade's car has races of its own on the course's kind (MCarData.GetRaceCode, ARCADEINFO_NORMAL).
    bool arcade_has_races() {
        if (event_ < 0 || events_[size_t(event_)].kind != Kind::Arcade) return false;
        const std::string key = car_.label + "@" + events_[size_t(event_)].course;
        if (const auto it = has_races_.find(key); it != has_races_.end()) return it->second;
        bool has = false;
        try {
            if (!probe_) probe_ = new_menus(app_);
            script::Vm& vm = probe_->vm();
            const Value type = call(vm, "main::menu::MCourseData::GetType", {Value::string(events_[size_t(event_)].course)});
            const int kind = type.as_string() == "wet" ? 1 : type.as_string() == "dirt" ? 2 : type.as_string() == "snow" ? 3 : 0;
            has = !call(vm, "main::menu::MCarData::GetRaceCode", {Value::string(car_.label), Value::integer(kind), Value::string("NORMAL")}).is_nil();
        } catch (const std::exception& e) {
            LOG_WARN("Quick race: the car's Arcade races: %s", e.what());
        }
        return has_races_[key] = has;
    }

    // Arcade's single race as GameRoot.doGame sets it up for "SingleRace", in Arcade's own script.
    void arcade_setup(menu::Runtime& rt, const QuickEvent& e) {
        menu::GameState& g = rt.game();
        menu::RaceRequest& q = g.race;
        rt.start_project("arcade");
        script::Vm& vm = rt.vm();
        const auto set = [&](const char* module, const char* name, const Value& v) {
            if (std::shared_ptr<script::Reference> m = vm.member(vm.lookup(module), name)) m->set(vm, v);
        };
        set("ArcadeProject::CourseRoot", "current_crs", Value::string(e.course));
        set("ArcadeProject::CarRoot", "current_car", Value::string(car_.label));
        set("ArcadeProject::CarRoot", "current_col", Value::integer(car_.paint));
        set("ArcadeProject::GameRoot", "current_game", Value::string("SingleRace"));
        q.course = e.course, q.car = car_.label, q.paint = car_.paint;
        if (arcade_has_races()) q.difficulty = level_ < 0 ? "EASY" : level_ > 0 ? "HARD" : "NORMAL";
        else q.enemy_level = std::clamp(level_, -10, 10);
        q.overwrite_enemy_num = 0;
        g.major_menu_project = "arcade", g.next_sequence = "single_race", g.next_menu_project = "arcade";
        // The field: the course's most cars, two for an open car of model type 2 (the open-top option's page is not asked).
        int max_entry = int(call(vm, "main::menu::MCourseData::GetMaxCarNum", {Value::string(e.course)}).as_float());
        if (call(vm, "main::menu::MCarData::GetOpenModelType", {Value::string(car_.label)}).as_float() == 2 && max_entry > 2) max_entry = 2;
        q.max_entry = std::max(1, max_entry);
        call(vm, "ArcadeProject::GameRoot::set_enemy_cars", {Value::string(e.course)});
        // Every entry through ShiftCarCode (the dirt and snow versions).
        const Value game = vm.lookup("main::game");
        const Value shift = vm.lookup("main::menu::MCarData::ShiftCarCode");
        for (int i = 0; i < q.overwrite_enemy_num + 1; ++i) {
            const Value got = call(vm, vm.attribute(game, "getEntryCarCode"), {Value::integer(i)});
            const std::vector<Value>* pair = got.items();
            if (!pair || pair->size() < 2) continue;
            const Value car = call(vm, shift, {(*pair)[0], Value::string(e.course)});
            call(vm, vm.attribute(game, "setEntryCarCode"), {Value::integer(i), car, (*pair)[1]});
        }
        if (laps_ > 0) q.laps = laps_;
        // The setting page's tire: on dirt 11, else its default (the fifth of the normal tires, the second of the racing ones).
        const Value type = call(vm, "main::menu::MCourseData::GetType", {Value::string(e.course)});
        const bool loose = type.as_string() == "dirt" || type.as_string() == "snow";
        const bool normal = call(vm, "main::menu::MCarData::IsTireNormal", {Value::string(car_.label)}).truthy();
        q.tire = loose ? 11 : normal ? 4 : 1 + 6;
    }

    // Prologue's arcade's setupRace: its dirt race on a dirt course (the car's dirt version), else the car's own race, "_h" or "_p"
    // after it at the second and third difficulty; the course's field.
    void prologue_setup(menu::Runtime& rt, const QuickEvent& e) {
        script::Vm& vm = rt.vm();
        menu::RaceRequest& q = rt.game().race;
        const bool dirt = prologue_dirt_[e.course];
        std::string race = dirt ? vm.lookup("main::prologue::DIRT_RACECODE").to_string() : prologue_races_[car_.label];
        const int level = std::clamp(level_, 0, 2);
        if (level == 1) race += "_h";
        if (level == 2) race += "_p";
        q.race = race, q.course = e.course, q.max_entry = e.grid, q.paint = car_.paint;
        const std::string car = dirt ? vm.lookup("main::prologue::DIRT_PREFIX").to_string() + car_.label : car_.label;
        vm.member(vm.lookup("main::game"), "car_code")->set(vm, Value::string(car)); // (the dirt version's row kept beside its car)
        rt.game().options["difficulty"] = s32(level);
        if (laps_ > 0) q.laps = laps_;
    }

    // The event's course read and built while the rest goes on; not a license test's or a mission's, which has its road section's
    // own cones.
    void build_ahead(App& app) {
        if (event_ < 0) return;
        const QuickEvent& e = events_[size_t(event_)];
        if (e.kind == Kind::Mission || (e.kind == Kind::License && !free_run_)) return;
        app.course_ahead().want(app.vfs(), app.gpu(), e.course);
    }

    void start(App& app) {
        if (event_ < 0) return;
        release_stage();
        build_ahead(app);
        const QuickEvent& e = events_[size_t(event_)];
        try {
            std::unique_ptr<menu::Runtime> rt = new_menus(app);
            menu::GameState& g = rt->game();
            menu::RaceRequest& q = g.race;
            q = menu::RaceRequest{};
            q.car = car_.label, q.paint = car_.paint, q.manual = manual_ ? 1 : 0, q.garage_slot = -1;
            q.assist_asm = g.option_int("assist_asm", 0), q.assist_tcs = g.option_int("assist_tcs", 0);
            std::string sequence;
            switch (e.kind) {
            case Kind::Event:
                // The event page's entry: the race's label, no course, no opponents of the scripts'.
                sequence = "solo_event", q.race = e.race, q.course = e.course, q.max_entry = e.grid > 0 ? e.grid : 6;
                break;
            case Kind::License:
                if (free_run_) sequence = "freerun", q.course = e.course, q.max_entry = 1;
                else sequence = "license", q.race = e.race, q.course = e.course, q.max_entry = std::max(1, e.grid);
                break;
            case Kind::Mission: sequence = "mission", q.race = e.race, q.course = e.course, q.max_entry = std::max(1, e.grid); break;
            case Kind::Arcade:
                sequence = "single_race";
                if (prologue_) prologue_setup(*rt, e);
                else arcade_setup(*rt, e);
                break;
            }
            q.sequence = sequence;
            g.next_sequence = sequence;
            g.options["automatic_gear"] = s32(manual_ ? 0 : 1); // (the gearbox a race of the menus reads)
            menu::start_quick_work(*rt, q);
            RaceStart s;
            s.course = q.course, s.car = q.car, s.paint = q.paint, s.cars = std::max(1, q.max_entry), s.laps = q.laps > 0 ? q.laps : 3;
            s.menus = rt.get(), s.sequence = sequence;
            LOG_INFO("Quick race: %s (%s) at %s with %s, paint %d, %d cars", e.name.c_str(), sequence.c_str(), q.course.c_str(), q.car.c_str(), q.paint, s.cars);
            std::unique_ptr<Screen> race = make_race_screen(app, s);
            race_menus_ = std::move(rt); // (they outlive the race screen: it runs its menus on them)
            error_.clear();
            app.push(std::move(race));
        } catch (const std::exception& ex) {
            error_ = std::string("The race could not be started: ") + ex.what();
            LOG_WARN("Quick race: %s", error_.c_str());
        }
    }

    void script_from_env() {
        const char* env = SDL_getenv("GT4R_QUICKRACE");
        if (!env) return;
        std::string page, save_name, tab;
        bool fill = false;
        for (std::string_view kv : gt3r::split(env, ',')) {
            const size_t eq = kv.find('=');
            const std::string k(gt3r::trim(kv.substr(0, eq))), v(eq == std::string_view::npos ? std::string() : std::string(gt3r::trim(kv.substr(eq + 1))));
            if (k == "event") {
                event_ = -1;
                for (size_t i = 0; i < events_.size(); ++i)
                    if (events_[i].id == v || events_[i].race == v) event_ = int(i);
                if (event_ < 0) {
                    std::string near;
                    for (const QuickEvent& e : events_)
                        if (e.id.find(v) != std::string::npos && near.size() < 400) near += " " + e.id;
                    LOG_WARN("Quick race: no event %s (%s)", v.c_str(), near.c_str());
                }
            } else if (k == "car") car_.label = v;
            else if (k == "paint") car_.paint = std::atoi(v.c_str());
            else if (k == "mt") manual_ = v != "0";
            else if (k == "level") level_ = std::atoi(v.c_str());
            else if (k == "laps") laps_ = std::clamp(std::atoi(v.c_str()), 0, 99);
            else if (k == "run") free_run_ = v == "free";
            else if (k == "page") page = v;
            else if (k == "tab") tab = v;
            else if (k == "start") script_start_ = true;
            else if (k == "course") custom_.course = v;
            else if (k == "place") custom_.place = std::atoi(v.c_str()) - 1;
            else if (k == "race") {
                for (const CustomRace& c : saved_)
                    if (c.name == v) custom_ = c, page = "custom";
            } else if (k == "grid") {
                custom_.opponents.clear();
                custom_.opponents_explicit = true;
                for (std::string_view o : gt3r::split(v, '/')) custom_.opponents.push_back(CustomRace::parse(std::string(gt3r::trim(o))));
            } else if (k == "save") save_name = v;
            else if (k == "fill") fill_level_ = std::atoi(v.c_str()), fill = true;
        }
        if (page == "custom") {
            const int laps = laps_;
            if (laps > 0) custom_.laps = laps;
            if (cars_->find(car_.label) && std::string(env).find("car=") != std::string::npos) custom_.car = car_;
            open_custom(tab == "car" ? StageTab::Car : StageTab::Track);
            if (fill) fill_like_arcade(int(custom_.opponents.size()));
            if (!save_name.empty()) save_as(save_name);
            if (script_start_) script_start_ = false, script_custom_start_ = true;
            return;
        }
        if (event_ >= 0 && (page == "setup" || page == "cars")) pages_.push_back({Page::Setup});
        script_cars_ = page == "cars";
        if (page == "list" && event_ >= 0)
            for (size_t c = 0; c < categories_.size(); ++c)
                for (size_t k = 0; k < categories_[c].events.size(); ++k)
                    if (int(categories_[c].events[k]) == event_) {
                        Page n{Page::List, c, {}};
                        n.rows.selected = int(k);
                        pages_.push_back(std::move(n));
                    }
    }

    App& app_;
    std::shared_ptr<CarCatalog> cars_;
    std::vector<QuickEvent> events_;
    std::vector<Category> categories_;
    std::vector<Page> pages_;
    std::function<void()> go_;
    int event_ = -1;
    PickedCar car_;
    bool manual_ = false, free_run_ = false, script_start_ = false;
    int level_ = 0, laps_ = 0;
    std::map<std::string, bool> has_races_;
    std::unique_ptr<menu::Runtime> probe_;      // menus for the natives' answers on the setup page
    std::unique_ptr<menu::Runtime> race_menus_; // the last race's
    // The custom race.
    CustomRace custom_;
    std::vector<CustomRace> saved_;
    std::vector<std::string> course_list_, native_courses_;
    std::vector<std::string> mod_courses_, mod_cars_;
    std::set<std::string> mod_course_set_, mod_car_set_;
    std::map<std::string, int> fields_;
    int fill_level_ = 0;
    // Unified AAA V4 Selector state & resources.
    ShowroomStage stage_;
    CarIconPool car_icons_;
    StageTab stage_tab_ = StageTab::Track;
    FocusZone focus_zone_ = FocusZone::Carousel;
    int track_filter_ = 0;
    int car_filter_ = 0;
    int filter_focus_ = 0;
    int launch_focus_ = 3;
    int track_win_start_ = 0;
    int car_win_start_ = 0;
    bool track_win_anchor_ = true;
    bool car_win_anchor_ = true;
    bool stage_framing_snapped_ = false;
    double course_settle_timer_ = 0.0;
    std::string settled_course_;
    SelectorHitMap hits_;
    std::map<std::string, TrackPreview> track_cache_;
    std::map<std::string, CarSpecs> specs_cache_;
    std::map<std::string, int> car_categories_;
    std::map<std::string, u8> course_surfaces_;
    // Prologue's arcade: the cars' own races, the dirt courses.
    bool prologue_ = false;
    std::map<std::string, std::string> prologue_races_;
    std::map<std::string, bool> prologue_dirt_;
    bool probe_arcade_ = false, script_custom_start_ = false, script_cars_ = false;
    // A name typed.
    gt3r::TextKeyboard keys_;
    gt3r::TextKeyboard::Result typed_ = gt3r::TextKeyboard::Result::None;
    std::string typed_text_;
    bool typing_ = false, typing_started_ = false;
    SDL_Window* window_ = nullptr;
    std::string error_;
};

} // namespace

std::unique_ptr<Screen> make_quick_race_screen(App& app, bool mods_time_trial) {
    return std::make_unique<QuickRaceScreen>(app, mods_time_trial);
}

} // namespace gt4r
