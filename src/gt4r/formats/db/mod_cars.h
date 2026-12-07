#pragma once

// Mod cars: new cars a mod defines in small text files, mods/<id>/cars/<label>.ini (docs/MODDING.md "Adding cars").
//
// A file names a donor, a car on the player's disc, and what is different: dimensions, weight, engine, gearing, drive,
// tires, price, maker. The car is made of the donor's rows of Gran Turismo 4's own tables: every row its parts as sold and
// the parts that fit it name (its DEFAULT_PARTS sets, its CARS/ file) is cloned under the new car's labels where the file
// changes that table, the file's values are written over the clones, and the rows are added to the tables as the database
// reads them (SpecDb). The car then works wherever a disc car does: the race builds it from its rows, the menus read its
// name, price and paints, a save keeps it by its code.

#include "race/car_lamp_list.h"
#include "gt4r/formats/db/specdb.h"

#include <array>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <vector>

namespace gt4r::db {

// A mod file's host path, read alike with either separator (Windows' folders end in a backslash): where the file's own name
// starts, and whether it is in the mod's folder `sub` ("cars", "makers").
size_t mod_file_name_at(std::string_view file);
bool mod_file_in(std::string_view file, std::string_view sub);
// The mod's folder of a file in its folder `sub`, with its separator ("" none: the file's own folder).
std::string mod_folder_of(const std::string& file, std::string_view sub);

// One car file. Unset values keep the donor's.
struct ModCarDef {
    std::string label, name, maker, donor, body; // body: another disc car whose body and paints the car takes ([car] model)
    // An exported disc car's (car_export.h): its rows' file (from the car file's folder) and its models' name; `imported` once
    // they are what the car is made of (this disc lacks the donor).
    std::string records, model_name;
    bool imported = false;
    std::string mod, file;                       // the mod's id, the file's path (the loader's)
    std::optional<u16> year;
    std::optional<u32> price;
    std::optional<u8> category; // GENERIC_CAR +0x11: 0 normal, 1 racing, 2 tuning, 3 concept
    bool for_sale = true;       // [dealer] for_sale
    bool fit_body = true;       // [car] fit_body: the borrowed body stretched to the car's dimensions

    // [body]
    std::optional<u16> weight_kg, length_mm, width_mm, height_mm, wheelbase_mm, front_track_mm, rear_track_mm, ride_height_mm;
    std::optional<u8> front_weight_pct;
    std::optional<float> cd, frontal_area_m2;
    bool scale_suspension = true, scale_brakes = true;

    // [powertrain]
    bool electric = false;
    std::optional<float> power_kw, torque_nm, max_rpm, idle_rpm, rated_kw;
    std::vector<std::pair<float, float>> curve; // rpm, N m
    std::optional<u8> output_pct;
    std::optional<u16> sound_id;
    std::string layout_text, aspiration_text, displacement_text;

    // [drivetrain]
    std::optional<u8> drive; // DRIVETRAIN +0x10: 0 FR, 1 FF, 2 4WD, 3 MR, 4 RR
    std::optional<u8> front_torque_pct;
    std::vector<float> gears; // forward ratios, first gear on
    std::optional<float> final_drive, reverse;

    // [tires]
    struct TireSize {
        u8 width_5 = 0, aspect_5 = 0, rim_10 = 0; // as TIRESIZE keeps them: width / 5 mm, aspect / 5, rim in tenths of an inch
    };
    std::optional<TireSize> front_tire, rear_tire;
    std::optional<float> grip_pct; // the car's tires as sold: their compounds' grip, percent

    // [model] a body of its own (binary glTF, relative to the mod folder), [paints] its colors
    std::string model_file, model_menu, model_race;
    std::array<std::string, 3> model_time; // day, eve, night
    std::string wheel;
    float model_lower_mm = 0;
    gt3r::race::ModLamps lamps; // [lamps]: a body of its own's lamp glows (the engine's race/car_lamp_list.h)
    std::vector<std::pair<std::string, std::array<u8, 3>>> paints; // [paints] name = #RRGGBB, in order (a body of its own)
    // The mod's folder (the one cars/ is in), with its slash: the files the car names are under it.
    std::string folder() const;
    // The body of its own for the menus (`menu`) or a race at a time of day (0 day, 1 evening, 2 night): its host path, "" none.
    std::string model_path(bool menu, int time_of_day) const;
    // The wheel of its own when [model] wheel names a relative file path (e.g. models/wheel.glb): its host path, "" if unset or a label.
    std::string wheel_path() const;

