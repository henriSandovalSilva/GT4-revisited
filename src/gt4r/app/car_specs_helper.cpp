#include "gt4r/app/car_specs_helper.h"

#include "base/log.h"
#include "gt4r/formats/db/car_parts.h"
#include "gt4r/formats/db/mod_cars.h"
#include "gt4r/formats/db/specdb.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <string_view>

namespace gt4r {

namespace {

constexpr float kKwToPs = 1.0f / 0.73549875f; // 1 kW = 1.3596216 PS (cv)
constexpr float kPsToHp = 0.98632007f;        // 1 PS = 0.98632007 mechanical HP
constexpr float kKgfmToNm = 9.80665f;
constexpr const char* kDash = "\xE2\x80\x94"; // UTF-8 em-dash "—" for unavailable metrics

std::string format_int_thousands(int value, char sep) {
    const std::string raw = std::to_string(std::max(0, value));
    if (raw.size() <= 3) return raw;
    std::string out;
    out.reserve(raw.size() + raw.size() / 3);
    const size_t rem = raw.size() % 3;
    for (size_t i = 0; i < raw.size(); ++i) {
        if (i > 0 && ((i - rem) % 3 == 0)) out.push_back(sep);
        out.push_back(raw[i]);
    }
    return out;
}

const char* drive_code_name(u8 code) {
    static constexpr const char* kDrives[5] = {"FR", "FF", "4WD", "MR", "RR"};
    return code < 5 ? kDrives[code] : nullptr;
}

std::optional<std::string> clean_spec_text(std::string_view raw) {
    while (!raw.empty() && (raw.front() == ' ' || raw.front() == '\t' || raw.front() == '\r' || raw.front() == '\n'))
        raw.remove_prefix(1);
    while (!raw.empty() && (raw.back() == ' ' || raw.back() == '\t' || raw.back() == '\r' || raw.back() == '\n'))
        raw.remove_suffix(1);
    if (raw.empty()) return std::nullopt;
    for (char c : raw) {
        if (c != '-' && c != '?') return std::string(raw);
    }
    return std::nullopt;
}

ByteSpan stock_part_row(db::SpecDb& db, const std::optional<db::CarParts>& parts, const std::string& car_label,
                        db::PartTable table, const char* table_name, const char* prefix) {
    if (parts) {
        const ByteSpan row = db::part_row(db, parts->part(table));
        if (!row.empty()) return row;
    }
    const db::Table* t = db.table(table_name);
    const db::Labels* l = db.labels(table_name);
    if (!t || !l) return {};
    std::optional<u32> id = db.default_part(car_label, l->table_id);
    if (!id && prefix) {
        const std::string start = std::string(prefix) + car_label;
        std::optional<std::pair<std::string, u32>> best;
        for (const auto& [label, row_id] : l->entries) {
            if (label.compare(0, start.size(), start) == 0 &&
                (label.size() == start.size() || label[start.size()] == '_') &&
                (!best || label < best->first)) {
                best.emplace(label, row_id);
            }
        }
        if (best) id = best->second;
    }
    return id ? t->row(*id) : ByteSpan{};
}

void apply_mod_car_specs(const db::ModCarDef& mod, CarSpecs& out) {
    out.is_mod = true;
    out.is_electric = mod.electric;
    if (mod.year && *mod.year >= 1880 && *mod.year <= 2100) out.year = int(*mod.year);
    if (mod.category && *mod.category < 4) out.category = int(*mod.category);
    if (mod.weight_kg && *mod.weight_kg > 0) out.weight_kg = int(*mod.weight_kg);
    if (mod.drive) {
        if (const char* name = drive_code_name(*mod.drive)) out.drivetrain = name;
    }
    const float out_factor = float(mod.output_pct && *mod.output_pct > 0 ? *mod.output_pct : 100) * 0.01f;
    if (mod.rated_kw && *mod.rated_kw > 0.0f) {
        out.power_ps = std::max(1, int(std::lround(*mod.rated_kw * kKwToPs)));
    } else if (mod.power_kw && *mod.power_kw > 0.0f) {
        out.power_ps = std::max(1, int(std::lround(*mod.power_kw * kKwToPs)));
    } else if (!mod.curve.empty()) {
        float peak_ps = 0.0f;
        for (const auto& [rpm, nm] : mod.curve) {
            peak_ps = std::max(peak_ps, (nm * out_factor) * rpm / 9549.2966f * kKwToPs);
        }
        if (peak_ps >= 1.0f) out.power_ps = int(std::lround(peak_ps));
    }
    if (mod.torque_nm && *mod.torque_nm > 0.0f) {
        out.torque_nm = std::max(1, int(std::lround(*mod.torque_nm)));
    } else if (!mod.curve.empty()) {
        float peak_nm = 0.0f;
        for (const auto& [rpm, nm] : mod.curve) {
            (void)rpm;
            peak_nm = std::max(peak_nm, nm * out_factor);
        }
        if (peak_nm >= 1.0f) out.torque_nm = int(std::lround(peak_nm));
    }
    out.aspiration = clean_spec_text(mod.aspiration_text);
    if (mod.electric && !out.aspiration) out.aspiration = "Electric";
    out.layout = clean_spec_text(mod.layout_text);
    out.displacement = clean_spec_text(mod.displacement_text);
}

void apply_specdb_fallback(db::SpecDb& db, const std::string& car_label, bool is_mod, CarSpecs& out) {
    const std::optional<db::CarParts> parts = db::car_parts(db, car_label);
    if (parts && parts->car_row.size() >= 0x13) {
        if (!out.year) {
            const u16 y = rd16(parts->car_row, 0x0C);
            if (y >= 1880 && y <= 2100) out.year = int(y);
        }
        if (!out.category) {
            const int cat = int(parts->car_row[0x11] % 100);
            if (cat < 4) out.category = cat;
        }
    }

    const db::Strings* units = db.strings("UnistrDB");
    const ByteSpan en_row = stock_part_row(db, parts, car_label, db::PartTable::Engine, "ENGINE", "en_");
    if (const std::optional<db::Engine> en = db::Engine::read(en_row)) {
        const db::Engine::Peak peak = en->peak();
        if (!out.power_ps) {
            bool catalog_hidden = false;
            if (units && en_row.size() >= 20) {
                const std::string& rpm_txt = units->at(rd32(en_row, 16));
                if (!rpm_txt.empty() && rpm_txt[0] == '-') catalog_hidden = true;
            }
            if (!catalog_hidden && en->catalog_ps > 0) out.power_ps = int(en->catalog_ps);
            else if (peak.ps >= 1.0f) out.power_ps = int(std::lround(peak.ps));
        }
        if (!out.torque_nm) {
            if (en->catalog_torque > 0)
                out.torque_nm = std::max(1, int(std::lround(float(en->catalog_torque) * 0.01f * kKgfmToNm)));
            else if (peak.kgfm >= 0.1f)
                out.torque_nm = std::max(1, int(std::lround(peak.kgfm * kKgfmToNm)));
        }
        // Never inherit donor ENGINE aspiration/layout/displacement for mod cars (e.g. a turbo GT3 mod
        // cloned from a naturally aspirated GT4 donor would otherwise display false "NA").
        if (!is_mod && units && en_row.size() >= 16) {
            if (!out.displacement) out.displacement = clean_spec_text(units->at(rd32(en_row, 0)));
            if (!out.layout) out.layout = clean_spec_text(units->at(rd32(en_row, 4)));
            if (!out.aspiration) out.aspiration = clean_spec_text(units->at(rd32(en_row, 12)));
        }
    }

    if (!out.weight_kg) {
        const ByteSpan ch_row = stock_part_row(db, parts, car_label, db::PartTable::Chassis, "CHASSIS", "ch_");
        if (ch_row.size() >= 0x0E) {
            const u16 catalog_w = rd16(ch_row, 0x0C);
            const u16 sim_w = rd16(ch_row, 0x06);
            if (catalog_w > 0) out.weight_kg = int(catalog_w);
            else if (sim_w > 0) out.weight_kg = int(sim_w);
        }
    }

    // DRIVETRAIN +0x0F validity flag prevents false "FR" on unpopulated disc rows (0x00).
    if (!out.drivetrain) {
        const ByteSpan dt_row = stock_part_row(db, parts, car_label, db::PartTable::Drivetrain, "DRIVETRAIN", "dt_");
        if (dt_row.size() > 0x10 && (dt_row[0x0F] == 1 || is_mod)) {
            if (const char* name = drive_code_name(dt_row[0x10])) out.drivetrain = name;
        }
    }
}

} // namespace

std::string CarSpecs::power_value(bool pt) const {
    const std::optional<int> v = pt ? power_ps : power_hp;
    return (v && *v > 0) ? format_int_thousands(*v, pt ? '.' : ',') : std::string(kDash);
}

std::string CarSpecs::power_text(bool pt) const {
    const std::optional<int> v = pt ? power_ps : power_hp;
    return (v && *v > 0) ? (format_int_thousands(*v, pt ? '.' : ',') + " " + power_unit(pt)) : std::string(kDash);
}

std::string CarSpecs::weight_value() const {
    return (weight_kg && *weight_kg > 0) ? format_int_thousands(*weight_kg, '.') : std::string(kDash);
}

std::string CarSpecs::weight_text() const {
    return (weight_kg && *weight_kg > 0) ? (format_int_thousands(*weight_kg, '.') + " kg") : std::string(kDash);
}

std::string CarSpecs::drivetrain_text() const {
    return (drivetrain && !drivetrain->empty()) ? *drivetrain : std::string(kDash);
}

std::string CarSpecs::ratio_text(bool pt) const {
    if (!kg_per_ps || *kg_per_ps <= 0.0f) return kDash;
    const float val = pt ? *kg_per_ps : (*kg_per_ps / kPsToHp);
    char buf[32];
    std::snprintf(buf, sizeof(buf), "%.2f", double(val));
    std::string s(buf);
    if (pt) {
        for (char& c : s) {
            if (c == '.') c = ',';
        }
    }
    return s + (pt ? " kg/cv" : " kg/hp");
}

std::string CarSpecs::category_label(bool pt) const {
    if (!category || *category < 0 || *category >= 4) return {};
    static constexpr const char* kPt[4] = {"Rua", "Corrida", "Preparado", "Conceito"};
    static constexpr const char* kEn[4] = {"Road", "Racing", "Tuned", "Concept"};
    return pt ? kPt[*category] : kEn[*category];
}

std::optional<float> CarSpecs::power_bar_fraction() const {
    if (!power_ps || *power_ps <= 0) return std::nullopt;
    return std::clamp(float(*power_ps) / 1000.0f, 0.04f, 1.0f);
}

std::optional<float> CarSpecs::lightness_bar_fraction() const {
    if (!weight_kg || *weight_kg <= 0) return std::nullopt;
    return std::clamp((2200.0f - float(*weight_kg)) / (2200.0f - 500.0f), 0.08f, 1.0f);
}

std::optional<float> CarSpecs::ratio_bar_fraction() const {
    if (!kg_per_ps || *kg_per_ps <= 0.0f) return std::nullopt;
    return std::clamp((1.0f / *kg_per_ps) / 1.35f, 0.06f, 1.0f);
}

CarSpecs read_car_specs(db::SpecDb* db, const std::string& car_label) {
    CarSpecs out;
    if (!db || car_label.empty()) return out;

    const db::ModCarDef* mod = nullptr;
    try {
        mod = db->mod_cars().def(car_label);
    } catch (const std::exception& e) {
        LOG_WARN("CarSpecs: mod_cars lookup failed for '%s': %s", car_label.c_str(), e.what());
    }

    if (mod) apply_mod_car_specs(*mod, out);
    apply_specdb_fallback(*db, car_label, mod != nullptr, out);

    if (out.power_ps && *out.power_ps > 0) {
        out.power_hp = std::max(1, int(std::lround(float(*out.power_ps) * kPsToHp)));
    } else {
        out.power_ps.reset();
        out.power_hp.reset();
    }
    if (out.weight_kg && *out.weight_kg > 0 && out.power_ps && *out.power_ps > 0) {
        out.kg_per_ps = float(*out.weight_kg) / float(*out.power_ps);
    }
    return out;
}

} // namespace gt4r
