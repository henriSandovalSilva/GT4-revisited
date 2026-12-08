// The home screen with a disc open (AAA V4 live 3D showroom Hub), and its Developer tools:
// the cars and courses by name, the menu pages, the asset browser and a manual race.

#include "gt4r/app/app.h"
#include "gt4r/app/car_picker.h"
#include "gt4r/app/car_specs_helper.h"
#include "gt4r/app/page.h"
#include "gt4r/app/screen_saves.h"
#include "gt4r/app/settings_vr.h"
#include "gt4r/app/showroom_stage.h"
#include "gt4r/app/ui/ui_tokens.h"
#include "gt4r/app/ui_lang.h"
#include "gt4r/app/updates.h"
#include "gt4r/settings/wheel_choice.h"

#include "base/log.h"
#include "gt4r/formats/course/course_file.h"
#include "gt4r/formats/db/mod_cars.h"
#include "gt4r/formats/db/mod_courses.h"
#include "gt4r/formats/model/car_model.h"
#include "gt4r/menu/game.h"
#include "gt4r/menu/project.h"
#include "gt4r/menu/race_natives.h"
#include "gt4r/menu/runtime.h"
#include "gt4r/net/identity.h"
#include "gt4r/race/drive_camera.h"
#include "gt4r/script/vm.h"
#include "gt4r_version.h"
#include "xr/xr_screen_manip.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace gt4r {

namespace {

using gt3r::Color;
using gt3r::TextScale;
using gt3r::UiRect;
using gt3r::xr::LoftTheme;
using script::Value;

constexpr const char* kQuickSection = "quickrace";
constexpr const char* kCustomSection = "quickrace_custom";
constexpr int kMaxLaps = 99;
constexpr float kDockHeight = 40.0f;
constexpr float kDrawerWidth = 224.0f;
constexpr float kDrawerRowH = 22.0f;

// ---------------------------------------------------------------------------
// Developer 3D viewers (preserved 1:1)

std::unique_ptr<Screen> make_cars_screen(App& app) {
    std::vector<db::CarEntry> cars = app.db()->cars();
    std::vector<std::string> items;
    items.reserve(cars.size());
    for (const db::CarEntry& c : cars) items.push_back(c.name.empty() ? c.label : c.name);
    return make_model_viewer("Cars", std::move(items), [cars](App& a, size_t i) {
        const db::CarEntry& c = cars[i];
        for (const char* folder : {"car/menu/", "car/lod/"}) {
            const std::optional<Bytes> data = a.vfs()->read(folder + c.model);
            if (!data || !car::CarFile::is_car(*data)) continue;
            const std::optional<Bytes> pat = a.vfs()->read(folder + c.model + ".pat");
            db::SpecDb::WheelLayout l;
            car::Wheels w;
            if (a.db()->car_wheels(c.label, l)) {
                w.wheelbase = l.wheelbase;
                for (int k = 0; k < 2; ++k) {
                    w.outer_width[k] = l.outer_width[k];
                    w.tire_diameter[k] = l.tire_diameter[k];
                    w.tire_width[k] = l.tire_width[k];
                }
            }
            return car::build_car(*data, pat ? ByteSpan(*pat) : ByteSpan{}, &w, car::Options{}, c.label);
        }
        throw FormatError("This car has no model on the disc (" + c.model + ").");
    });
}

std::unique_ptr<Screen> make_courses_screen(App& app) {
    std::vector<db::CourseEntry> courses;
    for (db::CourseEntry& c : app.db()->courses())
        if (app.vfs()->exists("crs/" + c.label)) courses.push_back(std::move(c));
    std::vector<std::string> items;
    items.reserve(courses.size());
    for (const db::CourseEntry& c : courses)
        items.push_back(c.name.empty() || c.name == c.label ? c.label : c.name + "  (" + c.label + ")");
    return make_model_viewer("Courses", std::move(items), [courses](App& a, size_t i) {
        const std::optional<Bytes> data = a.vfs()->read("crs/" + courses[i].label);
        if (!data) throw FormatError("Could not read crs/" + courses[i].label);
        course::ModelOptions o;
        o.sky = true;
        return course::build_course_model(*data, o, courses[i].label);
    });
}

// ---------------------------------------------------------------------------
// Text, formatting & config helpers

std::string uppercase_utf8(std::string_view text) {
    std::string out;
    out.reserve(text.size());
    for (size_t i = 0; i < text.size();) {
        const u8 b = static_cast<u8>(text[i]);
        if (b < 0x80) {
            out.push_back(char(std::toupper(b)));
            ++i;
            continue;
        }
        // Handle 2-byte UTF-8 Latin-1 Supplement lowercase letters (U+00E0..U+00FE except U+00F7).
        if (b == 0xC3 && i + 1 < text.size()) {
            const u8 c = static_cast<u8>(text[i + 1]);
            if (c >= 0xA0 && c <= 0xBE && c != 0xB7) {
                out.push_back(static_cast<char>(b));
                out.push_back(static_cast<char>(c - 0x20));
                i += 2;
                continue;
            }
        }
        out.push_back(char(b));
        ++i;
    }
    return out;
}

std::string format_thousands(int value, bool pt) {
    const std::string raw = std::to_string(std::max(0, value));
    if (raw.size() <= 3) return raw;
    std::string out;
    const char sep = pt ? '.' : ',';
    const size_t rem = raw.size() % 3;
    for (size_t i = 0; i < raw.size(); ++i) {
        if (i > 0 && ((i - rem) % 3 == 0)) out.push_back(sep);
        out.push_back(raw[i]);
    }
    return out;
}

PickedCar parse_picked_car(const std::string& raw) {
    PickedCar out;
    const size_t colon = raw.find(':');
    out.label = raw.substr(0, colon);
    if (colon != std::string::npos) out.paint = std::max(0, std::atoi(raw.c_str() + colon + 1));
    return out;
}

std::string format_label_fallback(std::string_view label) {
    std::string out;
    out.reserve(label.size());
    bool cap = true;
    for (char ch : label) {
        if (ch == '_' || ch == '-') {
            out.push_back(' ');
            cap = true;
        } else {
            out.push_back(cap ? char(std::toupper(static_cast<unsigned char>(ch))) : ch);
            cap = false;
        }
    }
    return out;
}

u8 clamp_u8(int v) { return u8(std::clamp(v, 0, 255)); }

bool contains_ci(std::string_view hay, std::string_view needle) {
    if (needle.empty() || hay.size() < needle.size()) return false;
    for (size_t i = 0; i + needle.size() <= hay.size(); ++i) {
        bool ok = true;
        for (size_t j = 0; j < needle.size(); ++j) {
            const unsigned char a = static_cast<unsigned char>(hay[i + j]);
            const unsigned char b = static_cast<unsigned char>(needle[j]);
            if (std::tolower(a) != std::tolower(b)) {
                ok = false;
                break;
            }
        }
        if (ok) return true;
    }
    return false;
}

std::pair<Color, Color> marque_livery_colors(std::string_view label, std::string_view name, std::string_view maker) {
    auto has = [&](std::string_view kw) {
        return contains_ci(maker, kw) || contains_ci(name, kw) || contains_ci(label, kw);
    };
    if (has("bmw")) return {Color{30, 124, 232, 255}, ui_v4::kGtRed};               // BMW M Blue + M Red
    if (has("ferrari")) return {ui_v4::kGtRed, Color{242, 197, 36, 255}};           // Rosso Corsa + Giallo
    if (has("red bull") || has("redbull")) return {Color{26, 52, 132, 255}, ui_v4::kGtRed};
    if (has("renault") || has("alpine")) return {Color{58, 169, 232, 255}, Color{242, 197, 36, 255}};
    if (has("mercedes") || has("amg")) return {Color{212, 220, 232, 255}, Color{0, 200, 184, 255}};
    if (has("audi")) return {Color{232, 236, 244, 255}, ui_v4::kGtRed};             // Silver + Audi Sport Red
    if (has("mclaren")) return {Color{255, 128, 0, 255}, Color{42, 49, 64, 255}};   // Papaya + Carbon
    if (has("porsche") || has("ruf")) return {Color{236, 240, 246, 255}, ui_v4::kGtRed};
    if (has("lamborghini")) return {Color{242, 197, 36, 255}, Color{38, 44, 56, 255}};
    if (has("subaru")) return {Color{24, 92, 210, 255}, Color{242, 197, 36, 255}};
    if (has("mazda")) return {Color{24, 152, 86, 255}, Color{236, 108, 26, 255}};
    if (has("nissan") || has("toyota") || has("honda") || has("mitsubishi"))
        return {Color{236, 240, 246, 255}, ui_v4::kGtRed};
    if (has("ford")) return {Color{28, 104, 218, 255}, Color{238, 242, 248, 255}};
    if (has("aston") || has("jaguar") || has("lotus"))
        return {Color{18, 138, 92, 255}, Color{226, 204, 72, 255}};
    return {ui_v4::kGtRed, ui_v4::kGtBlue};
}

std::pair<Color, Color> livery_colors_for(const std::array<u8, 3>& rgb, bool has_rgb,
                                          std::string_view label, std::string_view name, std::string_view maker) {
    if (has_rgb) {
        const int max_c = std::max({int(rgb[0]), int(rgb[1]), int(rgb[2])});
        const int min_c = std::min({int(rgb[0]), int(rgb[1]), int(rgb[2])});
        // Use the car's real paint color when it has genuine chromatic saturation; otherwise
        // fall back to authentic marque motorsport livery colors (never muddy gray-on-gray).
        if (max_c - min_c >= 26) {
            const Color primary{rgb[0], rgb[1], rgb[2], 255};
            const int luma = (int(rgb[0]) * 299 + int(rgb[1]) * 587 + int(rgb[2]) * 114) / 1000;
            const Color secondary =
                luma < 155 ? Color{242, 245, 250, 255}
                           : Color{clamp_u8(int(rgb[0]) * 48 / 100), clamp_u8(int(rgb[1]) * 48 / 100),
                                   clamp_u8(int(rgb[2]) * 48 / 100), 255};
            return {primary, secondary};
        }
    }
    return marque_livery_colors(label, name, maker);
}

LoftTheme current_loft_theme(App& app) {
#if GT3R_XR
    if (const gt3r::xr::Session* xr = app.xr()) return xr->settings().loft_theme;
#endif
    return gt3r::xr::parse_loft_theme(app.config().get("vr", "loft_theme").value_or("f1_garage"));
}

void apply_loft_theme(App& app, LoftTheme theme) {
#if GT3R_XR
    if (gt3r::xr::Session* xr = app.xr()) {
        gt3r::xr::Settings s = xr->settings();
        s.loft_theme = theme;
        app.set_xr_settings(s);
        return;
    }
#endif
    app.config().set("vr", "loft_theme", gt3r::xr::loft_theme_key(theme));
    app.save_config();
}

const char* room_chip_label(LoftTheme theme, bool pt) {
    switch (theme) {
    case LoftTheme::F1Garage: return tr(pt, "Box F1", "F1 Box");
    case LoftTheme::GtShowroom: return "Showroom";
    case LoftTheme::ModernLoft: return "Loft";
    case LoftTheme::DarkCinema: return "Cinema";
    }
    return tr(pt, "Box F1", "F1 Box");
}

Value call_vm(script::Vm& vm, const Value& fn, std::vector<Value> args) { return vm.call(fn, args); }
Value call_vm(script::Vm& vm, const std::string& path, std::vector<Value> args) {
    return vm.call(vm.lookup(path), args);
}

// ---------------------------------------------------------------------------
// Hero session state resolved from [quickrace_custom] + SpecDb + CarCatalog

struct HubHeroState {
    std::string course;
    std::string course_name;
    std::string course_meta;
    std::string car_label;
    std::string car_name;
    std::string car_maker;
    std::string kicker;
    int paint = 0;
    int laps = 2;
    int place = -1;
    bool manual = false;
    bool is_mod_course = false;
    std::vector<PickedCar> opponents;
    CarSpecs specs;
    Color livery_a = ui_v4::kGtRed;
    Color livery_b = ui_v4::kGtBlue;
    size_t mod_tracks = 0;
    size_t mod_cars = 0;
    size_t total_cars = 0;
    bool valid_race = false;

