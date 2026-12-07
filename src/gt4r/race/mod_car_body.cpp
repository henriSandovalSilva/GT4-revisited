#include "gt4r/race/mod_car_body.h"

#include "gt4r/formats/db/car_parts.h"
#include "gt4r/formats/db/mod_cars.h"
#include "gt4r/formats/db/mod_wheels.h"
#include "gt4r/race/car_spec.h"

#include "base/file.h"
#include "base/log.h"
#include "formats/model/wheel_model.h"
#include "vfs/mod_wheels.h"

#include <cmath>
#include <cstdio>

namespace gt4r::race {

namespace {

// A car's length, wheelbase and height (its stock CHASSIS row) and width (its paints' box), mm.
std::optional<std::array<float, 4>> dimensions(db::SpecDb& db, const std::string& label) {
    const std::optional<db::CarParts> parts = db::car_parts(db, label);
    if (!parts) return std::nullopt;
    const std::optional<db::Chassis> ch = db::Chassis::read(db::part_row(db, parts->part(db::PartTable::Chassis)));
    const std::optional<std::array<float, 4>> box = car_box(db, label);
    if (!ch || !box || !ch->length_mm || !ch->wheelbase_mm || !ch->height_mm || (*box)[1] <= 0) return std::nullopt;
    return std::array<float, 4>{float(ch->length_mm), float(ch->wheelbase_mm), (*box)[1] * 1000.0f, float(ch->height_mm)};
}

} // namespace

std::string ModCarBody::key() const {
    char tail[160];
    const int n = std::snprintf(tail, sizeof tail, "|%.0f %.0f %.0f %.0f|%.3f %.3f %.3f|%.3f",
                                fit ? fit->to_length : 0.0, fit ? fit->to_wheelbase : 0.0,
                                fit ? fit->to_width : 0.0, fit ? fit->to_height : 0.0,
                                paint ? (*paint)[0] : -1.0, paint ? (*paint)[1] : -1.0, paint ? (*paint)[2] : -1.0,
                                double(lower));
    // (its [lamps]: two cars of one body may place them apart)
    std::string k;
    k.reserve(glb_path.size() + (n > 0 ? size_t(n) : 0) + 64);
    k += glb_path;
    if (n > 0 && size_t(n) < sizeof tail) {
        k.append(tail, size_t(n));
    } else if (n > 0) {
        std::string extra(size_t(n) + 1, '\0');
        std::snprintf(extra.data(), extra.size(), "|%.0f %.0f %.0f %.0f|%.3f %.3f %.3f|%.3f",
                      fit ? fit->to_length : 0.0, fit ? fit->to_wheelbase : 0.0,
                      fit ? fit->to_width : 0.0, fit ? fit->to_height : 0.0,
                      paint ? (*paint)[0] : -1.0, paint ? (*paint)[1] : -1.0, paint ? (*paint)[2] : -1.0,
                      double(lower));
        k.append(extra.data(), size_t(n));
    }
    for (size_t l = 0; l < 3; ++l) {
        char t[48];
        if (lamps.scale[l]) std::snprintf(t, sizeof t, "|s%zu %.4g %.4g", l, double((*lamps.scale[l])[0]), double((*lamps.scale[l])[1])), k += t;
        if (!lamps.lists[l]) continue;
        k += "|" + std::to_string(l) + ":";
        for (const gt3r::race::LampSpec& s : *lamps.lists[l]) {
            auto add = [&](const float* v, size_t n) {
                for (size_t i = 0; i < n; ++i) std::snprintf(t, sizeof t, " %.4g", double(v[i])), k += t;
            };
            add(s.pos.data(), 3);
            for (const auto* o : {&s.faces, &s.across, &s.test, &s.color}) k += *o ? (add((*o)->data(), 3), "v") : "-";
            if (s.scale) add(s.scale->data(), 2);
            std::snprintf(t, sizeof t, ";%d %d %d %d %.4g,", s.power.value_or(-1), s.fade ? int(*s.fade) : -1, s.spoiler ? int(*s.spoiler) : -1,
                          s.flash ? s.flash->first : -1, s.flash ? double(s.flash->second) : 0.0);
            k += t;
        }
    }
    if (!wheel_key.empty()) k += "|w:" + wheel_key;
    if (cockpit_seat || hide_driver_in_vr || has_interior) {
        char c[64];
        std::snprintf(c, sizeof c, "|ck%d%d", int(hide_driver_in_vr), int(has_interior));
        k += c;
        if (cockpit_seat) {
            std::snprintf(c, sizeof c, " %.3f %.3f %.3f", double((*cockpit_seat)[0]), double((*cockpit_seat)[1]), double((*cockpit_seat)[2]));
            k += c;
        }
    }
    return k;
}

std::optional<ModCarBody> mod_car_body(db::SpecDb& db, const std::string& label, bool menu, int time_of_day, int paint) {
    const db::ModCarDef* d = db.mod_cars().def(label);
    if (!d) return std::nullopt;
    ModCarBody out;
    if (const std::string path = d->model_path(menu, time_of_day); !path.empty()) {
        if (std::optional<Bytes> f = gt3r::read_host_file(path)) {
            out.glb = std::make_shared<const Bytes>(std::move(*f));
            out.glb_path = path;
            out.lower = d->model_lower_mm * 0.001f;
            out.lamps = d->lamps;
            if (!d->paints.empty()) {
                const std::array<u8, 3>& c = d->paints[size_t(std::max(paint, 0)) % d->paints.size()].second;
                out.paint = std::array<float, 3>{c[0] / 255.0f, c[1] / 255.0f, c[2] / 255.0f};
            }
        } else {
            LOG_WARN("Mod car %s: its body %s is not read: the body car's is drawn", label.c_str(), path.c_str());
        }
    }
    // The borrowed body stretched to the car's dimensions (a body of its own is made to them).
    if (!out.glb && d->fit_body) {
        const std::string body = d->body.empty() ? d->donor : d->body;
        const std::optional<std::array<float, 4>> from = dimensions(db, body), to = dimensions(db, label);
        bool differs = false;
        if (from && to)
            for (size_t i = 0; i < 4; ++i) differs = differs || std::fabs((*to)[i] / (*from)[i] - 1.0f) > 0.002f;
        if (differs) {
            gt3r::BodyFit f;
            f.from_length = (*from)[0], f.from_wheelbase = (*from)[1], f.from_width = (*from)[2], f.from_height = (*from)[3];
            f.to_length = (*to)[0], f.to_wheelbase = (*to)[1], f.to_width = (*to)[2], f.to_height = (*to)[3];
            out.fit = f;
        }
    }
    if (!d->wheel.empty()) {
        if (const std::string wp = d->wheel_path(); !wp.empty()) {
            if (std::optional<Bytes> f = gt3r::read_host_file(wp)) {
                out.wheel = std::make_shared<const Bytes>(std::move(*f));
                out.wheel_key = wp;
            } else {
                LOG_WARN("Mod car %s: its wheel %s is not read: the body car's wheels are kept", label.c_str(), wp.c_str());
            }
        } else {
            // [model] wheel = <label>: look up a loaded mod wheel (.ini), else a local wheels/<label>.ini in the car's mod.
            std::string ini_file, mod_id = d->mod;
            for (const db::ModWheelStatus& s : db.mod_wheels().statuses()) {
                if (s.loaded() && s.label == d->wheel) {
                    ini_file = s.file, mod_id = s.mod;
                    break;
                }
            }
            if (ini_file.empty()) {
                const std::string local = d->folder() + "wheels/" + d->wheel + ".ini";
                if (gt3r::read_host_file(local)) ini_file = local;
            }
            if (!ini_file.empty()) {
                const gt3r::ModWheelDef w = gt3r::load_mod_wheel(ini_file, mod_id, db::mod_folder_of(ini_file, "wheels"));
                auto read_rim = [&](const std::string& p) -> std::shared_ptr<const Bytes> {
                    if (p.empty() || !gt3r::disc_rim(p).empty()) return nullptr;
                    std::optional<Bytes> bytes = gt3r::read_host_file(p);
                    if (!bytes) return nullptr;
                    if (w.shape.any() && gt3r::is_glb_rim(*bytes)) *bytes = gt3r::wrap_shaped_rim(*bytes, w.shape);
                    return std::make_shared<const Bytes>(std::move(*bytes));
                };
                if (w.error.empty()) {
                    const std::string& main_file = menu ? w.menu_file() : w.race_file();
                    out.wheel = read_rim(main_file);
                    if (!menu && w.menu_file() != w.race_file()) out.showroom_wheel = read_rim(w.menu_file());
                    if (out.wheel) out.wheel_key = d->wheel + (menu ? ":m" : ":r");
                } else {
                    LOG_WARN("Mod car %s: wheel '%s': %s", label.c_str(), d->wheel.c_str(), w.error.c_str());
                }
            } else {
                const db::Labels* cars = db.labels("GENERIC_CAR");
                if (!cars || !cars->id(d->wheel))
                    LOG_WARN("Mod car %s: [model] wheel '%s' not found as a .glb, mod wheel, or catalog car", label.c_str(), d->wheel.c_str());
            }
        }
    }
    if (d->cockpit.any()) {
        out.cockpit_seat = d->cockpit.seat;
        out.hide_driver_in_vr = d->cockpit.hide_driver_in_vr;
        out.has_interior = d->cockpit.has_interior;
    }
    if (!out.glb && !out.wheel && !out.fit && !d->cockpit.any()) return std::nullopt;
    return out;
}

} // namespace gt4r::race
