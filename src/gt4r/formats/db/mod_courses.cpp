#include "gt4r/formats/db/mod_courses.h"

#include "gt4r/formats/db/mod_cars.h"

#include "base/config.h"
#include "base/file.h"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <set>

namespace gt4r::db {

namespace {

using gt3r::IniDocument;
using gt3r::to_lower;
using gt3r::trim;

void put32(Bytes& b, size_t o, u32 v) {
    if (o + 4 <= b.size())
        for (size_t i = 0; i < 4; ++i) b[o + i] = u8(v >> (8 * i));
}

std::string value_text(std::string_view v) {
    for (size_t i = 1; i < v.size(); ++i)
        if ((v[i] == ';' || v[i] == '#') && (v[i - 1] == ' ' || v[i - 1] == '\t')) {
            v = v.substr(0, i);
            break;
        }
    return std::string(trim(v));
}

bool valid_label(const std::string& l) {
    if (l.empty() || l.size() > 40) return false;
    for (char c : l)
        if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_')) return false;
    return true;
}

std::optional<double> parse_number(std::string_view s) {
    const std::string t(trim(s));
    if (t.empty()) return std::nullopt;
    char* end = nullptr;
    const double v = std::strtod(t.c_str(), &end);
    if (!end || *end || !std::isfinite(v) || std::fabs(v) > 1e9) return std::nullopt;
    return v;
}

bool parse_bool(std::string_view s) {
    const std::string l = to_lower(trim(s));
    return l == "1" || l == "true" || l == "yes" || l == "on";
}

std::optional<std::array<float, 3>> parse_rgb(std::string_view s) {
    const std::string t(trim(s));
    if (t.size() == 7 && t[0] == '#') {
        char* end = nullptr;
        const unsigned long hex = std::strtoul(t.c_str() + 1, &end, 16);
        if (end && *end == '\0')
            return std::array<float, 3>{float((hex >> 16) & 0xFF) / 255.0f, float((hex >> 8) & 0xFF) / 255.0f, float(hex & 0xFF) / 255.0f};
        return std::nullopt;
    }
    std::vector<float> vals;
    std::string cur;
    for (char c : t) {
        if (c == ',' || c == ' ' || c == '\t') {
            if (!cur.empty()) {
                if (const auto v = parse_number(cur)) vals.push_back(float(*v));
                else return std::nullopt;
                cur.clear();
            }
        } else {
            cur.push_back(c);
        }
    }
    if (!cur.empty()) {
        if (const auto v = parse_number(cur)) vals.push_back(float(*v));
        else return std::nullopt;
    }
    if (vals.size() != 3) return std::nullopt;
    // Allow 0..255 if any channel > 1.0
    const float scale = (vals[0] > 1.0f || vals[1] > 1.0f || vals[2] > 1.0f) ? (1.0f / 255.0f) : 1.0f;
    return std::array<float, 3>{std::clamp(vals[0] * scale, 0.0f, 1.0f),
                                std::clamp(vals[1] * scale, 0.0f, 1.0f),
                                std::clamp(vals[2] * scale, 0.0f, 1.0f)};
}

std::string stem_of(std::string_view path) {
    std::string name(path.substr(mod_file_name_at(path)));
    if (name.size() > 4 && to_lower(name.substr(name.size() - 4)) == ".ini") name.resize(name.size() - 4);
    return to_lower(name);
}

std::string resolve_mod_asset_path(const std::string& ini_file, const std::string& rel) {
    if (rel.empty()) return {};
    // Try relative to the mod root first (e.g. "courses/spa.glb"), then relative to the ini's folder (e.g. "spa.glb").
    const std::string mod_root = mod_folder_of(ini_file, "courses");
    if (!mod_root.empty()) {
        const std::string p = mod_root + rel;
        if (gt3r::host_path_exists(p)) return p;
    }
    const size_t at = mod_file_name_at(ini_file);
    const std::string dir = ini_file.substr(0, at);
    const std::string p2 = dir + rel;
    if (gt3r::host_path_exists(p2)) return p2;
    return mod_root.empty() ? p2 : mod_root + rel;
}

} // namespace

std::optional<ModCourseDef> parse_mod_course(std::string_view text, std::string_view fallback_label,
                                             std::string* error, std::vector<std::string>* warnings) {
    auto fail = [&](const std::string& msg) -> std::optional<ModCourseDef> {
        if (error) *error = msg;
        return std::nullopt;
    };
    const IniDocument ini = IniDocument::parse(text);
    ModCourseDef d;
    d.label = to_lower(value_text(ini.get("course", "label").value_or(std::string(fallback_label))));
    if (!valid_label(d.label)) return fail("invalid course label '" + d.label + "' (use lowercase a-z, 0-9, _)");
    d.name = value_text(ini.get("course", "name").value_or(d.label));
    if (d.name.empty()) d.name = d.label;
    if (auto donor = ini.get("course", "donor")) {
        const std::string v = to_lower(value_text(*donor));
        if (!v.empty()) d.donor = v;
    }
    d.glb = value_text(ini.get("course", "glb").value_or(ini.get("course", "model").value_or("")));
    if (d.glb.empty()) return fail("missing [course] glb");
    d.ai_line = value_text(ini.get("course", "ai_line").value_or(ini.get("course", "ai_file").value_or("")));

    if (auto surf = ini.get("course", "surface")) {
        const std::string v = to_lower(value_text(*surf));
        if (v == "dry" || v == "asphalt" || v == "tarmac" || v == "0") d.surface = 0;
        else if (v == "wet" || v == "1") d.surface = 1;
        else if (v == "dirt" || v == "gravel" || v == "2") d.surface = 2;
        else if (v == "snow" || v == "ice" || v == "3") d.surface = 3;
        else if (warnings) warnings->push_back("unknown [course] surface '" + v + "'");
    }
    if (auto mc = ini.get("course", "max_cars")) {
        if (const auto n = parse_number(value_text(*mc))) d.max_cars = u8(std::clamp(std::lround(*n), 1L, 6L));
        else if (warnings) warnings->push_back("invalid [course] max_cars");
    }

    auto read_float = [&](const char* key, float& out, float lo, float hi) {
        if (auto v = ini.get("environment", key)) {
            if (const auto n = parse_number(value_text(*v))) out = std::clamp(float(*n), lo, hi);
            else if (warnings) warnings->push_back(std::string("invalid [environment] ") + key);
        }
    };
    auto read_rgb = [&](const char* key, std::array<float, 3>& out, bool* was_set = nullptr) {
        if (auto v = ini.get("environment", key)) {
            if (const auto c = parse_rgb(value_text(*v))) {
                out = *c;
                if (was_set) *was_set = true;
            } else if (warnings) {
                warnings->push_back(std::string("invalid [environment] ") + key);
            }
        }
    };

    read_float("far_clip", d.far_clip, 100.0f, 50000.0f);
    read_float("sun_elevation", d.sun_elevation, -10.0f, 89.0f);
    read_float("sun_azimuth", d.sun_azimuth, -360.0f, 360.0f);
    read_rgb("sun_color", d.sun_color);
    read_rgb("ambient_color", d.ambient_color);
    read_rgb("sky_color", d.sky_color);
    read_rgb("horizon_color", d.horizon_color);
    read_rgb("ground_color", d.ground_color);
    read_rgb("fog_color", d.fog_color, &d.fog_color_set);
    if (!d.fog_color_set) d.fog_color = d.horizon_color;
    read_float("fog_distance", d.fog_distance, 0.0f, 50000.0f);
    read_float("fog_min", d.fog_min, 0.0f, 2.0f);
    read_float("shadow_alpha", d.shadow_alpha, 0.0f, 1.0f);
    read_float("shadow_length", d.shadow_length, 0.0f, 10.0f);
    if (auto night = ini.get("environment", "night")) d.night = parse_bool(value_text(*night));

    return d;
}

ModCourses ModCourses::build(SpecDb& db, std::string_view list) {
    std::vector<ModCourseDef> defs;
    ModCourses out;
    for (size_t at = 0; at < list.size();) {
        size_t end = list.find('\n', at);
        if (end == std::string_view::npos) end = list.size();
        const std::string_view line = list.substr(at, end - at);
        at = end + 1;
        const size_t tab = line.find('\t');
        if (tab == std::string_view::npos) continue;
        const std::string mod(line.substr(0, tab));
        const std::string file(line.substr(tab + 1));
        if (!mod_file_in(file, "courses")) continue;
        const std::string fallback = stem_of(file);
        const std::optional<Bytes> raw = gt3r::read_host_file(file);
        if (!raw) {
            out.statuses_.push_back({mod, file, fallback, {}, {}, "cannot read file", {}});
            continue;
        }
        std::string err;
        std::vector<std::string> warn;
        std::optional<ModCourseDef> def =
            parse_mod_course(std::string_view(reinterpret_cast<const char*>(raw->data()), raw->size()), fallback, &err, &warn);
        if (!def) {
            out.statuses_.push_back({mod, file, fallback, {}, {}, err, std::move(warn)});
            continue;
        }
        def->mod = mod;
        def->file = file;
        def->glb_path = resolve_mod_asset_path(file, def->glb);
        if (!gt3r::host_path_exists(def->glb_path)) {
            out.statuses_.push_back({mod, file, def->label, def->name, def->donor, "missing glb file: " + def->glb_path, std::move(warn)});
            continue;
        }
        if (!def->ai_line.empty()) {
            def->ai_line_path = resolve_mod_asset_path(file, def->ai_line);
            if (!gt3r::host_path_exists(def->ai_line_path)) {
                warn.push_back("missing ai_line file: " + def->ai_line_path);
                def->ai_line_path.clear();
            }
        }
        defs.push_back(std::move(*def));
    }
    ModCourses built = build(db, std::move(defs));
    // Preserve parse/read errors from above.
    built.statuses_.insert(built.statuses_.begin(), out.statuses_.begin(), out.statuses_.end());
    return built;
}

ModCourses ModCourses::build(SpecDb& db, std::vector<ModCourseDef> defs) {
    ModCourses out;
    if (defs.empty()) return out;

    const Table* course_table = db.table("COURSE");
    const Labels* course_labels = db.labels("COURSE");
    if (!course_table || !course_labels) {
        for (const ModCourseDef& d : defs)
            out.statuses_.push_back({d.mod, d.file, d.label, d.name, d.donor, "disc has no COURSE table", {}});
        return out;
    }

    // Later mod in priority order wins for the same label.
    std::map<std::string, size_t> winner;
    for (size_t i = 0; i < defs.size(); ++i) winner[defs[i].label] = i;

    // Collect every COURSE_NAME_<lang> table on this disc and record current pool sizes.
    std::vector<std::pair<std::string, std::string>> name_tables; // (table, pool)
    for (const std::string& t : db.table_names()) {
        if (t.rfind("COURSE_NAME_", 0) == 0) {
            const std::string pool = t.substr(12) + "_StrDB";
            if (const Strings* s = db.strings(pool)) {
                out.pool_sizes_[pool] = s->strings.size();
                name_tables.emplace_back(t, pool);
            }
        }
    }

    auto pool_index = [&](const std::string& pool, const std::string& text) -> u32 {
        const size_t base = out.pool_sizes_[pool];
        std::vector<std::string>& added = out.strings_[pool];
        const u32 idx = u32(base + added.size());
        added.push_back(text);
        return idx;
    };

    std::set<u32> used_ids;
    for (size_t i = 0; i < defs.size(); ++i) {
        const ModCourseDef& d = defs[i];
        ModCourseStatus st{d.mod, d.file, d.label, d.name, d.donor, {}, {}};
        if (winner[d.label] != i) {
            st.error = "overridden by a higher-priority mod";
            out.statuses_.push_back(std::move(st));
            continue;
        }
        if (course_labels->id(d.label)) {
            st.error = "label '" + d.label + "' already exists on the disc";
            out.statuses_.push_back(std::move(st));
            continue;
        }
        const std::optional<u32> donor_id = course_labels->id(d.donor);
        if (!donor_id) {
            st.error = "donor course '" + d.donor + "' not found on the disc";
            out.statuses_.push_back(std::move(st));
            continue;
        }
        const ByteSpan donor_row = course_table->row(*donor_id);
        if (donor_row.empty()) {
            st.error = "donor course '" + d.donor + "' has no COURSE row";
            out.statuses_.push_back(std::move(st));
            continue;
        }

        u32 id = mod_row_id(d.label, "COURSE", 0);
        for (u32 n = 1; used_ids.count(id) || !course_table->row(id).empty(); ++n) id = mod_row_id(d.label, "COURSE", n);
        used_ids.insert(id);

        Bytes row(donor_row.begin(), donor_row.end());
        if (d.surface && row.size() > 0x10) row[0x10] = *d.surface;
        if (d.max_cars && row.size() > 0x11) row[0x11] = *d.max_cars;

        out.rows_["COURSE"].emplace_back(id, std::move(row));
        out.labels_["COURSE"].emplace_back(d.label, id);

        for (const auto& [table, pool] : name_tables) {
            const u32 str_idx = pool_index(pool, d.name);
            Bytes nb(4, 0);
            put32(nb, 0, str_idx);
            out.rows_[table].emplace_back(id, std::move(nb));
            out.labels_[table].emplace_back(d.label, id);
        }

        out.defs_[d.label] = d;
        out.statuses_.push_back(std::move(st));
    }
    return out;
}

const ModCourseDef* ModCourses::find(std::string_view label) const {
    const auto it = defs_.find(std::string(label));
    return it != defs_.end() ? &it->second : nullptr;
}

std::vector<std::string> ModCourses::labels() const {
    std::vector<std::string> out;
    out.reserve(defs_.size());
    for (const auto& [k, _] : defs_) out.push_back(k);
    return out;
}

void ModCourses::extend(const std::string& table, Table& t) const {
    if (const auto it = rows_.find(table); it != rows_.end() && !it->second.empty()) t.add_rows(it->second);
}

void ModCourses::extend(const std::string& table, Labels& l) const {
    if (const auto it = labels_.find(table); it != labels_.end())
        l.entries.insert(l.entries.end(), it->second.begin(), it->second.end());
}

void ModCourses::extend(const std::string& pool, Strings& s) const {
    const auto it = strings_.find(pool);
    const auto size = pool_sizes_.find(pool);
    if (it == strings_.end() || size == pool_sizes_.end() || s.strings.size() != size->second) return;
    s.strings.insert(s.strings.end(), it->second.begin(), it->second.end());
}

} // namespace gt4r::db