    std::vector<int> grid_slots() const {
        const int n = int(opponents.size()) + 1;
        const int mine = place < 0 ? n - 1 : std::min(place, n - 1);
        std::vector<int> out{mine};
        for (int k = 0; k < n - 1; ++k) out.push_back(k < mine ? k : k + 1);
        return out;
    }
};

struct CourseDisplay {
    std::string name;
    std::string meta;
    bool is_mod = false;
};

CourseDisplay resolve_course_display(App& app, const std::string& label, bool pt) {
    CourseDisplay out;
    db::SpecDb* sdb = app.db();
    if (!sdb) {
        out.name = format_label_fallback(label);
        return out;
    }

    if (const db::ModCourseDef* mc = sdb->mod_course(label)) {
        out.is_mod = true;
        out.meta = "Assetto Corsa";
        if (mc->surface) {
            if (*mc->surface == 1) out.meta += tr(pt, " · Molhado", " · Wet");
            else if (*mc->surface == 2) out.meta += tr(pt, " · Terra", " · Dirt");
            else if (*mc->surface == 3) out.meta += tr(pt, " · Neve", " · Snow");
        }
        out.name = !mc->name.empty() ? mc->name : format_label_fallback(label);
        return out;
    }

    out.meta = "GT4";
    for (const db::CourseEntry& c : sdb->courses()) {
        if (c.label == label) {
            if (!c.name.empty() && latin_text(c.name)) {
                out.name = c.name;
                return out;
            }
            break;
        }
    }
    out.name = format_label_fallback(label);
    return out;
}

bool course_available(App& app, const std::string& label) {
    if (label.empty()) return false;
    if (app.vfs() && app.vfs()->exists("crs/" + label)) return true;
    if (app.db() && app.db()->mod_course(label) != nullptr) return true;
    return false;
}

std::string resolve_fallback_course(App& app, const std::string& preferred) {
    if (course_available(app, preferred)) return preferred;
    db::SpecDb* sdb = app.db();
    if (!sdb) return {};
    const std::vector<std::string> mod_courses = sdb->mod_courses().labels();
    if (!mod_courses.empty()) return mod_courses.front();
    if (course_available(app, "tsukuba")) return "tsukuba";
    for (const db::CourseEntry& c : sdb->courses()) {
        if (app.vfs() && app.vfs()->exists("crs/" + c.label)) return c.label;
    }
    return {};
}

PickedCar resolve_fallback_car(App& app, const CarCatalog* catalog, PickedCar preferred) {
    db::SpecDb* sdb = app.db();
    auto has_car = [&](const std::string& label) -> bool {
        if (label.empty()) return false;
        if (catalog && catalog->find(label) != nullptr) return true;
        if (sdb) {
            for (const db::CarEntry& e : sdb->cars())
                if (e.label == label) return true;
        }
        return false;
    };

    if (has_car(preferred.label)) return preferred;

    // Try [quickrace] car/paint next.
    const std::string qr_car = app.config().get(kQuickSection, "car").value_or("");
    if (has_car(qr_car)) {
        const int qr_paint = std::max(0, std::atoi(app.config().get(kQuickSection, "paint").value_or("0").c_str()));
        return {qr_car, qr_paint};
    }

    // Prefer the first installed AC/mod car when no custom car was chosen yet.
    if (sdb) {
        const std::vector<std::string> mod_cars = sdb->mod_cars().labels();
        for (const std::string& label : mod_cars) {
            if (has_car(label)) return {label, 0};
        }
    }

    if (catalog && !catalog->cars().empty()) return {catalog->cars().front().label, 0};
    if (sdb && !sdb->cars().empty()) return {sdb->cars().front().label, 0};
    return {};
}

std::string hub_config_fingerprint(App& app, bool pt) {
    const gt3r::IniDocument& cfg = app.config();
    auto get = [&](const char* sec, const char* key) { return cfg.get(sec, key).value_or(""); };
    std::string fp;
    fp.reserve(160);
    fp += pt ? "1|" : "0|";
    fp += get(kCustomSection, "course") + "|";
    fp += get(kCustomSection, "car") + "|";
    fp += get(kCustomSection, "opponents") + "|";
    fp += get(kCustomSection, "laps") + "|";
    fp += get(kCustomSection, "place") + "|";
    fp += get(kQuickSection, "car") + "|";
    fp += get(kQuickSection, "paint") + "|";
    fp += get(kQuickSection, "mt") + "|";
    fp += gt3r::xr::loft_theme_key(current_loft_theme(app));
    return fp;
}

std::string build_hero_kicker(const HubHeroState& hero, bool prologue, bool pt) {
    std::string mode = (prologue || hero.opponents.empty())
                           ? "TIME TRIAL VR"
                           : std::string(tr(pt, "CORRIDA VR", "VR RACE"));
    std::string detail;
    if (hero.specs.is_mod) {
        detail = "MOD AC";
    } else if (const std::string cat = hero.specs.category_label(pt); !cat.empty()) {
        detail = uppercase_utf8(cat);
    } else if (!hero.car_maker.empty()) {
        detail = uppercase_utf8(hero.car_maker);
    }
    if (hero.specs.year) {
        if (!detail.empty()) detail += " ";
        detail += std::to_string(*hero.specs.year);
    }
    if (!detail.empty()) mode += " · " + detail;
    return mode;
}

std::unique_ptr<menu::Runtime> boot_quick_runtime(App& app) {
    gt3r::Vfs* vfs = app.vfs();
    auto rt = std::make_unique<menu::Runtime>(
        [vfs](const std::string& path) { return vfs->read(path); }, menus_config(app, "boot"));
    rt->boot();
    menu::hold_every_license(*rt);
    if (std::FILE* f = std::fopen((app.save_dir() + "/gt4r-options.txt").c_str(), "rb")) {
        std::string text;
        char buf[4096];
        for (size_t n = 0; (n = std::fread(buf, 1, sizeof buf, f)) > 0;) text.append(buf, n);
        std::fclose(f);
        rt->game().options_from_text(text);
    }
    if (const std::string last = app.config().get("cameras", "last_view").value_or(""); !last.empty()) {
        rt->game().options["view_type"] = std::string(race::DriveCamera::option(std::atoi(last.c_str())));
    }
    return rt;
}

HubHeroState read_hero_state(App& app, CarCatalog* catalog, bool pt) {
    HubHeroState h;
    const gt3r::IniDocument& cfg = app.config();
    auto get_custom = [&](const char* k) { return cfg.get(kCustomSection, k).value_or(""); };
    const std::string cfg_course = get_custom("course");
    const PickedCar cfg_car = parse_picked_car(get_custom("car"));
    if (const std::string v = get_custom("laps"); !v.empty())
        h.laps = std::clamp(std::atoi(v.c_str()), 1, kMaxLaps);
    if (const std::string v = get_custom("place"); !v.empty()) h.place = std::atoi(v.c_str());
    const int opp_n = std::clamp(std::atoi(get_custom("opponents").c_str()), 0, 63);
    for (int k = 1; k <= opp_n; ++k) {
        const PickedCar opp = parse_picked_car(cfg.get(kCustomSection, "opponent" + std::to_string(k)).value_or(""));
        if (!opp.label.empty()) h.opponents.push_back(opp);
    }
    h.manual = std::atoi(cfg.get(kQuickSection, "mt").value_or("0").c_str()) != 0;

    try {
        if (db::SpecDb* sdb = app.db()) {
            h.mod_tracks = sdb->mod_courses().labels().size();
            h.mod_cars = sdb->mod_cars().labels().size();
            h.total_cars = catalog ? catalog->cars().size() : sdb->cars().size();
        }
    } catch (const std::exception& e) {
        LOG_WARN("Hub: could not query mod counts: %s", e.what());
    }

    h.course = resolve_fallback_course(app, cfg_course);
    if (!h.course.empty()) {
        const CourseDisplay course = resolve_course_display(app, h.course, pt);
        h.course_name = course.name;
        h.course_meta = course.meta;
        h.is_mod_course = course.is_mod;
    }

    const PickedCar resolved_car = resolve_fallback_car(app, catalog, cfg_car);
    h.car_label = resolved_car.label;
    h.paint = resolved_car.paint;

    if (!h.car_label.empty()) {
        std::array<u8, 3> paint_rgb{};
        bool has_paint_rgb = false;
        if (catalog) {
            if (const CarCatalog::Car* c = catalog->find(h.car_label)) {
                h.car_name = c->name;
                h.car_maker = c->maker;
            }
            const std::vector<CarCatalog::Paint>& paints = catalog->paints(h.car_label);
            bool mod_without_paints = false;
            if (app.db()) {
                if (const db::ModCarDef* mc = app.db()->mod_cars().def(h.car_label)) {
                    const bool has_own_model = !mc->model_file.empty() || !mc->model_menu.empty() || !mc->model_race.empty() ||
                                               !mc->model_time[0].empty() || !mc->model_time[1].empty() || !mc->model_time[2].empty();
                    mod_without_paints = has_own_model && mc->paints.empty();
                }
            }
            if (!paints.empty()) {
                h.paint = std::clamp(h.paint, 0, int(paints.size()) - 1);
                if (!mod_without_paints) {
                    paint_rgb = paints[size_t(h.paint)].rgb;
                    has_paint_rgb = true;
                }
            }
        }
        if (h.car_name.empty() && app.db()) {
            if (const db::ModCarDef* mc = app.db()->mod_cars().def(h.car_label); mc && !mc->name.empty()) {
                h.car_name = mc->name;
            } else {
                for (const db::CarEntry& e : app.db()->cars()) {
                    if (e.label == h.car_label && !e.name.empty()) {
                        h.car_name = e.name;
                        break;
                    }
                }
            }
        }
        if (h.car_name.empty()) h.car_name = format_label_fallback(h.car_label);
        h.specs = read_car_specs(app.db(), h.car_label);
        const auto [ca, cb] = livery_colors_for(paint_rgb, has_paint_rgb, h.car_label, h.car_name, h.car_maker);
        h.livery_a = ca;
        h.livery_b = cb;
    }

    const bool prologue = app.disc()->info().game == Game::Prologue;
    h.kicker = build_hero_kicker(h, prologue, pt);
    h.valid_race = !h.course.empty() && !h.car_label.empty();
    return h;
}

// ---------------------------------------------------------------------------
// Crisp V4 vector badge prompt strip (strictly TextScale::Meta, >= 13.7px text at 720p)

struct PromptBadgeEntry {
    std::string_view glyph;
    std::string_view label;
    bool circle = false;
};

void draw_badge_prompt_strip(Ui& ui, float right_x, float cy, float min_x,
                             std::initializer_list<PromptBadgeEntry> entries) {
    constexpr float kGlyphGap = 4.0f;
    constexpr float kItemGap = 10.0f;

    std::vector<PromptBadgeEntry> list(entries.begin(), entries.end());
    std::vector<float> widths;
    widths.reserve(list.size());
    float total_w = 0.0f;
    for (size_t i = 0; i < list.size(); ++i) {
        const float w = ui_v4::measure_pad_glyph(list[i].glyph, list[i].circle) + kGlyphGap +
                        std::ceil(Ui::text_scaled_width(list[i].label, TextScale::Meta));
        widths.push_back(w);
        total_w += w + (i > 0 ? kItemGap : 0.0f);
    }

    // Drop rightmost secondary hints if space gets tight so badges never collide with the dock.
    while (!list.empty() && right_x - total_w < min_x) {
        total_w -= widths.back() + (list.size() > 1 ? kItemGap : 0.0f);
        list.pop_back();
        widths.pop_back();
    }

    float x = std::floor(right_x - total_w);
    for (size_t i = 0; i < list.size(); ++i) {
        ui_v4::draw_prompt_pair(ui, x, cy, list[i].glyph, list[i].label, list[i].circle);
        x += widths[i] + kItemGap;
    }
}

// ---------------------------------------------------------------------------
// HubScreen: Main AAA V4 Showroom Hub + Developer Tools mode

class HubScreen : public Screen {
public:
    explicit HubScreen(bool developer) : developer_(developer) {
        stage_.snap_framing(0.31f, -0.02f, 1.0f);
    }