    // [cockpit]: optional VR cockpit settings for custom mod cars with 3D interiors.
    struct Cockpit {
        std::optional<std::array<float, 3>> seat; // x, y, z metres in car frame from camera point (right, up, back)
        bool hide_driver_in_vr = false;
        bool has_interior = false; // auto-enable car_body around the VR in-car view
        bool any() const { return seat.has_value() || hide_driver_in_vr || has_interior; }
    };
    Cockpit cockpit;

    // [sound]: optional custom WAV/OGG engine, exhaust and backfire layers (relative to the mod folder).
    struct SoundLayer {
        u16 base_rpm = 3000;
        s16 lo_rpm = 0;
        s16 hi_rpm = 9000;
        float volume = 1.0f; // 0..1 (scaled to 0..0x3FFF)
        std::string file;    // relative to the mod folder
    };
    struct Sound {
        std::vector<SoundLayer> engine_layers;
        std::vector<SoundLayer> exhaust_layers;
        std::string backfire; // optional WAV/OGG relative to the mod folder
        bool any() const { return !engine_layers.empty() || !exhaust_layers.empty() || !backfire.empty(); }
    };
    Sound sound;
    // Resolves a relative sound file path inside the mod folder; empty if invalid/traversal.
    std::string sound_path(const std::string& rel) const;

    // [dealer]
    std::string description, picture, thumb, logo;

    // [opponent] races: Gran Turismo mode's races whose pools of opponents it joins, as sold (labels of RACE; "am_sunday_*" any
    // that starts so)
    std::vector<std::string> opponent_races;

    // [raw.<TABLE>] bytes of the car's own rows of a table (its clones of the donor's).
    struct Poke {
        std::string table; // "CHASSIS"
        size_t offset = 0;
        char type = 'b';   // 'b' u8, 'h' u16, 'i' u32, 'f' f32
        double value = 0;
    };
    std::vector<Poke> pokes;
};

// "255/35R21" as TIRESIZE keeps it; none when it is not a size the table can hold (width and aspect in fives).
std::optional<ModCarDef::TireSize> parse_tire_size(std::string_view s);
// A car file; none with `error` set when it cannot be a car. Keys it does not know go to `warnings`.
std::optional<ModCarDef> parse_mod_car(std::string_view text, std::string* error, std::vector<std::string>* warnings = nullptr);

// A mod car's row id in a table: the same for the same label whatever else is loaded (a save keeps the car by its code), in
// 0x40000000 .. 0x7FFFFFFF, above every row of the disc's.
u32 mod_row_id(std::string_view car_label, std::string_view table, u32 n);

// A car the mods define, as loaded.
struct ModCarStatus {
    std::string mod, file, label, name, donor;
    std::string error;                 // empty: loaded
    std::vector<std::string> warnings;
    bool loaded() const { return error.empty(); }
};

// The rows the mods' cars add to a database, worked out once from the disc's tables (ModCars::build) and added to each table,
// label list and string pool as the database reads it (SpecDb).
class ModCars {
public:
    // The cars of the files `list` names ("<mod id>\t<host path>" lines, gt3r::Vfs::kModCarsList; makers' and events' files
    // are passed over), in that order: a later file's car replaces an earlier one of the same label. `makers` are the program's
    // names by number (menu::ProgramTables::makers: "toyota"); without them a car keeps its donor's maker.
    static ModCars build(SpecDb& db, std::string_view list, const std::map<int, std::string>& makers);
    // The same from definitions already read (tests, tools).
    static ModCars build(SpecDb& db, std::vector<ModCarDef> defs, const std::map<int, std::string>& makers);
    // The cars of `list` that `before` has not read (files it has no status for, labels it has not loaded), made on a database
    // `before` extends already: its rows' ids are kept clear of, and merge() then adds them to it.
    static ModCars build_more(SpecDb& db, std::string_view list, const std::map<int, std::string>& makers, const ModCars& before);
    // `more` (build_more's, on this one) added: its cars, rows, labels and strings after these.
    void merge(ModCars&& more);
    // The cars of these files taken out (a mod removed while the game runs), and the files' statuses: their definitions, rows, labels, paints, parts' and
    // pools' places. What the tables and label lists handed out lose (SpecDb::remove_mod_cars takes it out of them): the rows'
    // ids by table (VARIATION<language>: the paint rows' id), the labels by table. Their strings stay in the pools (unused).
    struct Removed {
        std::map<std::string, std::set<u32>> ids;
        std::map<std::string, std::set<std::string>> labels;
        std::vector<std::string> cars;
    };
    Removed remove(const std::set<std::string>& files);

