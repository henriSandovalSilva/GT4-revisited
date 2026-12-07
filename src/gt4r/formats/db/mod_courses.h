#pragma once

// Mod courses: custom tracks defined in mods/<id>/courses/<label>.ini (docs/MOD_TRACKS.md).
//
// Each file names a donor disc course (default "tsukuba") whose COURSE row is cloned under a
// deterministic row id (mod_row_id), adds the display name to every COURSE_NAME_<language> table
// and <language>_StrDB string pool, and points to a binary glTF 2.0 (.glb) file holding the
// track's visual scenery, collision surface, walls, start grid, and checkpoints.

#include "gt4r/formats/db/specdb.h"

#include <array>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace gt4r::db {

struct ModCourseDef {
    std::string label;                  // COURSE label, e.g. "spa_francorchamps"
    std::string name;                   // display name, e.g. "Circuit de Spa-Francorchamps"
    std::string donor = "tsukuba";      // disc course whose COURSE row is cloned
    std::string mod;                    // mod directory id
    std::string file;                   // host path of the .ini file
    std::string glb;                    // relative path from [course] glb/model
    std::string glb_path;               // resolved host path to the .glb file
    std::string ai_line;                // relative path from [course] ai_line/ai_file (.csv or .ad, optional)
    std::string ai_line_path;           // resolved host path to the AI file (empty if absent)
    std::optional<u8> surface;          // COURSE +0x10: 0 dry, 1 wet, 2 dirt, 3 snow
    std::optional<u8> max_cars;         // COURSE +0x11: max grid size (1..6)

    // [environment] synthetic SunParams / Env0 settings
    float far_clip = 2000.0f;
    float sun_elevation = 38.0f;        // degrees above horizon
    float sun_azimuth = 135.0f;         // degrees around +Y
    std::array<float, 3> sun_color{1.0f, 0.96f, 0.90f};
    std::array<float, 3> ambient_color{0.38f, 0.42f, 0.48f};
    std::array<float, 3> sky_color{0.35f, 0.58f, 0.90f};
    std::array<float, 3> horizon_color{0.70f, 0.78f, 0.88f};
    std::array<float, 3> ground_color{0.20f, 0.22f, 0.18f};
    std::array<float, 3> fog_color{0.70f, 0.78f, 0.88f};
    bool fog_color_set = false;
    float fog_distance = 1400.0f;       // Env0 fog_a (m)
    float fog_min = 0.35f;              // Env0 fog_b (0..1; >= 1 disables fog)
    float shadow_alpha = 0.55f;
    float shadow_length = 1.2f;
    bool night = false;
};

struct ModCourseStatus {
    std::string mod, file, label, name, donor;
    std::string error; // empty: loaded
    std::vector<std::string> warnings;
    bool loaded() const { return error.empty(); }
};

// Parses a course .ini text; returns nullopt and sets `error` if invalid.
std::optional<ModCourseDef> parse_mod_course(std::string_view text, std::string_view fallback_label,
                                             std::string* error, std::vector<std::string>* warnings = nullptr);

class ModCourses {
public:
    // Builds from the VFS mod list (gt3r::Vfs::kModCarsList, filtering entries under courses/).
    static ModCourses build(SpecDb& db, std::string_view list);
    // Builds from pre-parsed definitions (tests/tools).
    static ModCourses build(SpecDb& db, std::vector<ModCourseDef> defs);

    bool empty() const { return defs_.empty(); }
    const std::vector<ModCourseStatus>& statuses() const { return statuses_; }
    const ModCourseDef* find(std::string_view label) const;
    std::vector<std::string> labels() const;

    void extend(const std::string& table, Table& t) const;
    void extend(const std::string& table, Labels& l) const;
    void extend(const std::string& pool, Strings& s) const;

private:
    std::vector<ModCourseStatus> statuses_;
    std::map<std::string, ModCourseDef> defs_;
    std::map<std::string, std::vector<std::pair<u32, Bytes>>> rows_;
    std::map<std::string, std::vector<std::pair<std::string, u32>>> labels_;
    std::map<std::string, std::vector<std::string>> strings_;
    std::map<std::string, size_t> pool_sizes_;
};

} // namespace gt4r::db