    bool menu_input_any_device() const override { return true; }
    bool update_prompts() const override { return false; }

    void update(App& app, double dt) override {
        if (!app.disc()) return;
        if (developer_) {
            update_developer(app);
            return;
        }
        update_hub(app, dt);
    }

    void render(App& app, Ui& ui) override {
        if (!app.disc()) return;
        if (developer_) {
            render_developer(app, ui);
            return;
        }
        render_hub(app, ui);
    }

private:
    enum class FocusZone : u8 { HeroCta, Dock, Rooms, MoreDrawer };

    struct Item {
        std::string label;
        std::string note;
        std::string help;
        int action = 0;
    };

    struct DockEntry {
        std::string label;
        std::string sub;
        int id = 0; // 0: Time Trial AC, 1: GT4 Classic, 2: VR Settings, 3: More
    };

    // -----------------------------------------------------------------------
    // Hub state refresh & action dispatch

    void refresh_hub_state(App& app) {
        const bool pt = ui_pt(app.config());
        const bool disc_changed = (disc_ != app.disc());
        const bool mods_changed = (mods_generation_ != app.mods_generation());
        const std::string fp = hub_config_fingerprint(app, pt);

        if (!disc_changed && !mods_changed && fp == config_fp_ && !dock_items_.empty()) {
            // Re-request car if stage was released while away in another screen.
            if (!hero_.car_label.empty() && !stage_.ready() && !stage_.loading()) {
                stage_.set_theme(active_theme_);
                stage_.request_car(app, hero_.car_label, hero_.paint);
            }
            return;
        }

        disc_ = app.disc();
        mods_generation_ = app.mods_generation();
        last_pt_ = pt;
        config_fp_ = fp;

        if (disc_changed || mods_changed) {
            catalog_.reset();
            try {
                if (app.db()) catalog_ = CarCatalog::of(app);
            } catch (const std::exception& e) {
                LOG_WARN("Hub: car catalog unavailable: %s", e.what());
            }
        }

        active_theme_ = current_loft_theme(app);
        stage_.set_theme(active_theme_);

        hero_ = read_hero_state(app, catalog_.get(), pt);

        if (!hero_.car_label.empty()) {
            stage_.request_car(app, hero_.car_label, hero_.paint);
        }

        build_dock_and_drawer(app, pt);
    }