    bool empty() const { return statuses_.empty(); }
    const std::vector<ModCarStatus>& statuses() const { return statuses_; }
    // The loaded cars' definitions by label.
    const ModCarDef* def(const std::string& label) const;
    std::vector<std::string> labels() const;

    // What is added to a table, a label list, a string pool as the database reads it.
    void extend(const std::string& table, Table& t) const;
    void extend(const std::string& table, Labels& l) const;
    void extend(const std::string& pool, Strings& s) const;
    // A mod car's CARS/<code> file (the parts that fit it); none for any other code.
    std::optional<Bytes> car_file(u64 code) const;
    // A race's pool of opponents with the cars that join it ([opponent] races); none for a race none joins.
    std::optional<Bytes> race_file(u32 race_row) const;

    // A mod car's picture the menus ask for by its label, "piece/<folder>/<label>.img" of the disc or
    // "image/piece/<folder>/<label>.png" of a page's pack (a leading slash or none): the strip's
    // (car_mini), the showroom's (car_pict), the name's artwork (car_logo, car_logo2). `disc`: the body car's picture of that
    // folder (in the same form), for its size and as the picture where the mod brings none (none for the name's artwork, which would name the
    // other car); `png`: the mod's own picture ([dealer] thumb, picture, logo), a host path. None for any other path.
    struct Picture {
        std::string disc, png;
    };
    std::optional<Picture> picture(std::string_view path) const;

private:
    static ModCars build_defs(SpecDb& db, std::vector<ModCarDef> defs, const std::map<int, std::string>& makers, const ModCars* before);
    static ModCars build_list(SpecDb& db, std::string_view list, const std::map<int, std::string>& makers, const ModCars* before);
    struct PaintGroup {
        u32 from = 0, to = 0;              // the donor's (or body car's) paint group and the car's
        float scale_box[4] = {1, 1, 1, 1}; // VARIATION +0x10 height, +0x14 width, +0x18 ahead, +0x1C behind
        std::optional<float> frontal_area; // +0x20, m2 (else the donor's x the width and height scales)
        std::vector<std::array<u8, 3>> rgb; // [paints]: a row each in place of the body car's
        std::map<std::string, std::vector<u32>> names; // their names' texts by VARIATION<language> table
    };
    struct Names {
        u32 car_id = 0;
        std::string name;
    };
    std::vector<ModCarStatus> statuses_;
    std::map<std::string, ModCarDef> defs_;
    std::map<std::string, std::vector<std::pair<u32, Bytes>>> rows_;               // by table
    std::map<std::string, std::vector<std::pair<std::string, u32>>> labels_;       // by table
    std::map<std::string, std::vector<std::string>> strings_;                      // by pool
    std::map<std::string, size_t> pool_sizes_;                                     // the pools' own sizes (where the added strings start)
    std::vector<PaintGroup> paint_groups_;                                         // VARIATION<language>
    std::vector<Names> names_;                                                     // CAR_NAME_<language>, CAR_VARIATION_<language>
    std::map<u64, Bytes> car_files_;
    std::map<u32, Bytes> race_files_; // by RACE row
    // What each car added (by label): its rows and labels by table, its paint group's id, its CARS/ file, its ENEMY_CARS rows.
    struct Owned {
        std::map<std::string, std::vector<u32>> rows;
        std::map<std::string, std::vector<std::string>> labels;
        std::vector<u32> paint_ids;
        std::vector<u64> car_files;
        std::vector<u32> enemies;
    };
    std::map<std::string, Owned> owned_;
    friend struct ModCarBuilder;
};

} // namespace gt4r::db