    void build_dock_and_drawer(App& app, bool pt) {
        const bool prologue = app.disc()->info().game == Game::Prologue;
        const std::string vr_lbl = vr_active_profile_label(app, pt);
        const DiscInfo& disc_info = app.disc()->info();

        // 4-destination lean dock matching V4 mockup.
        std::string tt_sub;
        if (!prologue && hero_.mod_tracks > 0 && hero_.mod_cars > 0) {
            const char* track_word = hero_.mod_tracks == 1 ? tr(pt, " pista", " track")
                                                           : tr(pt, " pistas", " tracks");
            const char* car_word = hero_.mod_cars == 1 ? tr(pt, " carro", " car")
                                                       : tr(pt, " carros", " cars");
            tt_sub = std::to_string(hero_.mod_tracks) + track_word + " · " +
                     std::to_string(hero_.mod_cars) + car_word;
        } else {
            tt_sub = tr(pt, "Pista · Carro · Pintura", "Track · Car · Paint");
        }

        const std::string settings_label = vr_lbl.empty() ? tr(pt, "Ajustes", "Settings")
                                                          : tr(pt, "Ajustes VR", "VR Settings");
        const std::string settings_sub = vr_lbl.empty()
                                             ? tr(pt, "Vídeo · Áudio · PT-BR", "Display · Audio · EN")
                                             : (vr_lbl + (pt ? " · PT-BR" : " · EN"));

        dock_items_ = {
            {prologue ? tr(pt, "Corrida Rápida", "Quick Race") : tr(pt, "Time Trial AC", "AC Time Trial"),
             tt_sub, 0},
            {tr(pt, "GT4 Clássico", "Classic GT4"), tr(pt, "Carreira · Arcade", "Career · Arcade"), 1},
            {settings_label, settings_sub, 2},
            {tr(pt, "Mais", "More"), tr(pt, "Saves · Online · Dev · Sair", "Saves · Online · Dev · Quit"), 3},
        };

        // Compact 8-item opaque "Mais" drawer matching V4 (Controles & Mods live in Ajustes tabs).
        more_items_.clear();
        more_items_.push_back({tr(pt, "Eventos e Corrida rápida", "Events & Quick Race"),
                               prologue ? "Arcade" : tr(pt, "Eventos · Licenças", "Events · Licenses"), "", 26});
        if (net::online_disc(disc_info)) {
            more_items_.push_back({tr(pt, "Corrida online", "Online Battle"), "LAN / Lobby", "", 28});
        }
        more_items_.push_back({tr(pt, "Jogos salvos", "Saved Games"), "Memory Card", "", 9});
        const std::string db_note =
            hero_.total_cars > 0
                ? std::to_string(hero_.total_cars) +
                      (hero_.total_cars == 1 ? tr(pt, " carro", " car") : tr(pt, " carros", " cars"))
                : std::string();
        more_items_.push_back({tr(pt, "Catálogo de carros", "Car Database"), db_note, "", 27});
        more_items_.push_back({tr(pt, "Editor de save", "Save Editor"), "", "", 22});
        more_items_.push_back({tr(pt, "Discos...", "Discs..."),
                               disc_info.serial.empty() ? std::string() : disc_info.key, "", 25});
        more_items_.push_back({tr(pt, "Ferramentas dev", "Developer Tools"), "3D / VFS", "", 23});
#if !defined(SDL_PLATFORM_IOS)
        more_items_.push_back({tr(pt, "Sair", "Quit"), "", "", 4});
#endif
        if (!more_items_.empty()) {
            more_sel_ = std::clamp(more_sel_, 0, int(more_items_.size()) - 1);
        } else {
            more_sel_ = 0;
        }
    }

    void select_room(App& app, int index) {
        const int clamped = ((index % gt3r::xr::kLoftThemeCount) + gt3r::xr::kLoftThemeCount) % gt3r::xr::kLoftThemeCount;
        const LoftTheme next = static_cast<LoftTheme>(clamped);
        active_theme_ = next;
        room_sel_ = clamped;
        stage_.set_theme(next);
        apply_loft_theme(app, next);
        config_fp_ = hub_config_fingerprint(app, ui_pt(app.config()));
    }

    void open_more_drawer() {
        more_open_ = true;
        more_sel_ = 0; // Single GT Red focus strictly on item 0.
        focus_zone_ = FocusZone::MoreDrawer;
    }

    void close_more_drawer() {
        more_open_ = false;
        focus_zone_ = FocusZone::Dock;
        dock_sel_ = 3;
    }

    void launch_hero_race(App& app) {
        const bool prologue = app.disc()->info().game == Game::Prologue;
        if (prologue || !hero_.valid_race) {
            stage_.release();
            app.push(hero_.valid_race ? make_quick_race_screen(app, false) : make_game_screen(app));
            return;
        }

        // Release showroom GPU resources BEFORE allocating course + race world on Quest 3.
        stage_.release();
        app.course_ahead().want(app.vfs(), app.gpu(), hero_.course);

        try {
            std::unique_ptr<menu::Runtime> rt = boot_quick_runtime(app);
            rt->start_project("arcade");
            menu::GameState& g = rt->game();
            menu::RaceRequest& q = g.race;
            q = menu::RaceRequest{};
            script::Vm& vm = rt->vm();

            int max_cars = 6;
            try {
                const int m = int(call_vm(vm, "main::menu::MCourseData::GetMaxCarNum",
                                          {Value::string(hero_.course)})
                                      .as_float());
                if (m > 0) max_cars = m;
            } catch (const std::exception&) {
            }
            const int most = std::max(0, max_cars - 1);
            const int n = std::min(int(hero_.opponents.size()), most);
            const bool time_trial = (n == 0);

            q.sequence = time_trial ? "time_trial" : "single_race";
            q.race = "sample_entry_6";
            q.course = hero_.course;
            q.laps = time_trial ? 0 : std::clamp(hero_.laps, 1, kMaxLaps);
            q.car = hero_.car_label;
            q.paint = hero_.paint;
            q.manual = hero_.manual ? 1 : 0;
            q.garage_slot = -1;
            q.assist_asm = g.option_int("assist_asm", 0);
            q.assist_tcs = g.option_int("assist_tcs", 0);
            q.max_entry = n + 1;
            q.overwrite_enemy_num = 0;

            const Value game = vm.lookup("main::game");
            const Value shift = vm.lookup("main::menu::MCarData::ShiftCarCode");
            for (int i = 0; i <= n; ++i) {
                const PickedCar c = (i == 0) ? PickedCar{hero_.car_label, hero_.paint} : hero_.opponents[size_t(i - 1)];
                Value car = Value::string(c.label);
                try {
                    const Value shifted = call_vm(vm, shift, {Value::string(c.label), Value::string(hero_.course)});
                    if (!shifted.as_string().empty()) car = shifted;
                } catch (const std::exception&) {
                }
                call_vm(vm, vm.attribute(game, "setEntryCarCode"),
                        {Value::integer(i), car, Value::integer(c.paint)});
            }
            q.overwrite_enemy_num = n;

            bool loose = false;
            try {
                const Value type = call_vm(vm, "main::menu::MCourseData::GetType", {Value::string(hero_.course)});
                loose = (type.as_string() == "dirt" || type.as_string() == "snow");
            } catch (const std::exception&) {
            }
            bool normal = true;
            try {
                normal = call_vm(vm, "main::menu::MCarData::IsTireNormal", {Value::string(hero_.car_label)}).truthy();
            } catch (const std::exception&) {
            }
            q.tire = loose ? 11 : normal ? 4 : 1 + 6;
            g.major_menu_project = "arcade";
            g.next_sequence = q.sequence;
            g.next_menu_project = "arcade";
            g.options["automatic_gear"] = s32(hero_.manual ? 0 : 1);
            menu::start_quick_work(*rt, q);

            RaceStart s;
            s.course = q.course;
            s.car = q.car;
            s.paint = q.paint;
            s.cars = n + 1;
            s.laps = q.laps;
            s.menus = rt.get();
            s.sequence = q.sequence;
            s.grid_slots = time_trial ? std::vector<int>{0} : hero_.grid_slots();

            LOG_INFO("Hub: launching 1-click %s at %s with %s (paint %d, %d opponents)",
                     time_trial ? "time trial" : "race", q.course.c_str(), q.car.c_str(), q.paint, n);
            std::unique_ptr<Screen> race = make_race_screen(app, s);
            race_menus_ = std::move(rt);
            error_.clear();
            app.push(std::move(race));
        } catch (const std::exception& ex) {
            error_ = ex.what();
            LOG_WARN("Hub: could not launch race: %s", ex.what());
        }
    }

    void dispatch_action(App& app, int action) {
        try {
            const bool releases_stage = (action != 3 && action != 24);
            if (releases_stage) stage_.release();

            switch (action) {
            case 0: app.push(make_cars_screen(app)); break;
            case 1: app.push(make_courses_screen(app)); break;
            case 2: app.push(make_browser_screen()); break;
            case 29: app.push(make_wheel_choice_screen()); break;
            case 3: app.show_open_dialog(); break;
            case 5: app.push(make_menu_viewer(app)); break;
            case 6: app.push(make_race_screen(app)); break;
            case 7: app.push(make_game_screen(app)); break;
            case 30: app.push(make_quick_race_screen(app, app.disc()->info().game != Game::Prologue)); break;
            case 26: app.push(make_quick_race_screen(app, false)); break;
            case 28:
                if (Updates::enabled(app) && updates().state() == Updates::State::Idle) updates().check_now(app);
                if (updates().required()) updates().open_dialog();
                app.push(make_online_game_screen(app));
                break;
            case 8: app.push(make_controls_screen(app)); break;
            case 9: app.push(make_saves_screen(app)); break;
            case 22: app.push(make_save_editor(app)); break;
            case 27: app.push(make_database_screen(app)); break;
            case 20: app.push(make_settings_screen(app)); break;
            case 21: app.push(make_settings_screen(app, kModsPage)); break;
            case 23: app.push(make_hub_screen(true)); break;
            case 25: app.push(make_settings_screen(app, kDiscPage)); break;
            case 24: app.pop(); return;
            default: app.quit(); break;
            }
            error_.clear();
            config_fp_.clear(); // Force fresh read when returning to Hub.
        } catch (const std::exception& e) {
            error_ = e.what();
            LOG_WARN("Home screen: %s", e.what());
        }
    }

    void activate_dock(App& app, int index) {
        if (index == 0) dispatch_action(app, 30);
        else if (index == 1) dispatch_action(app, 7);
        else if (index == 2) dispatch_action(app, 20);
        else if (index == 3) open_more_drawer();
    }

    // -----------------------------------------------------------------------
    // Hub update (controller + mouse + VR pointer + 3D stage)

    void update_hub(App& app, double dt) {
        // Free race menu runtime once RaceScreen has popped back to Hub.
        if (race_menus_) race_menus_.reset();

        refresh_hub_state(app);

        // Update 3D stage (async build, incremental GPU upload, orbit camera).
        ShowroomStage::InputOptions stage_in;
        stage_in.drag_area = UiRect{0.0f, 30.0f, last_ui_w_, std::max(0.0f, last_dock_y_ - 30.0f)};
        stage_in.allow_drag = !more_open_;
        stage_in.allow_stick = !more_open_;
        stage_.update(app, dt, stage_in);

        const MenuInput& m = app.menu();
        handle_hub_pointer(app);

        // Shortcut: Square (X on Quest/Xbox) cycles VR rooms immediately from anywhere when drawer is closed.
        if (!more_open_ && m.pressed(PadButton::Square)) {
            select_room(app, int(active_theme_) + 1);
            return;
        }

        if (more_open_) {
            if (m.pressed(PadButton::Triangle)) {
                close_more_drawer();
                return;
            }
            if (!more_items_.empty()) {
                const int dv = m.vertical();
                if (dv != 0) {
                    more_sel_ = std::clamp(more_sel_ + dv, 0, int(more_items_.size()) - 1);
                }
                if (m.pressed(PadButton::Cross)) {
                    const int action = more_items_[size_t(more_sel_)].action;
                    close_more_drawer();
                    dispatch_action(app, action);
                    return;
                }
            }
            return;
        }

        const int dv = m.vertical();
        const int dh = m.horizontal();

        if (focus_zone_ == FocusZone::HeroCta) {
            if (dv > 0) focus_zone_ = FocusZone::Dock;
            else if (dv < 0) {
                focus_zone_ = FocusZone::Rooms;
                room_sel_ = int(active_theme_);
            } else if (m.pressed(PadButton::Cross)) {
                launch_hero_race(app);
            }
        } else if (focus_zone_ == FocusZone::Dock) {
            if (dv < 0) {
                focus_zone_ = FocusZone::HeroCta;
            } else if (dh != 0 && !dock_items_.empty()) {
                dock_sel_ = std::clamp(dock_sel_ + dh, 0, int(dock_items_.size()) - 1);
            } else if (m.pressed(PadButton::Cross)) {
                activate_dock(app, dock_sel_);
            }
        } else if (focus_zone_ == FocusZone::Rooms) {
            if (dv > 0 || m.pressed(PadButton::Triangle)) {
                focus_zone_ = FocusZone::HeroCta;
            } else if (dh != 0) {
                const int next = std::clamp(room_sel_ + dh, 0, gt3r::xr::kLoftThemeCount - 1);
                if (next != room_sel_) select_room(app, next);
            } else if (m.pressed(PadButton::Cross)) {
                select_room(app, room_sel_);
                focus_zone_ = FocusZone::HeroCta;
            }
        }
    }

    void handle_hub_pointer(App& app) {
        hover_cta_ = false;
        hover_dock_ = -1;
        hover_room_ = -1;
        hover_more_ = -1;

        float mx = 0.0f, my = 0.0f;
        if (app.mouse_at(mx, my)) {
            if (more_open_) {
                for (size_t i = 0; i < more_item_rects_.size(); ++i) {
                    if (more_item_rects_[i].contains(mx, my)) {
                        hover_more_ = int(i);
                        break;
                    }
                }
            } else {
                if (cta_rect_.contains(mx, my)) hover_cta_ = true;
                for (size_t i = 0; i < dock_rects_.size(); ++i) {
                    if (dock_rects_[i].contains(mx, my)) hover_dock_ = int(i);
                }
                for (size_t i = 0; i < room_rects_.size(); ++i) {
                    if (room_rects_[i].contains(mx, my)) hover_room_ = int(i);
                }
            }
        }

        for (const gt3r::PointerInput::Action& a : app.pointer()) {
            if (a.kind == gt3r::PointerInput::Action::Kind::Hover) {
                if (more_open_) {
                    for (size_t i = 0; i < more_item_rects_.size(); ++i) {
                        if (more_item_rects_[i].contains(a.x, a.y)) {
                            more_sel_ = int(i);
                            hover_more_ = int(i);
                            break;
                        }
                    }
                } else if (!a.finger) {
                    // Align focus with the VR ray / mouse hover so pressing Cross chooses what is aimed at.
                    if (cta_rect_.contains(a.x, a.y)) {
                        focus_zone_ = FocusZone::HeroCta;
                    } else {
                        for (size_t i = 0; i < dock_rects_.size(); ++i) {
                            if (dock_rects_[i].contains(a.x, a.y)) {
                                focus_zone_ = FocusZone::Dock;
                                dock_sel_ = int(i);
                                break;
                            }
                        }
                    }
                }
                continue;
            }
            if (a.kind != gt3r::PointerInput::Action::Kind::Click) continue;

            if (more_open_) {
                for (size_t i = 0; i < more_item_rects_.size(); ++i) {
                    if (more_item_rects_[i].contains(a.x, a.y)) {
                        const int action = more_items_[i].action;
                        close_more_drawer();
                        dispatch_action(app, action);
                        return;
                    }
                }
                close_more_drawer();
                return;
            }

            for (size_t i = 0; i < room_rects_.size(); ++i) {
                if (room_rects_[i].contains(a.x, a.y)) {
                    select_room(app, int(i));
                    return;
                }
            }
            if (cta_rect_.contains(a.x, a.y)) {
                focus_zone_ = FocusZone::HeroCta;
                launch_hero_race(app);
                return;
            }
            for (size_t i = 0; i < dock_rects_.size(); ++i) {
                if (dock_rects_[i].contains(a.x, a.y)) {
                    focus_zone_ = FocusZone::Dock;
                    dock_sel_ = int(i);
                    activate_dock(app, int(i));
                    return;
                }
            }
        }
    }

    // -----------------------------------------------------------------------
    // Hub render (AAA V4 Showroom + Scrims + Top Strip + Hero + Dock + Drawer)

    void render_hub(App& app, Ui& ui) {
        using namespace ui_v4;
        const bool pt = ui_pt(app.config());
        if (last_pt_ != pt || dock_items_.empty()) refresh_hub_state(app);

        const float w = ui.width();
        const float h = ui.height();
        const float dock_y = h - kDockHeight;
        last_ui_w_ = w;
        last_dock_y_ = dock_y;

        stage_.render(app, ui, {0.0f, 0.0f, w, h});
        draw_scrim_hub(ui);

        draw_brand_lockup(ui, kMarginX, kTopY + 3.0f, true);

        const std::array<std::string_view, 4> room_labels = {
            room_chip_label(LoftTheme::F1Garage, pt),
            room_chip_label(LoftTheme::GtShowroom, pt),
            room_chip_label(LoftTheme::ModernLoft, pt),
            room_chip_label(LoftTheme::DarkCinema, pt),
        };
        const TopStripState room_state{
            int(active_theme_),
            focus_zone_ == FocusZone::Rooms ? room_sel_ : -1,
            hover_room_,
        };
        draw_top_strip(ui, w - kMarginX, kTopY, room_labels, room_state, &room_rects_);

        render_hub_errors(app, ui);
        render_hub_hero(app, ui, dock_y, pt);
        render_hub_dock(ui, w, dock_y, pt);

        if (more_open_) {
            render_more_drawer(ui, w, dock_y);
        } else {
            more_item_rects_.clear();
            more_drawer_rect_ = {};
        }
    }

    void render_hub_errors(App& app, Ui& ui) {
        using namespace ui_v4;
        const DiscInfo& d = app.disc()->info();
        const std::string err = !error_.empty() ? error_ : (!d.problem.empty() ? d.problem : app.last_error());
        if (err.empty()) return;

        const float max_w = 276.0f;
        std::vector<std::string> lines = Ui::wrap_scaled(err, max_w - 14.0f, TextScale::Meta);
        if (lines.size() > 3) lines.resize(3);
        const float lh = Ui::text_scaled_height(TextScale::Meta) + 3.0f;
        const float box_h = float(lines.size()) * lh + 10.0f;
        const UiRect box{kMarginX, kTopY + kTopStripH + 8.0f, max_w, box_h};
        ui.fill_round(box.x, box.y, box.w, box.h, kRadius, kDrawerBg);
        ui.frame_round(box.x, box.y, box.w, box.h, kRadius, 1.0f, kCoral);
        ui.fill(box.x, box.y + 1.0f, 2.5f, box.h - 2.0f, kCoral);
        float ty = box.y + 5.0f;
        for (const std::string& line : lines) {
            ui.text_scaled(box.x + 8.0f, ty, line, TextScale::Meta, kCoral);
            ty += lh;
        }
    }

    void render_hub_hero(App& app, Ui& ui, float dock_y, bool pt) {
        using namespace ui_v4;
        const bool prologue = app.disc()->info().game == Game::Prologue;
        const float x = kMarginX;
        const float max_w = 236.0f;

        // Primary CTA button (anchored at bottom of hero block).
        const float cta_y = dock_y - 14.0f - kBtnRaceH;
        const char* cta_label = (prologue && !hero_.valid_race) ? tr(pt, "Jogar", "Play") : tr(pt, "Correr", "Drive");
        const float cta_w = std::max(108.0f, std::ceil(Ui::text_scaled_width(cta_label, TextScale::Tab)) + 44.0f);
        cta_rect_ = UiRect{x, cta_y, cta_w, kBtnRaceH};
        draw_btn_race(ui, cta_rect_, cta_label, focus_zone_ == FocusZone::HeroCta, hover_cta_, false);

        // Real specs row (4 compact columns above CTA, dynamically spaced strictly inside left column).
        const float meta_h = Ui::text_scaled_height(TextScale::Meta);
        const float title_h = Ui::text_scaled_height(TextScale::Title);
        const float spec_val_y = cta_y - 14.0f - title_h;
        const float spec_lbl_y = spec_val_y - meta_h - 2.5f;
        const float rule_y = spec_lbl_y - 7.0f;

        struct SpecCol {
            const char* label;
            std::string value;
            std::string unit;
        };
        const std::string power_val = hero_.specs.power_ps
                                          ? format_thousands(pt ? *hero_.specs.power_ps
                                                                : hero_.specs.power_hp.value_or(*hero_.specs.power_ps),
                                                             pt)
                                          : hero_.specs.power_value(pt);
        const std::string power_unit = hero_.specs.power_ps ? hero_.specs.power_unit(pt) : "";
        const std::string weight_val = hero_.specs.weight_kg ? format_thousands(*hero_.specs.weight_kg, pt)
                                                             : hero_.specs.weight_value();
        const std::string weight_unit = hero_.specs.weight_kg ? "kg" : "";
        const std::string gear_val = hero_.manual ? "Manual" : tr(pt, "Automático", "Automatic");
        const size_t total_grid = hero_.opponents.size() + 1;
        const std::string session_val =
            (prologue || hero_.opponents.empty())
                ? "Solo"
                : std::to_string(total_grid) +
                      (total_grid == 1 ? tr(pt, " carro", " car") : tr(pt, " carros", " cars"));

        const SpecCol cols[4] = {
            {tr(pt, "POTÊNCIA", "POWER"), power_val, power_unit},
            {tr(pt, "PESO", "WEIGHT"), weight_val, weight_unit},
            {tr(pt, "CÂMBIO", "GEARBOX"), gear_val, ""},
            {tr(pt, "SESSÃO", "SESSION"), session_val, ""},
        };

        constexpr float kSpecGap = 13.0f;
        std::array<float, 4> col_widths{};
        float specs_w = 0.0f;
        for (size_t i = 0; i < 4; ++i) {
            const float vw = std::ceil(Ui::text_scaled_width(cols[i].value, TextScale::Title));
            float cw = std::max(std::ceil(Ui::text_scaled_width(cols[i].label, TextScale::Meta)), vw);
            if (!cols[i].unit.empty()) {
                cw = std::max(cw, vw + 2.5f + std::ceil(Ui::text_scaled_width(cols[i].unit, TextScale::Meta)));
            }
            col_widths[i] = cw;
            specs_w += cw + (i > 0 ? kSpecGap : 0.0f);
        }

        // Hairline divider stays strictly inside the left hero column (never crosses the 3D car grille).
        ui.fill(x, rule_y, std::clamp(specs_w, 168.0f, 228.0f), 1.0f, kHair2);

        float sx = x;
        for (size_t i = 0; i < 4; ++i) {
            const SpecCol& col = cols[i];
            ui.text_scaled(sx, spec_lbl_y, col.label, TextScale::Meta, kInk3);
            ui.text_scaled(sx, spec_val_y, col.value, TextScale::Title, kInk1);
            if (!col.unit.empty()) {
                const float vw = std::ceil(Ui::text_scaled_width(col.value, TextScale::Title));
                const float unit_y = std::floor(spec_val_y + title_h - meta_h - 0.5f);
                ui.text_scaled(sx + vw + 2.5f, unit_y, col.unit, TextScale::Meta, kInk2);
            }
            sx += col_widths[i] + kSpecGap;
        }

        // Track & livery line above the specs hairline.
        const float body_h = Ui::text_scaled_height(TextScale::Body);
        const float track_y = rule_y - 10.0f - body_h;
        const float flag_w = draw_livery_flag(ui, x, track_y + 1.0f, hero_.livery_a, hero_.livery_b, body_h - 1.0f);
        std::string track_line = hero_.course_name.empty() ? app.disc()->info().description : hero_.course_name;
        if (!hero_.course_meta.empty()) track_line += " · " + hero_.course_meta;
        ui.text_scaled(x + flag_w + 5.0f, track_y,
                       Ui::clip_scaled(track_line, max_w - flag_w - 5.0f, TextScale::Body), TextScale::Body, kInk2);

        // Hero car name (Barlow Condensed Hero scale, max 2 lines so it stays punchy and never crowds top chrome).
        const std::string hero_title =
            uppercase_utf8(hero_.car_name.empty() ? app.disc()->info().description : hero_.car_name);
        std::vector<std::string> title_lines = Ui::wrap_scaled(hero_title, max_w, TextScale::Hero);
        if (title_lines.empty()) title_lines.push_back(hero_title);
        if (title_lines.size() > 2) {
            title_lines.resize(2);
            title_lines[1] = Ui::clip_scaled(title_lines[1], max_w, TextScale::Hero);
        }

        const float hero_h = Ui::text_scaled_height(TextScale::Hero);
        const float hero_step = hero_h + 2.0f;
        const float title_block_h = float(title_lines.size()) * hero_step - 2.0f;
        const float title_top_y = track_y - 8.0f - title_block_h;
        for (size_t i = 0; i < title_lines.size(); ++i) {
            ui.text_scaled(x, title_top_y + float(i) * hero_step, title_lines[i], TextScale::Hero, kInk1);
        }

        // Kicker directly above hero title.
        const float kicker_y = title_top_y - meta_h - 5.0f;
        draw_kicker(ui, x, kicker_y, Ui::clip_scaled(hero_.kicker, max_w - 18.0f, TextScale::Meta));
    }

    void render_hub_dock(Ui& ui, float w, float dock_y, bool pt) {
        using namespace ui_v4;

        // Dark motorsport dock backing + top hairline.
        ui.fill_grad_v(0.0f, dock_y, w, kDockHeight, Color{8, 11, 17, 224}, Color{4, 6, 10, 250});
        ui.fill(0.0f, dock_y, w, 1.0f, kHair2);

        const float tab_h = Ui::text_scaled_height(TextScale::Tab);
        const float meta_h = Ui::text_scaled_height(TextScale::Meta);
        const float content_h = tab_h + 3.0f + meta_h;
        const float label_y = std::floor(dock_y + (kDockHeight - content_h) * 0.5f);
        const float sub_y = label_y + tab_h + 3.0f;

        dock_rects_.clear();
        dock_rects_.reserve(dock_items_.size());

        float x = kMarginX;
        constexpr float kDockGap = 2.0f;
        for (size_t i = 0; i < dock_items_.size(); ++i) {
            const DockEntry& d = dock_items_[i];
            const float lw = std::ceil(Ui::text_scaled_width(d.label, TextScale::Tab));
            const float sw = std::ceil(Ui::text_scaled_width(d.sub, TextScale::Meta));
            const float item_w = std::clamp(std::max(lw, sw) + 18.0f, 84.0f, 118.0f);
            const UiRect r{x, dock_y, item_w, kDockHeight};
            dock_rects_.push_back(r);

            const bool focused = (!more_open_ && focus_zone_ == FocusZone::Dock && int(i) == dock_sel_);
            const bool hovered = (!more_open_ && int(i) == hover_dock_);
            const bool drawer_anchor = (more_open_ && d.id == 3);

            if (focused) {
                ui.fill(r.x, r.y + 1.0f, r.w, r.h - 1.0f, kRowFocus);
                ui.fill(r.x, r.y, r.w, kFocusTopH, kGtRed);
            } else if (drawer_anchor) {
                ui.fill(r.x, r.y + 1.0f, r.w, r.h - 1.0f, kChipActive);
            } else if (hovered) {
                ui.fill(r.x, r.y + 1.0f, r.w, r.h - 1.0f, kRowHover);
            }

            const float pad_x = 9.0f;
            const float text_max = item_w - pad_x * 2.0f;
            ui.text_scaled(r.x + pad_x, label_y, Ui::clip_scaled(d.label, text_max, TextScale::Tab),
                           TextScale::Tab, kInk1);
            ui.text_scaled(r.x + pad_x, sub_y, Ui::clip_scaled(d.sub, text_max, TextScale::Meta),
                           TextScale::Meta, (focused || hovered || drawer_anchor) ? kInk2 : kInk3);
            x += item_w + kDockGap;
        }

        // Right-aligned crisp V4 vector badge prompt strip (strictly TextScale::Meta, >= 13.7px at 720p).
        const float prompt_cy = dock_y + kDockHeight * 0.5f;
        const float min_prompt_x = x + 10.0f;
        const bool kb = Ui::prompts_keyboard();
        if (more_open_) {
            if (kb) {
                draw_badge_prompt_strip(ui, w - kMarginX, prompt_cy, min_prompt_x, {
                    {tr(pt, "SETAS", "ARROWS"), tr(pt, "Mover", "Move"), false},
                    {"ENTER", tr(pt, "Abrir", "Open"), false},
                    {"ESC", tr(pt, "Fechar", "Close"), false},
                });
            } else {
                draw_badge_prompt_strip(ui, w - kMarginX, prompt_cy, min_prompt_x, {
                    {"D-PAD", tr(pt, "Mover", "Move"), false},
                    {"A", tr(pt, "Abrir", "Open"), true},
                    {"B", tr(pt, "Fechar", "Close"), true},
                });
            }
        } else {
            if (kb) {
                draw_badge_prompt_strip(ui, w - kMarginX, prompt_cy, min_prompt_x, {
                    {"ENTER", tr(pt, "Abrir", "Open"), false},
                    {"S", tr(pt, "Sala VR", "VR Room"), false},
                    {"MOUSE", tr(pt, "Girar", "Orbit"), false},
                });
            } else {
                draw_badge_prompt_strip(ui, w - kMarginX, prompt_cy, min_prompt_x, {
                    {"A", tr(pt, "Abrir", "Open"), true},
                    {"X", tr(pt, "Sala VR", "VR Room"), true},
                    {"RS", tr(pt, "Girar", "Orbit"), true},
                });
            }
        }
    }

    void render_more_drawer(Ui& ui, float w, float dock_y) {
        using namespace ui_v4;
        if (more_items_.empty()) return;

        const float pad_y = 4.0f;
        const float drawer_h = float(more_items_.size()) * kDrawerRowH + pad_y * 2.0f;
        float anchor_x = kMarginX;
        if (dock_rects_.size() >= 4) anchor_x = dock_rects_[3].x;
        const float drawer_x = std::clamp(anchor_x, kMarginX, w - kMarginX - kDrawerWidth);
        const float drawer_y = std::max(kTopY + kTopStripH + 6.0f, dock_y - 6.0f - drawer_h);

        more_drawer_rect_ = UiRect{drawer_x, drawer_y, kDrawerWidth, drawer_h};
        // Solid opaque drawer surface (#0A0E16) — zero ghosting over the 3D showroom.
        ui.fill_round(more_drawer_rect_.x, more_drawer_rect_.y, more_drawer_rect_.w, more_drawer_rect_.h, kRadius,
                      kDrawerBg);
        ui.frame_round(more_drawer_rect_.x, more_drawer_rect_.y, more_drawer_rect_.w, more_drawer_rect_.h, kRadius,
                       1.0f, kHair2);
        ui.fill(more_drawer_rect_.x, more_drawer_rect_.y, more_drawer_rect_.w, 2.0f, kGtRed);

        const float body_h = Ui::text_scaled_height(TextScale::Body);
        const float meta_h = Ui::text_scaled_height(TextScale::Meta);

        more_item_rects_.clear();
        more_item_rects_.reserve(more_items_.size());
        for (size_t i = 0; i < more_items_.size(); ++i) {
            const float ry = drawer_y + pad_y + float(i) * kDrawerRowH;
            const UiRect row{drawer_x + 1.0f, ry, kDrawerWidth - 2.0f, kDrawerRowH};
            more_item_rects_.push_back(row);

            const bool focused = (int(i) == more_sel_);
            const bool hovered = (int(i) == hover_more_);
            if (focused) {
                ui.fill(row.x, row.y, row.w, row.h, kRowFocus);
                ui.fill(row.x, row.y + 4.0f, 2.5f, row.h - 8.0f, kGtRed);
            } else if (hovered) {
                ui.fill(row.x, row.y, row.w, row.h, kRowHover);
            }

            if (i + 1 < more_items_.size()) {
                ui.fill(row.x + 10.0f, row.bottom() - 1.0f, row.w - 20.0f, 1.0f, kHair1);
            }

            const float ty = std::floor(row.y + (row.h - body_h) * 0.5f);
            float note_space = 0.0f;
            if (!more_items_[i].note.empty()) {
                const std::string note = Ui::elide_scaled(more_items_[i].note, 82.0f, TextScale::Meta);
                note_space = std::ceil(Ui::text_scaled_width(note, TextScale::Meta)) + 10.0f;
                const float ny = std::floor(row.y + (row.h - meta_h) * 0.5f);
                ui.text_scaled_right(row.right() - 10.0f, ny, note, TextScale::Meta, focused ? kInk2 : kInk3);
            }
            const float lbl_max = std::max(40.0f, row.w - 22.0f - note_space);
            ui.text_scaled(row.x + 11.0f, ty, Ui::clip_scaled(more_items_[i].label, lbl_max, TextScale::Body),
                           TextScale::Body, (focused || hovered) ? kInk1 : kInk2);
        }
    }

    // -----------------------------------------------------------------------
    // Developer tools mode (developer_ = true; preserves exact item indices 0=Cars, 1=Courses)

    void build_developer(App& app) {
        dev_items_.clear();
        disc_ = app.disc();
        last_pt_ = ui_pt(app.config());

        size_t cars = 0, courses = 0;
        try {
            if (db::SpecDb* sdb = app.db()) {
                cars = sdb->cars().size();
                for (const db::CourseEntry& c : sdb->courses()) courses += app.vfs()->exists("crs/" + c.label);
            }
        } catch (const std::exception& e) {
            error_ = e.what();
        }
        if (cars) dev_items_.push_back({"Cars", std::to_string(cars), "Every car of the disc in 3D, with its paints.", 0});
        if (courses) dev_items_.push_back({"Courses", std::to_string(courses), "Every course of the disc in 3D.", 1});
        if (cars && courses && app.gpu()) {
            dev_items_.push_back({"Drive", "", "A race set up by hand: any course, any car, the computer's cars, the view.", 6});
        }
        if (const size_t menus =
                menu::list_projects([&app](const std::string& f) { return app.vfs()->list_dir(f); }).size()) {
            dev_items_.push_back(
                {"Menu pages", std::to_string(menus) + " projects",
                 "The game's menu projects, one at a time, with what their scripts do.", 5});
        }
        dev_items_.push_back({"Asset browser", std::to_string(app.disc()->files().size()) + " files",
                              "The disc's files: pictures, models, sounds and tables.", 2});
        if (cars) {
            const size_t own = settings::load_wheel_choice(app.save_dir()).size();
            dev_items_.push_back(
                {"Car wheel texture choice", own ? std::to_string(own) + " kept" : std::string(),
                 "The cars whose showroom wheels keep their own texture in races; every other car's takes its race wheel's colors.",
                 29});
        }
        dev_items_.push_back({"Back", "", "Back to the home screen.", 24});
        dev_sel_ = std::clamp(dev_sel_, 0, std::max(0, int(dev_items_.size()) - 1));
    }

    void update_developer(App& app) {
        const MenuInput& m = app.menu();
        if (dev_items_.empty() || disc_ != app.disc()) build_developer(app);
        if (!dev_items_.empty()) {
            dev_sel_ = std::clamp(dev_sel_ + m.vertical(), 0, int(dev_items_.size()) - 1);
        }
        bool press = m.pressed(PadButton::Cross);
        for (const RowPointer::Hit& h : dev_mouse_.read(app)) {
            dev_sel_ = std::clamp(h.row, 0, std::max(0, int(dev_items_.size()) - 1));
            press = press || h.click;
        }
        if (m.pressed(PadButton::Triangle)) {
            app.pop();
            return;
        }
        if (press && !dev_items_.empty()) {
            dispatch_action(app, dev_items_[size_t(dev_sel_)].action);
            dev_items_.clear();
        }
    }

    void render_developer(App& app, Ui& ui) {
        using namespace ui_v4;
        const bool pt = ui_pt(app.config());
        if (dev_items_.empty() || last_pt_ != pt || disc_ != app.disc()) build_developer(app);

        const float w = ui.width();
        const float h = ui.height();
        ui.fill(0.0f, 0.0f, w, h, kCanvas);

        // V4 Top bar with clickable nav-back (registered via App::set_back_button).
        float mx = 0.0f, my = 0.0f;
        const bool has_mouse = app.mouse_at(mx, my);
        const UiRect back_r = draw_nav_back(ui, kMarginX, kTopY, tr(pt, "Hub", "Hub"),
                                            has_mouse && dev_back_rect_.contains(mx, my), "B");
        dev_back_rect_ = back_r;
        app.set_back_button(back_r);

        const float title_y = std::floor(kTopY + (kTopStripH - Ui::text_scaled_height(TextScale::Title)) * 0.5f);
        ui.text_scaled(back_r.right() + 10.0f, title_y, tr(pt, "FERRAMENTAS DEV", "DEVELOPER TOOLS"),
                       TextScale::Title, kInk1);
        const float ver_y = std::floor(kTopY + (kTopStripH - Ui::text_scaled_height(TextScale::Meta)) * 0.5f);
        ui.text_scaled_right(w - kMarginX, ver_y, GT4R_VERSION, TextScale::Meta, kInk3);
        ui.fill(kMarginX, kTopY + kTopStripH + 4.0f, w - kMarginX * 2.0f, 1.0f, kHair2);

        // Disc header.
        const DiscInfo& d = app.disc()->info();
        ui.text_scaled(kMarginX, 40.0f, d.description, TextScale::Tab, kInk1);
        const std::string disc_sub =
            (d.serial.empty() ? std::string() : d.key + "  v" + d.version) +
            (d.verified ? ""
                        : d.modified ? tr(pt, "  (cópia modificada)", "  (a modified copy)")
                                     : tr(pt, "  (versão não verificada)", "  (not a tested release)"));
        ui.text_scaled(kMarginX, 55.0f, disc_sub, TextScale::Meta, kInk3);

        // Developer list rows.
        const float row_h = 24.0f;
        const float list_x = kMarginX;
        const float list_y = 78.0f;
        const float list_w = 300.0f;
        const float body_h = Ui::text_scaled_height(TextScale::Body);
        const float meta_h = Ui::text_scaled_height(TextScale::Meta);

        dev_mouse_.begin();
        for (size_t i = 0; i < dev_items_.size(); ++i) {
            const float ry = list_y + float(i) * row_h;
            const bool on = int(i) == dev_sel_;
            const UiRect box{list_x, ry, list_w, row_h - 2.0f};
            if (on) {
                ui.fill_round(box.x, box.y, box.w, box.h, kRadius, kRowFocus);
                ui.frame_round(box.x, box.y, box.w, box.h, kRadius, 1.0f, kHair3);
                ui.fill(box.x, box.y + 3.0f, 2.5f, box.h - 6.0f, kGtRed);
            } else {
                ui.fill_round(box.x, box.y, box.w, box.h, kRadius, kTileBg);
                ui.frame_round(box.x, box.y, box.w, box.h, kRadius, 1.0f, kHair1);
            }
            const float ty = std::floor(box.y + (box.h - body_h) * 0.5f);
            ui.text_scaled(box.x + 11.0f, ty, dev_items_[i].label, TextScale::Body, on ? kInk1 : kInk2);
            if (!dev_items_[i].note.empty()) {
                const float ny = std::floor(box.y + (box.h - meta_h) * 0.5f);
                ui.text_scaled_right(box.right() - 10.0f, ny, Ui::elide_scaled(dev_items_[i].note, 130.0f, TextScale::Meta),
                                     TextScale::Meta, on ? kInk2 : kInk3);
            }
        }
        dev_mouse_.rows(0, 0, int(dev_items_.size()), list_x, list_y, list_w, row_h);

        // Right detail column (help + disc/runtime errors).
        const float info_x = list_x + list_w + 22.0f;
        const float info_w = std::max(120.0f, w - kMarginX - info_x);
        float iy = list_y + 2.0f;
        if (!dev_items_.empty()) {
            const Item& cur = dev_items_[size_t(std::clamp(dev_sel_, 0, int(dev_items_.size()) - 1))];
            for (const std::string& line : Ui::wrap_scaled(cur.help, info_w, TextScale::Body)) {
                ui.text_scaled(info_x, iy, line, TextScale::Body, kInk2);
                iy += body_h + 4.0f;
            }
        }
        if (!d.problem.empty()) {
            iy += 8.0f;
            for (const std::string& line : Ui::wrap_scaled(d.problem, info_w, TextScale::Meta)) {
                ui.text_scaled(info_x, iy, line, TextScale::Meta, kCoral);
                iy += meta_h + 3.0f;
            }
        }
        const std::string err = error_.empty() ? app.last_error() : error_;
        if (!err.empty()) {
            iy += 8.0f;
            for (const std::string& line : Ui::wrap_scaled(err, info_w, TextScale::Meta)) {
                ui.text_scaled(info_x, iy, line, TextScale::Meta, kCoral);
                iy += meta_h + 3.0f;
            }
        }

        // Bottom bar strictly on TextScale::Meta with crisp vector badges.
        const float foot_h = 22.0f;
        const float foot_y = h - foot_h;
        ui.fill(0.0f, foot_y, w, foot_h, kPlateDark);
        ui.fill(0.0f, foot_y, w, 1.0f, kHair2);
        if (Ui::prompts_keyboard()) {
            draw_badge_prompt_strip(ui, w - kMarginX, foot_y + foot_h * 0.5f, kMarginX, {
                {tr(pt, "SETAS", "ARROWS"), tr(pt, "Selecionar", "Select"), false},
                {"ENTER", tr(pt, "Abrir", "Open"), false},
                {"ESC", tr(pt, "Voltar", "Back"), false},
            });
        } else {
            draw_badge_prompt_strip(ui, w - kMarginX, foot_y + foot_h * 0.5f, kMarginX, {
                {"D-PAD", tr(pt, "Selecionar", "Select"), false},
                {"A", tr(pt, "Abrir", "Open"), true},
                {"B", tr(pt, "Voltar", "Back"), true},
            });
        }
    }

    // Shared state
    bool developer_ = false;
    bool last_pt_ = true;
    const Disc* disc_ = nullptr;
    u32 mods_generation_ = 0;
    std::string config_fp_;
    std::string error_;

    // Main Hub state
    ShowroomStage stage_;
    LoftTheme active_theme_ = LoftTheme::F1Garage;
    std::shared_ptr<CarCatalog> catalog_;
    HubHeroState hero_;
    std::unique_ptr<menu::Runtime> race_menus_;

    FocusZone focus_zone_ = FocusZone::HeroCta;
    int dock_sel_ = 0;
    int room_sel_ = 0;
    int more_sel_ = 0;
    bool more_open_ = false;

    bool hover_cta_ = false;
    int hover_dock_ = -1;
    int hover_room_ = -1;
    int hover_more_ = -1;

    float last_ui_w_ = 640.0f;
    float last_dock_y_ = 320.0f;
    UiRect cta_rect_{};
    UiRect more_drawer_rect_{};
    std::vector<DockEntry> dock_items_;
    std::vector<UiRect> dock_rects_;
    std::vector<UiRect> room_rects_;
    std::vector<Item> more_items_;
    std::vector<UiRect> more_item_rects_;

    // Developer Tools state
    std::vector<Item> dev_items_;
    RowPointer dev_mouse_;
    int dev_sel_ = 0;
    UiRect dev_back_rect_{};
};

} // namespace

std::unique_ptr<Screen> make_hub_screen(bool developer) { return std::make_unique<HubScreen>(developer); }

} // namespace gt4r
