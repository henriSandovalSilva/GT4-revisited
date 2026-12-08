// Drive: pick a car and a course, then a race on the course's road: the first car driven with
// the pad, the others by a simple driver, all on the simulation behind race/simulation.h.
//
// GT4R_RACE="course=tsukuba,car=<label>,cars=6,view=chase,drive=auto,skip=600,paint=1,wing=p001,wheel=bbs_001w,hud=1,sim=rail"
// sets it up without the lists, for pictures: `course` a course file's name, `car` a car's label
// (or its model's name), `cars` how many on the grid, `view` in | chase | roof | back, `drive`
// auto (the computer drivers take the first car too; `ai=1` the same), line or line:<pace> (the simple driver along the
// middle of the road through the pad's frames, at that share of its pace, 0.9 when not given: a run the pad's features see
// as the player's, as the best lap's ghost) or pad, `skip` simulation steps run before the
// first picture (the start's hold is left out then), `paint` the first car's paint, `laps` the
// race's length, `limit` a time limit in seconds (no laps then), `penalty` an arcade race's penalty option (0 none, 1 the speed limit, 2 the pit lane) over its row, `auto_after` the step from which the computer drives the player's car, `qualify=1` a Free Qualify's practice of the field, `start` the start: 10 or 8 (a hold of so many seconds with the opening shots),
// <seconds> (a plain hold), none, rolling, course (the course's own: race/start_rule.h); `view=tv` the course's replay cameras;
// `eye=x:y:z:tx:ty:tz[:ux:uy:uz]` the view from that eye toward that point (with that up) through the view's own lens; `picture=b:c:s:w` the screen settings (a new game's 3:0:0:0); `driver=0` no drivers in the cars; (GT4R_DEMO_LOG=<n> logs a demonstration's car every n steps); `replay=N` drives
// N steps unseen and plays them back through the replay cameras (`photo=1`: Select there opens the photo pause; `check=1` first
// runs the replay unseen and checks every step's cars' places against the run's, with a log line); `bspec=1` a B-spec run, `pit=1` its car asked into the pits from the start (GT4R_HITCH=<ms>
// logs every frame longer than that, with the race's work and the present before it); `menus=single_race` the race
// sequence's own menus (quick-arcade) before and after the race (any sequence: solo_event,
// championship, license, mission, time_trial, freerun, practice, machinetest), `race=<label>` its event.

#include "gt4r/app/app.h"
#include "gt4r/app/page.h"
#include "gt4r/app/presence.h"
#include "gt4r/app/menu_painter.h"
#include "gt4r/app/game_options.h"
#include "gt4r/app/options_tiles.h"
#include "gt4r/app/replay_picture.h"
#include "gt4r/app/race_common.h"
#include "gt4r/app/race_hud.h"
#include "gt4r/app/race_hud_prologue.h"
#include "gt4r/app/race_online_ui.h"
#include "gt4r/app/race_world.h"
#include "gt4r/app/world_record.h"
#include "gt4r/app/race_vr.h"
#include "gt4r/app/settings_vr.h"
#include "gt4r/app/ui/ui_tokens.h"
#include "gt4r/app/ui_lang.h"
#include "gt4r/audio/app_sound.h"
#include "gt4r/audio/race_playlist.h"
#include "gt4r/audio/race_sound.h"
#include "gt4r/audio/sound_library.h"

#include "base/log.h"
#include "gt4r/formats/db/race_labels.h"
#include "gt4r/formats/course/course_file.h"
#include "gt4r/formats/course/runway_gtrw.h"
#include "gt4r/input/player_controls.h"
#include "gt4r/input/race_feedback.h"
#include "gt4r/race/display_mode_prologue.h"
#include "gt4r/race/drive_camera.h"
#include "gt4r/race/race_flow.h"
#include "gt4r/race/split_lists.h"
#include "gt4r/race/rail_simulation.h"
#include "gt4r/race/replay_script.h"
#include "gt4r/race/replay_view.h"
#include "gt4r/race/race_recording.h"
#include "gt4r/race/recorded_race.h"
#include "gt4r/save/game_data.h"
#include "gt4r/save/best_lap_card.h"
#include "gt4r/save/codec.h"
#include "gt4r/sim/record_image.h"
#include "gt4r/race/replay_file.h"
#include "gt4r/formats/replay/demonstration_prologue.h"
#include "gt4r/race/license_prologue.h"
#include "gt4r/race/license_rules.h"
#include "gt4r/race/license_trophy.h"
#include "gt4r/formats/model/mdls.h"
#include "render/gpu_model.h"
#include "gt4r/race/sections.h"
#include "gt4r/sim/program_prologue.h"
#include "gt4r/sim/quick_tune.h"
#include "gt4r/sim/race_rules.h"
#include "gt4r/sim/race_tires.h"
#include "gt4r/race/start_camera.h"
#include "gt4r/race/start_rule.h"
#include "gt4r/app/race_free_photo.h"
#include "gt4r/app/race_photo.h"
#include "gt4r/photo/film.h"
#include "gt4r/photo/picture.h"
#include "gt4r/race/photo_pause.h"
#include "gt4r/race/picture_settings.h"
#include "gt4r/sim/ai/course_lines.h"
#include "gt4r/sim/ai/demo_driver.h"
#include "gt4r/sim/ai/drivers.h"
#include "gt4r/sim/ai/entrant.h"
#include "gt4r/sim/ai/grid.h"
#include "gt4r/sim/rules_start.h"
#include "gt4r/menu/game.h"
#include "gt4r/menu/game_settings.h"
#include "gt4r/menu/game_settings.h"
#include "gt4r/menu/logger.h"
#include "gt4r/menu/race_natives.h"
#include "gt4r/menu/runtime.h"
#include "gt4r/net/net_race.h"
#include "gt4r/net/online_race.h"
#include "race/controls.h"
#include "race/race_audio.h"
#include "race/interp.h"
#include "gt4r/race/car_pose.h"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <deque>
#include <bit>
#include <cmath>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <array>
#include <optional>
#include <map>
#include <variant>

namespace gt4r {

namespace {

namespace render = gt3r::render;

// A license test's sequence: Gran Turismo 4's "license", Prologue's "license_race".
bool is_license(const std::string& sequence) { return sequence == "license" || sequence == "license_race"; }
using RVec = render::Vec3;

constexpr float kStep = 1.0f / 60;
constexpr int kTvView = -1; // the course's replay cameras, after the car's three views
// The states a replay keeps about the step it shows (its race run again from the record a step ahead of it), or all of a film's
// frames: indexed by step from the run's first, the steps before the window answered by its first.
constexpr size_t kStatesKept = 60 * 60 * 10; // the steps of an unrecorded race's states kept for its replay
template <class T>
struct StepWindow {
    std::deque<T> kept;
    size_t first = 0;
    size_t size() const { return first + kept.size(); }
    bool empty() const { return kept.empty(); }
    const T& operator[](size_t i) const { return kept[std::min(i < first ? 0 : i - first, kept.size() - 1)]; }
    T& operator[](size_t i) { return kept[std::min(i < first ? 0 : i - first, kept.size() - 1)]; }
    void push_back(T v) { kept.push_back(std::move(v)); }
    void clear() { kept.clear(), first = 0; }
    // The steps before `step` let go.
    void keep_from(size_t step) {
        while (first < step && kept.size() > 1) kept.pop_front(), ++first;
    }
};
constexpr int kSlotLogo = 49;              // the course's logo (Tex1)
constexpr int kSlotScenic = 48;            // the course's scenic shots (REP4): behind the race's menus

struct Setup {
    std::string course = "tsukuba";
    std::string car;
    int cars = 6;
    int view = race::DriveCamera::kChase;
    bool look_back = false;
    // `eye=x:y:z:tx:ty:tz[:ux:uy:uz]`: the view's eye, the point it looks at and its up (level when left out), the view's own lens
    // kept: for pictures matched against the original's saved states.
    std::optional<std::array<float, 9>> eye;
    bool auto_drive = false;
    float line_pad = 0; // `drive=line[:<pace>]`: the simple driver's line driven through the pad's frames at that pace (0: not)
    bool pit = false;     // `pit=1`: its car asked into the pits from the start
    RaceWorld::PlayerChoice player; // the gearbox, the aids, the wheel's (`mt=1`, `asm=0`, `tcs=0`; a race of the menus: its choices)
    bool bspec = false;   // `bspec=1`: a B-spec run (the computer drives the player's car; its display and commands)
    int skip = 0;
    u32 paint = 0;
    bool hud = true;
    int laps = 3;
    int replay = 0;
    bool check_replay = false; // `check=1`: the run's replay checked against the run step by step (RaceWorld::check_steps)
    bool smoke = true;
    bool drivers = true;
    bool reflection = true;
    bool rail = false;     // the stand-in simulation instead of the game's
    bool scripted = false; // from GT4R_RACE: no lists
    race::StartType start = race::StartType::Ten;
    int start_seconds = 0;
    float start_speed = 0; // a rolling start's (metres per second)
    std::vector<std::array<float, 2>> test_starts; // Prologue's test's rolling start, by car: km/h, metres from the line (sim::RaceRules)
    // A single player's race whose event row gives the player's car a place and a speed (the conductor's virtual 30, 0x347618:
    // a distance not 0 with a speed; the photo drive's row: 30 m before the line at 30 km/h): km/h, metres from the line; 0: none.
    int row_start_kmh = 0, row_start_m = 0;
    float start_back = 400, start_spacing = 20; // a rolling start's last place behind the line and the gap between places (metres)
    int start_kind = 0;        // a rolling start's kind (3 a free run's; 0 by its distance)
    bool course_start = false; // the start the course's start code gives (race/start_rule.h)
    int course_kind = 0;       // the course's COURSE row +0x10 (race/start_rule.h CourseStart::kind)
    bool start_given = false;
    std::vector<std::string> opponents; // the other cars by label (empty: from the car list)
    // Each entry's start place (0 the front), by the entry's number (0 the player); empty: the player
    // at the back, the others ahead in entry order. A championship's races from the second on
    // (0x3EE9F8 / 0x3EE7C0: the entries keep their order, only their places change).
    std::vector<int> grid_slots;
    std::string sequence; // `menus=single_race`: the race's own menus (the sequence's quick project) round the race
    std::optional<std::array<u8, 0x40>> bspec_info; // a recorded race's (WorldSetup)
    std::array<u16, 3 * 64> bspec_book{}; // the B-spec driver's book and the course's marks (the request's)
    std::array<u8, 8> bspec_course_marks{};
    bool bspec_course_known = false;
    std::string wing;        // `wing=<label>`: the player's car with that fitted wing (a WING row: "p001")
    std::string wheel;       // `wheel=<label>`: the player's car on those fitted wheels (a WHEEL row: "bbs_001w")
    std::vector<u32> paints; // every car's paint (a saved replay's); empty: the player's `paint`, the others by number
    std::string replay_file; // `replay_file=<path>`: a saved replay played, or a recorded race of the disc's (replay/<name>/<name>)
    std::shared_ptr<const WorldRecord> world_record; // a saved replay's race (app/world_record.h): the world built from it
    std::shared_ptr<const sim::ai::DemoRun> demo_run; // that recorded race
    std::string entries_file; // `entries=<path>`: the entries' equipment records and grid places from a file (a captured race's)
    int demo_skip = 0;       // its steps run unseen first (`skip`)
    bool solo = false;       // a run alone (a recorded free run's)
    int save_replay = 0; // `save=1`: the run `replay=N` drove saved as a replay file; `save=N`: the run at its step N
    bool photo_pause = false; // `photo=1`: Select in its replay opens the photo pause (as the Replay Theater's and the photo drive's)
    std::string race;     // `race=<label>`: the event (the car database's RACE row) the sequence runs
    sim::ai::Pace pace;   // the computer drivers' (the event's)
    std::vector<u8> event_row; // the event's RACE row (its tire wear's curve); empty: none
    int limit_seconds = 0;     // `limit=<seconds>`: the race's time limit in place of its row's (checks of the time limit's finish)
    // A championship's Free Qualify (0x119310): the race's field in a free practice (no laps, no hold, the others rolling in from
    // behind the line), its best laps the grid after it.
    bool qualify = false;
    // A machine test's kind (its RACE row's laps: 1 the 0-400 m, 2 the 0-1000 m, 3 the top speed; 0 not one).
    int machine_test = 0;
    // A license test, pace car test or mission: its conductor, its rules (its row's) and its target times.
    race::Conductor conductor = race::Conductor::Other;
    race::LicenseRules rules;
    s64 targets[3] = {-1, -1, -1};
    std::map<std::string, std::variant<s32, float, std::string>> options; // the game's (the sound's volumes); empty: a new game's
    std::optional<sim::Equipment> player_equipment;  // a garage car's parts and settings
    std::optional<std::array<u8, 0x20>> player_condition; // and its condition block
    std::vector<std::optional<sim::Equipment>> opponent_equipment; // per opponent (as `opponents`): its pool's parts and settings
    std::shared_ptr<audio::RacePlaylist> playlist;   // the races' music (the game's play list)
    std::shared_ptr<const net::OnlineRace> online;   // an online race (its cars in grid order); online_order: our entries' places in it
    std::vector<size_t> online_order;                // (entry 0 is ours, the others follow in grid order)
    Bytes playlist_bytes;                            // as the options' block keeps it (a recording's header has it)
    int penalty_option = 0, tire_damage = 0;         // an arcade race's options (race::arcade_rules)
    bool penalty_given = false;
    int auto_after = 0;                              // `auto_after=<steps>`: the computer takes the player's car from that step (checks)                      // `penalty=<0..2>`: the option over the event's row without the menus
};

// An online race's set-up: our car entry 0, the others in grid order, every car as its owner sent it on its place of the grid.
void online_set_up(Setup& setup, const std::shared_ptr<const net::OnlineRace>& online) {
    setup.online = online;
    const net::OnlineRace& o = *online;
    setup.online_order = {size_t(o.ours)};
    for (size_t i = 0; i < o.cars.size(); ++i)
        if (int(i) != o.ours) setup.online_order.push_back(i);
    setup.cars = int(o.cars.size());
    setup.laps = std::clamp(o.rules.laps, 1, 99);
    setup.opponents.clear(), setup.opponent_equipment.clear(), setup.paints.clear(), setup.grid_slots.clear();
    for (size_t e = 0; e < setup.online_order.size(); ++e) {
        const net::RaceCar& c = o.cars[setup.online_order[e]];
        if (e == 0) {
            setup.car = c.label, setup.paint = c.paint, setup.wing = c.wing;
            setup.player_equipment = c.equipment, setup.player_condition = c.condition;
            setup.player.automatic = c.automatic, setup.player.asm_on = c.asm_on, setup.player.tcs_on = c.tcs_on, setup.player.wheel_aid = c.wheel_aid, setup.player.wheel_lock = c.driver;
        } else {
            setup.opponents.push_back(c.label);
            setup.opponent_equipment.push_back(c.equipment);
        }
        setup.paints.push_back(c.paint);
        setup.grid_slots.push_back(int(setup.online_order[e]));
    }
}

Setup setup_from_env() {
    Setup s;
    const char* env = SDL_getenv("GT4R_RACE");
    if (!env) return s;
    s.scripted = true;
    for (std::string_view kv : gt3r::split(env, ',')) {
        const size_t eq = kv.find('=');
        if (eq == std::string_view::npos) continue;
        const std::string k(gt3r::trim(kv.substr(0, eq))), v(gt3r::trim(kv.substr(eq + 1)));
        if (k == "course") s.course = v;
        else if (k == "car") s.car = v;
        else if (k == "cars") s.cars = std::clamp(std::atoi(v.c_str()), 1, 16);
        else if (k == "view") {
            s.view = v == "in" ? race::DriveCamera::kInCar : v == "roof" ? race::DriveCamera::kRoof : race::DriveCamera::kChase;
            if (v == "back") s.look_back = true;
            if (v == "tv") s.view = kTvView;
            if (!v.empty() && std::isdigit(static_cast<unsigned char>(v[0]))) s.view = std::atoi(v.c_str());
        } else if (k == "drive") {
            s.auto_drive = v == "auto";
            if (v.compare(0, 4, "line") == 0) s.line_pad = v.size() > 5 && v[4] == ':' ? std::clamp(float(std::atof(v.c_str() + 5)), 0.1f, 1.0f) : 0.9f;
        }
        else if (k == "ai") s.auto_drive = v != "0";
        else if (k == "eye") {
            std::array<float, 9> e{0, 0, 0, 0, 0, 0, 0, 1, 0};
            size_t i = 0;
            for (std::string_view n : gt3r::split(v, ':'))
                if (i < e.size()) e[i++] = float(std::atof(std::string(n).c_str()));
            if (i == 6 || i == 9) s.eye = e;
        } else if (k == "picture") {
            // `picture=b:c:s:w`: the screen settings of the racing views and the replays (brightness, contrast, saturation, balance)
            std::array<int, 4> p{};
            size_t i = 0;
            for (std::string_view n : gt3r::split(v, ':'))
                if (i < p.size()) p[i++] = std::clamp(std::atoi(std::string(n).c_str()), -5, 5);
            picture_settings(false).v = picture_settings(true).v = p;
        } else if (k == "bspec") s.bspec = v != "0";
        else if (k == "pit") s.pit = v != "0";
        else if (k == "mt") s.player.automatic = v == "0";
        else if (k == "asm") s.player.asm_on = v != "0";
        else if (k == "tcs") s.player.tcs_on = v != "0";
        else if (k == "skip") s.skip = std::max(0, std::atoi(v.c_str()));
        else if (k == "paint") s.paint = u32(std::max(0, std::atoi(v.c_str())));
        else if (k == "wing") s.wing = v;
        else if (k == "wheel") s.wheel = v;
        else if (k == "hud") s.hud = v != "0";
        else if (k == "replay") s.replay = std::max(0, std::atoi(v.c_str()));
        else if (k == "photo") s.photo_pause = v != "0";
        else if (k == "check") s.check_replay = v != "0";
        else if (k == "smoke") s.smoke = v != "0";
        else if (k == "driver") s.drivers = v != "0";
        else if (k == "reflection") s.reflection = v != "0";
        else if (k == "sim") s.rail = v == "rail";
        else if (k == "laps") s.laps = std::clamp(std::atoi(v.c_str()), 1, 99);
        else if (k == "limit") s.limit_seconds = std::max(0, std::atoi(v.c_str()));
        else if (k == "qualify") s.qualify = v != "0", s.laps = 0, s.start = race::StartType::None, s.start_given = true;
        else if (k == "menus") s.sequence = v;
        else if (k == "auto_after") s.auto_after = std::max(0, std::atoi(v.c_str()));
        else if (k == "penalty") s.penalty_option = std::clamp(std::atoi(v.c_str()), 0, 2), s.penalty_given = true;
        else if (k == "race") s.race = v;
        else if (k == "opponents")
            for (std::string_view o : gt3r::split(v, '/')) s.opponents.emplace_back(gt3r::trim(o));
        else if (k == "replay_file") s.replay_file = v;
        else if (k == "entries") s.entries_file = v;
        else if (k == "save") s.save_replay = std::atoi(v.c_str());
        else if (k == "start") {
            s.start_given = true;
            if (v == "course") s.course_start = true;
            else if (v == "rolling") s.start = race::StartType::Rolling, s.start_speed = 80 / 3.6f;
            else if (v == "none") s.start = race::StartType::None;
            else if (v == "8") s.start = race::StartType::Eight;
            else if (v == "10") s.start = race::StartType::Ten;
            else s.start = race::StartType::Given, s.start_seconds = std::clamp(std::atoi(v.c_str()), 0, 60);
        }
    }
    // (A run driven unseen for its replay: the computer drivers drive the player's car too, not the
    // simple driver.)
    if (s.replay > 0) s.auto_drive = true;
    return s;
}

// A car's paints' label (the label of its VARIATION rows less the row's number: "ford0006"), as a film's race header names them.
std::string paint_set(db::SpecDb* db, const std::string& car) {
    if (!db) return {};
    const db::Labels* cars = db->labels("GENERIC_CAR");
    const db::Table* link = db->table("CAR_VARIATION_american");
    const db::Labels* rows = db->labels("VARIATIONamerican");
    if (!cars || !link || !rows) return {};
    const std::optional<u32> id = cars->id(car);
    if (!id) return {};
    const ByteSpan l = link->row(*id);
    if (l.size() < 4) return {};
    const std::string* label = rows->label(rd32(l, 0));
    if (!label) return {};
    return label->substr(0, label->rfind('_'));
}

// The sequences the free run's conductor runs (DynamicsConductorFreeRun: the arcade's time trial, the free run, Gran Turismo
// mode's practice): the player's car alone, no number of laps (its virtual 37 answers 0).
bool free_run(const std::string& sequence) { return sequence == "time_trial" || sequence == "freerun" || sequence == "practice"; }
// A free practice (RaceFreePractice, its conductor DynamicsConductorFreePractice): the practice (0x1181C8) and a championship's
// Free Qualify (0x119310). No hold (vf10 0x3F4EF0: start type 3); the player's car a pit start in its box (vf30 0x3F4F10:
// kind 6), the others rolling in from behind the line; places by best laps (race::FlowSetup::practice_grid).
bool free_practice(const Setup& setup) { return setup.qualify || setup.sequence == "practice"; }

// The course's start (race/start_rule.h): its kind always; with `start` its start code's start, a
// rolling start at the distance, speed and spacing of its drivers' file.
void apply_course_start(App& app, Setup& setup, bool start) {
    db::SpecDb* sdb = app.db();
    if (!sdb) return;
    race::CourseStart cs = race::course_start(*sdb, setup.course);
    if (const std::optional<Bytes> ad = app.vfs()->read("crs/" + setup.course + ".ad")) race::apply_drivers_file(cs, *ad);
    setup.course_kind = cs.kind;
    if (!start) return;
    // (A standing start's hold: the event's row's, set in RaceScreen::start (race::row_start). A test's start: load_test.)
    setup.start = cs.rolling ? race::StartType::Rolling : race::StartType::Ten;
    setup.start_speed = cs.speed(), setup.start_back = cs.distance_m, setup.start_spacing = cs.spacing_m;
    // A free run (DynamicsConductorFreeRun::vf30 0x3F5670): the course's free run-up, or the grid.
    if (setup.solo || free_run(setup.sequence)) {
        if (const bool prologue = sdb->prologue(); !prologue) {
            setup.start = cs.free_speed_kmh > 0 ? race::StartType::Rolling : race::StartType::Ten;
            setup.start_speed = cs.free_speed_kmh / 3.6f, setup.start_back = cs.free_distance_m, setup.start_kind = 3;
            if (free_run(setup.sequence)) setup.laps = 0;
            if (free_practice(setup)) setup.start = race::StartType::None; // (not the free run's run-up: a pit start)
        }
    }
}

// The disc's region ("us", "uk", "jp"): the prefix of its license tests' and missions' labels.
std::string region_of(App& app) { return app.disc() ? app.disc()->info().region : std::string("us"); }
std::vector<std::string> race_movie(App& app, const char* name) {
    return race::race_movie_paths(name, app.disc() ? app.disc()->info().language : std::string(), app.db() && app.db()->prologue());
}

// A license test's, pace car test's or mission's event: its row, rules, target times and start. The conductors' starts
// (0x3F6278) never read the course's start code: a place of the row's own (moving when it has a speed), else the grid; a
// standing start holds 8 s (start type 1: the demonstrations' recordings run a 480-step hold before the car moves).
void load_test(App& app, Setup& setup, const std::string& code) {
    setup.conductor = race::Conductor::Other, setup.rules = {};
    for (s64& t : setup.targets) t = -1;
    const bool test = is_license(setup.sequence) || setup.sequence == "mission";
    if (!test && (!setup.sequence.empty() || code.empty())) return;
    db::SpecDb* sdb = app.db();
    if (!sdb) return;
    try {
        gt3r::Vfs* vfs = app.vfs();
        const db::RaceEvents events(*sdb, [vfs](const std::string& path) { return vfs->read(path); });
        if (const std::optional<db::RaceEvent> e = db::find_event(events, code, region_of(app))) {
            setup.event_row = e->bytes;
            if (!test) { // (an event by its label without the menus: its row and its drivers' pace)
                setup.pace = sim::ai::pace_for(*e);
                return;
            }
            for (size_t k = 0; k < 3; ++k) setup.targets[k] = e->target_ms[k] > 0 ? s64(e->target_ms[k]) : -1;
            setup.rules = race::LicenseRules::from_row(e->bytes);
            if (app.disc() && app.disc()->info().game != Game::Prologue) setup.conductor = race::conductor_for(setup.sequence, code);
        }
    } catch (const std::exception& e) {
        LOG_WARN("Drive: the test's event: %s", e.what());
    }
    if (!setup.start_given && setup.conductor != race::Conductor::Other)
        setup.start = race::RowStart::from_row(setup.event_row).moving(setup.conductor) ? race::StartType::Moving : race::StartType::Eight;
    else if (!setup.start_given && setup.test_starts.empty()) { // (a Prologue test on the move: prologue_test_start's)
        setup.start = race::StartType::Eight;
        if (sdb->prologue()) setup.start = race::StartType::Given, setup.start_seconds = 4; // (its start type 1: 4 s, 0x37A7B8)
    }
}

// Whether a license test races other cars: one of Prologue's with a grid of its own (26 .. 35; `grid` its number of cars), or
// one behind a pace car (the Training conductor's). Every other test runs the player's car alone.
bool test_with_cars(App& app, const Setup& setup, int& grid) {
    grid = 0;
    if (!is_license(setup.sequence)) return false;
    if (db::SpecDb* sdb = app.db(); sdb && sdb->prologue()) {
        gt3r::Vfs* vfs = app.vfs();
        const std::optional<db::RaceEvent> e = db::RaceEvents(*sdb, [vfs](const std::string& path) { return vfs->read(path); }).event(setup.race);
        if (e && e->grid > 1) {
            grid = e->grid;
            return true;
        }
    }
    return race::conductor_for(setup.sequence, setup.race) == race::Conductor::Training;
}

// The event's grid (the opponents drawn from its pool, the player last), each opponent with its pool's
// parts, settings and paint (docs/specs/ai.md "Who races"), and the drivers' pace.
void draw_grid(App& app, Setup& setup, const menu::RaceRequest& q) {
    db::SpecDb* sdb = app.db();
    if (!sdb) return;
    try {
        gt3r::Vfs* vfs = app.vfs();
        const db::RaceEvents events(*sdb, [vfs](const std::string& path) { return vfs->read(path); });
        // The opponents the scripts chose (sim::ai::scripted_entries: none when an event page leaves overwrite_enemy_num 0,
        // whatever an earlier race left in the table), their paints in entry_paints.
        menu::RaceRequest asked = q;
        std::vector<int> paints;
        std::vector<std::string> rows; // an entry's ENEMY_CARS row (Arcade's dirt and snow versions, MCarData.ShiftCarCode)
        asked.entries.clear();
        for (const size_t i : sim::ai::scripted_entries(q)) {
            asked.entries.push_back(q.entries[i]);
            paints.push_back(i < q.entry_paints.size() ? q.entry_paints[i] : -1);
            rows.push_back(i < q.entry_enemies.size() ? q.entry_enemies[i] : std::string());
        }
        // (grid_for reads the table as the scripts leave it: entry 0 the player's, the opponents from 1)
        if (!asked.entries.empty()) {
            asked.entries.insert(asked.entries.begin(), q.car);
            asked.overwrite_enemy_num = s32(paints.size());
        }
        sim::ai::RaceRandom& random = sim::ai::race_random(); // (the program's one generator, kept while the app runs)
        const std::optional<db::RaceEvent> event = db::find_event(events, q.race, region_of(app));
        const std::string& sequence = q.sequence.empty() ? setup.sequence : q.sequence;
        const bool prologue_test = event && sdb->prologue() && event->label.rfind("l0p", 0) == 0;
        const bool training = event && !sdb->prologue() && (sequence == "mission" || is_license(sequence)); // (no draw: the pool in its order)
        std::vector<sim::ai::GridEntry> grid;
        if (!training) grid = sim::ai::grid_for(events, asked, random);
        if (!asked.entries.empty())
            for (size_t i = 0; i < grid.size() && i < paints.size(); ++i) {
                if (!grid[i].player && grid[i].paint < 0) grid[i].paint = paints[i];
                if (!grid[i].player && !rows[i].empty()) grid[i].enemy = rows[i]; // (its parts and settings: sim::ai::entry_equipment)
            }
        // A test or mission with other cars: its pool in order (RaceTrainingInformation 0x3ECB68: car i entry min(i, the pool's last),
        // without a paint of its own paint 0), entry 0 the player's car, on the grid the others in that order and the player last
        // (0x3ECC70; Prologue's 0x3E1C20).
        if (prologue_test || training) {
            grid.clear();
            const std::vector<db::Opponent> pool = events.pool(*event);
            for (size_t i = 1; !pool.empty() && int(i) < event->grid && (training || i < pool.size()); ++i) {
                const db::Opponent& o = pool[std::min(i, pool.size() - 1)];
                sim::ai::GridEntry g;
                g.car = o.car, g.paint = training ? std::max(o.paint, 0) : o.paint, g.parts = o.parts, g.param = o.param, g.enemy = o.enemy;
                grid.push_back(g);
            }
            sim::ai::GridEntry me;
            me.car = q.car, me.paint = q.paint, me.player = true;
            grid.push_back(me);
        }
        std::optional<sim::Program> program;
        if (Disc* disc = app.disc()) try {
                program = sim::Program::load(*disc);
            } catch (const std::exception& e) {
                LOG_WARN("Drive: the program: %s", e.what());
            }
        setup.opponents.clear(), setup.opponent_equipment.clear();
        // Every car's equipment, the paints the race chooses drawn among the grid's (sim::ai::grid_equipment).
        const std::vector<sim::Equipment> equipment = program ? sim::ai::grid_equipment(*sdb, *program, events, grid, random) : std::vector<sim::Equipment>{};
        for (size_t i = 0; i < grid.size(); ++i) {
            const sim::ai::GridEntry& g = grid[i];
            if (g.player) continue;
            setup.opponents.push_back(g.car);
            if (i < equipment.size() && equipment[i].part(sim::Equipment::Variation) != db::kNoPart) {
                const sim::Equipment& eq = equipment[i];
                setup.opponent_equipment.emplace_back(eq);
                LOG_INFO("Drive: opponent %s%s%s (output %d per mille, paint %d)", g.car.c_str(), g.enemy.empty() ? "" : " as ", g.enemy.c_str(),
                         int(eq.h(sim::Equipment::OutputFactor)), int(eq.b(0x18)));
            } else {
                setup.opponent_equipment.emplace_back();
            }
        }
        if (!setup.opponents.empty()) setup.cars = int(setup.opponents.size()) + 1;
        // (An arcade race of a car without an event's row: sample_entry_6, the original's, whatever its number of cars; it counts fuel.)
        const std::string race = q.race.empty() && (q.sequence == "single_race" || setup.sequence == "single_race") ? std::string("sample_entry_6") : q.race;
        if (const std::optional<db::RaceEvent> e = db::find_event(events, race, region_of(app))) setup.pace = sim::ai::pace_for(*e), setup.event_row = e->bytes;
        LOG_INFO("Drive: the event's row %s (%zu bytes)", race.c_str(), setup.event_row.size());
    } catch (const std::exception& e) {
        LOG_WARN("Drive: the event's grid: %s", e.what());
    }
}

// A test's or mission's own car: entry 0 of its event's pool with that entry's parts and settings (both games: the license
// demonstrations' files hold the same for their car), when the request's car is that one and no garage car's.
void test_car(App& app, Setup& setup, const menu::RaceRequest& q) {
    db::SpecDb* sdb = app.db();
    const std::string& sequence = q.sequence.empty() ? setup.sequence : q.sequence; // (the menus' own request names none)
    if (!sdb || !app.disc() || q.garage_slot >= 0 || q.race.empty() || (!is_license(sequence) && sequence != "mission")) return;
    try {
        gt3r::Vfs* vfs = app.vfs();
        const db::RaceEvents events(*sdb, [vfs](const std::string& path) { return vfs->read(path); });
        const std::optional<db::RaceEvent> e = db::find_event(events, q.race, region_of(app));
        if (!e) return;
        const std::vector<db::Opponent> pool = events.pool(*e);
        if (pool.empty() || pool[0].car != (q.car.empty() ? setup.car : q.car)) return; // (Prologue's lessons name none: the event's)
        sim::ai::GridEntry g;
        g.car = pool[0].car, g.paint = (sdb->prologue() || q.paint < 0 || sequence == "mission") && pool[0].paint >= 0 ? pool[0].paint : q.paint, g.parts = pool[0].parts, g.param = pool[0].param, g.enemy = pool[0].enemy;
        sim::Equipment eq;
        if (!sim::ai::entry_equipment(*sdb, sim::Program::load(*app.disc()), events, g, eq)) return;
        setup.player_equipment = eq;
        if (g.paint >= 0) setup.paint = u32(g.paint);
        LOG_INFO("Drive: the test's car %s as %s (%s, %s)", g.car.c_str(), g.enemy.c_str(), g.parts.c_str(), g.param.c_str());
    } catch (const std::exception& e) {
        LOG_WARN("Drive: the test's car: %s", e.what());
    }
}

// The player's car when the scripts set entry 0 to an ENEMY_CARS row (Arcade's dirt and snow versions, MCarData.ShiftCarCode;
// the program's entry holds the row's code): the row's parts and settings, the paint chosen.
void entry_row_car(App& app, Setup& setup, const menu::RaceRequest& q) {
    db::SpecDb* sdb = app.db();
    if (!sdb || !app.disc() || q.car_enemy.empty() || q.garage_slot >= 0 || setup.player_equipment) return;
    try {
        gt3r::Vfs* vfs = app.vfs();
        const db::RaceEvents events(*sdb, [vfs](const std::string& path) { return vfs->read(path); });
        sim::ai::GridEntry g;
        g.car = q.car, g.enemy = q.car_enemy, g.paint = q.paint, g.player = true;
        sim::Equipment eq;
        if (!sim::ai::entry_equipment(*sdb, sim::Program::load(*app.disc()), events, g, eq)) return;
        setup.player_equipment = eq;
        LOG_INFO("Drive: the player's car %s as %s", q.car.c_str(), q.car_enemy.c_str());
    } catch (const std::exception& e) {
        LOG_WARN("Drive: the player's car: %s", e.what());
    }
}

// The tires Arcade's races put on every entry (RaceArcade's virtual 92 and RaceFreeRun's, sim/race_tires.h): the kind chosen on
// the driving options (0x111B50, 0x112FE8 give it to all), dirt's or snow's on those courses; a free run's car its own.
// (The race menus' Quick Tune changes the player's kinds as a run starts: apply_quick_tune.)
void arcade_tires(App& app, Setup& setup, const menu::RaceRequest& q) {
    const bool arcade = setup.sequence == "single_race" || setup.sequence == "time_trial";
    db::SpecDb* sdb = app.db();
    if ((!arcade && setup.sequence != "freerun") || !sdb || sdb->prologue() || !app.disc()) return;
    try {
        const sim::Program program = sim::Program::load(*app.disc());
        if (!program.known()) return;
        const std::optional<sim::CourseRow> row = sim::course_row(*sdb, setup.course);
        gt3r::Vfs* vfs = app.vfs();
        const sim::FileReader read = [vfs](const std::string& path) { return vfs->read(path); };
        auto fit = [&](const std::string& label, std::optional<sim::Equipment>& eq) {
            sim::Equipment e;
            if (eq) e = *eq;
            else if (!sim::stock_car(*sdb, program, label, e)) return;
            else e.set_b(0x18, 0xFF); // (its paint the race's choice, as without equipment)
            if (sim::fit_race_tires(*sdb, read, e, row ? row->kind : 0, arcade ? std::clamp(q.tire, 0, 12) : -1)) eq = e;
        };
        fit(setup.car, setup.player_equipment);
        setup.opponent_equipment.resize(setup.opponents.size());
        for (size_t i = 0; i < setup.opponents.size(); ++i) fit(setup.opponents[i], setup.opponent_equipment[i]);
        if (setup.player_equipment)
            LOG_INFO("Drive: the race's tires: kinds %d and %d on the player's car (%d chosen)", int(sim::tire_kind(*sdb, *setup.player_equipment, 0)),
                     int(sim::tire_kind(*sdb, *setup.player_equipment, 1)), arcade ? q.tire : -1);
    } catch (const std::exception& e) {
        LOG_WARN("Drive: the race's tires: %s", e.what());
    }
}

// A recorded race of the disc's (the Replay Theater's Demo tab: docs/formats/replay.md): its course, laps, cars with their
// parts, settings and places, its event's row; false when the disc has none by that path.
bool load_recorded_race(App& app, Setup& setup, const std::optional<Bytes>& file);
// Any of the pad's buttons pressed this frame.
bool any_button_pressed(const MenuInput& m) {
    for (size_t b = 0; b < gt3r::kPadButtonCount; ++b)
        if (m.pressed(PadButton(b))) return true;
    return false;
}
// The entries of a file: u32 the cars, then each its equipment record (0x178 bytes) and its grid place (u32).
void load_entries(App& app, Setup& setup) {
    std::FILE* fp = std::fopen(setup.entries_file.c_str(), "rb");
    if (!fp || !app.db()) return;
    u32 n = 0;
    if (std::fread(&n, 4, 1, fp) != 1) n = 0;
    setup.cars = int(std::min<u32>(n, 16));
    setup.opponents.clear(), setup.opponent_equipment.clear(), setup.paints.clear(), setup.grid_slots.clear();
    const db::Labels* labels = app.db()->labels("GENERIC_CAR");
    for (u32 i = 0; i < u32(setup.cars); ++i) {
        sim::Equipment eq;
        u32 place = 0;
        if (std::fread(eq.bytes.data(), eq.bytes.size(), 1, fp) != 1 || std::fread(&place, 4, 1, fp) != 1) break;
        u32 code = 0;
        std::memcpy(&code, eq.bytes.data(), 4);
        const std::string* car = labels ? labels->label(code) : nullptr;
        if (i == 0) setup.car = car ? *car : std::string(), setup.player_equipment = eq;
        else setup.opponents.push_back(car ? *car : std::string()), setup.opponent_equipment.emplace_back(eq);
        setup.paints.push_back(eq.b(0x18)), setup.grid_slots.push_back(int(place));
    }
    std::fclose(fp);
}
// Prologue's recorded race (replay/JP/<name>/<name>, the title's time-out's: formats/replay/demonstration_prologue.h) as a
// recording of Gran Turismo 4's: its race and course, its entries' cars with the file's parts (Gran Turismo 4's places up to
// +0xF0), gears (+0xF8, ours +0x110) and settings (+0x108 .. +0x13B, ours 0x20 later) over each car as sold, its places,
// gearbox and aids, and car 0's records.
std::optional<sim::ai::DemoRun> prologue_recorded_race(App& app, const Bytes& file, const sim::Program& program, const std::string& name, std::string* error) {
    db::SpecDb* sdb = app.db();
    const std::optional<replay::prologue::Run> run = replay::prologue::Run::parse(file, replay::prologue::delta_bases(program), error);
    if (!run) return std::nullopt;
    gt3r::Vfs* vfs = app.vfs();
    const db::RaceEvents events(*sdb, [vfs](const std::string& path) { return vfs->read(path); });
    sim::ai::DemoRun r;
    r.label = name;
    replay::Demonstration& d = r.demo;
    d.race_class = run->race_class, d.code_b0 = run->event, d.code_b8 = run->course, d.time_ms = run->time_ms, d.time2_ms = run->time2_ms;
    std::copy(run->information.begin(), run->information.end(), d.information.begin());
    const db::Labels* cars = sdb->labels("GENERIC_CAR");
    for (const replay::prologue::Entry& f : run->entries) {
        replay::DemoEntry e;
        const std::string* car = cars ? cars->label(u32(f.code(0))) : nullptr;
        sim::ai::GridEntry g;
        g.car = car ? *car : std::string();
        if (g.car.empty() || !sim::ai::entry_equipment(*sdb, program, events, g, e.equipment)) {
            if (error) *error = "no car " + std::to_string(f.code(0));
            return std::nullopt;
        }
        std::copy(f.equipment.begin(), f.equipment.begin() + 0xF0, e.equipment.bytes.begin());
        std::copy(f.equipment.begin() + 0xF8, f.equipment.begin() + 0x108, e.equipment.bytes.begin() + 0x110);
        std::copy(f.equipment.begin() + 0x108, f.equipment.begin() + 0x13B, e.equipment.bytes.begin() + 0x128);
        e.condition = f.condition, e.x198 = f.x160, e.grid_place = f.grid_place, e.pedal_style = f.pedal_style, e.driver_kind = f.driver_kind;
        e.aids = {f.asm_on, f.tcs_on, 0, 0};
        d.entries.push_back(std::move(e));
    }
    d.streams = run->streams;
    if (!d.streams.empty())
        for (const replay::PadRecord& p : d.streams[0].frames) r.pads.push_back({p.bytes});
    return r;
}

bool load_recorded_race(App& app, Setup& setup, const std::optional<Bytes>& file) {
    db::SpecDb* sdb = app.db();
    Disc* disc = app.disc();
    if (!file || !sdb || !disc) return false;
    const sim::Program program = sim::Program::load(*disc);
    std::string error;
    const std::string name = setup.replay_file.substr(setup.replay_file.find_last_of("/\\") + 1);
    std::optional<sim::ai::DemoRun> run = sdb->prologue() ? prologue_recorded_race(app, *file, program, name, &error) : sim::ai::DemoRun::load_replay(*file, program, name, &error);
    if (!run || run->demo.entries.empty()) throw FormatError(setup.replay_file + ": " + (error.empty() ? "no entries" : error));
    auto label = [&](const char* table, u64 code) {
        const db::Labels* l = sdb->labels(table);
        const std::string* s = l ? l->label(u32(code)) : nullptr;
        return s ? *s : std::string();
    };
    const replay::Demonstration& d = run->demo;
    setup.course = label("COURSE", d.code_b8), setup.race = label("RACE", d.code_b0);
    u32 laps = 0;
    std::memcpy(&laps, d.information.data(), 4);
    setup.laps = int(laps);
    setup.cars = int(d.entries.size());
    setup.bspec_info.emplace();
    std::memcpy(setup.bspec_info->data(), d.information.data() + 0x20, 0x40);
    setup.solo = d.race_class == "RaceFreeRun" || d.race_class == "RaceSolitaire";
    setup.bspec = false;
    setup.opponents.clear(), setup.opponent_equipment.clear(), setup.paints.clear(), setup.grid_slots.clear();
    for (size_t i = 0; i < d.entries.size(); ++i) {
        const replay::DemoEntry& e = d.entries[i];
        u64 code = 0;
        std::memcpy(&code, e.equipment.bytes.data(), 8);
        const std::string car = label("GENERIC_CAR", code);
        if (car.empty()) LOG_WARN("Drive: the recorded race: no car %llx", (unsigned long long)code);
        if (i == 0) setup.car = car, setup.player_equipment = e.equipment, setup.player_condition = e.condition;
        else setup.opponents.push_back(car), setup.opponent_equipment.emplace_back(e.equipment);
        setup.paints.push_back(e.equipment.b(0x18));
        setup.grid_slots.push_back(e.grid_place);
    }
    gt3r::Vfs* vfs = app.vfs();
    if (const std::optional<db::RaceEvent> e = db::RaceEvents(*sdb, [vfs](const std::string& path) { return vfs->read(path); }).event(setup.race))
        setup.pace = sim::ai::pace_for(*e), setup.event_row = e->bytes;
    if (d.race_class == "RaceArcadeSingle") { // (the options as the recording's race had them: the race information's +4, +8)
        u32 rules[2];
        std::memcpy(rules, d.information.data() + 4, 8);
        race::arcade_rules(setup.event_row, int(rules[0]), int(rules[1]));
    }
    setup.demo_skip = std::exchange(setup.skip, 0), setup.replay = 0, setup.sequence.clear();
    if (d.race_class == "RaceLicense" || d.race_class == "RaceTraining") setup.sequence = "license"; // (its start, rules and conductor: load_test)
    else apply_course_start(app, setup, true);
    LOG_INFO("Drive: the recorded race %s: %s on %s, %zu cars, %d laps, %zu steps (%d ms, best lap %d ms)", setup.replay_file.c_str(), d.race_class.c_str(), setup.course.c_str(), d.entries.size(),
             setup.laps, run->steps(), d.time_ms, d.time2_ms);
    setup.demo_run = std::make_shared<const sim::ai::DemoRun>(std::move(*run));
    return true;
}

} // namespace

// The screen settings of the racing views and of the replays and B-spec races, kept while the app
// runs. ❓ The options' Picture Quality page keeps them in MOption (race_color_correction,
// replay_color_correction: four numbers each); the menus here do not hold them as numbers yet.
race::PictureSettings& picture_settings(bool replay) {
    static race::PictureSettings race_views, replays{race::PictureSettings::kReplayDefault};
    return replay ? replays : race_views;
}

// An arcade single race by the game's options, whatever its row holds.
void apply_arcade_options(Setup& setup) {
    const menu::GameSettings o = menu::settings_from(setup.options);
    setup.penalty_option = o.penalty == "SPEED_LIMITATION" ? 1 : o.penalty == "PASSING_PITLANE" ? 2 : 0, setup.tire_damage = o.tire_damage;
    race::arcade_rules(setup.event_row, setup.penalty_option, setup.tire_damage);
}

// The screen settings from the game's options (the Picture Quality page's race_color_correction,
// replay_color_correction) at a race's start, and what the pause changed back into them after it.
void pictures_from_options(const std::map<std::string, menu::OptionValue>& options) {
    const menu::GameSettings s = menu::settings_from(options);
    picture_settings(false).v = s.race_picture, picture_settings(true).v = s.replay_picture;
}
void pictures_to_options(std::map<std::string, menu::OptionValue>& options) {
    options["race_color_correction"] = menu::picture_text(picture_settings(false).v);
    options["replay_color_correction"] = menu::picture_text(picture_settings(true).v);
}

// The game's play list of the races' music as the race's sound takes it (null: none filled), and
// what a race leaves of it (its position, the pieces played) back in the game.
std::shared_ptr<audio::RacePlaylist> playlist_from(const menu::GameState::PlayList& list) {
    if (list.rows == 0) return nullptr;
    auto p = std::make_shared<audio::RacePlaylist>(std::min<size_t>(list.rows, list.row.size()));
    for (size_t i = 0; i < p->rows().size(); ++i) {
        audio::RacePlaylist::Row& r = p->rows()[i];
        r.enabled = list.row[i].enabled != 0, r.played = list.row[i].played != 0, r.order = list.row[i].order;
    }
    p->set_position(list.position);
    p->set_shuffle(list.shuffle != 0, list.seed);
    return p;
}
void playlist_to(const audio::RacePlaylist& p, menu::GameState::PlayList& list) {
    list.position = u16(std::max(0, p.position()));
    for (size_t i = 0; i < p.rows().size() && i < list.row.size(); ++i) list.row[i].played = p.rows()[i].played ? 1 : 0;
}

// The play list of the races' music a new game has: the configuration script's (init_raceplaylist),
// from menus booted for it (null when they cannot be).
std::shared_ptr<audio::RacePlaylist> new_game_playlist(App& app) {
    if (!app.vfs()) return nullptr;
    try {
        menu::Runtime::Config config;
        gt3r::Vfs* vfs = app.vfs();
        config.list = [vfs](const std::string& folder) { return vfs->list_dir(folder); };
        if (Disc* disc = app.disc()) config.program_image = [disc] { return disc->program_image(); }, config.region = disc->info().region, config.product = disc->info().product;
        config.data_dir = app.save_dir();
        menu::Runtime rt([vfs](const std::string& path) { return vfs->read(path); }, config);
        rt.boot();
        return playlist_from(rt.game().bgm_playlist);
    } catch (const std::exception& e) {
        LOG_WARN("Drive: the races' play list: %s", e.what());
        return nullptr;
    }
}

namespace {

// The race itself: the world (race_world.h), its flow (race_flow.h) and the cameras.
class Race {
public:
    Race(App& app, const Setup& setup, const std::vector<db::CarEntry>& cars) : app_(&app), setup_(setup), disc_(app.disc()), db_(app.db()) {
        // The first car is the one asked for; the others follow it in the car list.
        size_t first = 0;
        for (size_t i = 0; i < cars.size(); ++i)
            if (cars[i].label == setup.car || cars[i].model == setup.car) first = i;
        WorldSetup ws;
        ws.course = setup.course;
        ws.smoke = setup.smoke, ws.reflection = setup.reflection, ws.drivers = setup.drivers, ws.rail = setup.rail;
        ws.computer_player = setup.auto_drive;
        ws.conductor = setup.conductor, ws.section = setup.rules.section;
        ws.own_hold = setup.skip == 0 && race::start_hold_steps(setup.start, setup.start_seconds) > 0;
        ws.pace = setup.pace;
        if (setup.online) ws.lan_wear = setup.online->rules.tire_wear ? 1 : 0, ws.lan_boost = setup.online->rules.boost;
        ws.bspec_book = setup.bspec_book, ws.bspec_course_marks = setup.bspec_course_marks, ws.bspec_course_known = setup.bspec_course_known;
        ws.bspec_info = setup.bspec_info;
        ws.event_row = setup.event_row;
        // The race's conductor: a run alone (its virtual 6 answers 1: the time trial and free run, the license tests but the
        // three trainings, the machine test), and whose class grips the event's row gives.
        const int license_test = setup.race.size() >= 4 ? std::atoi(setup.race.c_str() + setup.race.size() - 4) : 0;
        // (Prologue's 0x3B48B8: a test that starts on the move is not a run alone)
        const bool training = app.db() && app.db()->prologue() ? !setup.test_starts.empty() : license_test == 5 || license_test == 10 || license_test == 15;
        ws.pace.solo = setup.solo || setup.sequence == "time_trial" || setup.sequence == "freerun" || setup.sequence == "machinetest" || (is_license(setup.sequence) && !training);
        ws.pace.random_spread = setup.conductor == race::Conductor::Other;
        ws.event_grips = is_license(setup.sequence) || setup.sequence == "mission" || setup.sequence == "practice";
        if (app.db() && app.db()->prologue()) { // (Prologue's conductors' virtuals 43 and 39: a lesson's no pits and mode 3, a free run's no pits)
            if (is_license(setup.sequence)) ws.pit_rule = {false, 3};
            else if (free_run(setup.sequence)) ws.pit_rule = {false, 0};
        }
        ws.laps = setup.laps;
        ws.options = setup.options;
        ws.playlist = setup.playlist;
        ws.remember_song = !setup.demo_run; // (a demonstration's songs are not the next race's)
        // The grid: the player at the back, the others ahead of him in entry order.
        std::vector<int> places = race::grid_places(size_t(setup.cars), 0);
        if (setup.grid_slots.size() == places.size()) places = setup.grid_slots;
        for (int i = 0; i < setup.cars; ++i) {
            WorldEntry e;
            e.label = i == 0 || setup.opponents.empty() ? cars[(first + size_t(i) * 37) % cars.size()].label
                                                         : setup.opponents[size_t(i - 1) % setup.opponents.size()];
            e.paint = size_t(i) < setup.paints.size() ? setup.paints[size_t(i)] : i == 0 ? setup.paint : u32(i);
            e.grid_place = places[size_t(i)];
            if (setup.start == race::StartType::Rolling) {
                // In single file behind the line: the last place the course's distance back, its spacing
                // between places (docs/formats/race_flow.md "Which start a course has").
                e.start_speed = setup.start_speed, e.start_kind = setup.start_kind;
                e.start_distance = float(sim::rules::rolling_start_distance(-int(std::lround(setup.start_back)), int(std::lround(setup.start_spacing)), setup.cars, e.grid_place));
            }
            if (size_t(i) < setup.test_starts.size()) e.start_speed = setup.test_starts[size_t(i)][0] / 3.6f, e.start_distance = setup.test_starts[size_t(i)][1];
            if (i == 0 && setup.row_start_kmh > 0) e.start_speed = float(setup.row_start_kmh) / 3.6f, e.start_distance = float(setup.row_start_m);
            // (A free practice, 0x3F4F10: the player's car a pit start (kind 6) in its box; the others rolling at 120 km/h from
            // 300 + 200 x their number metres behind the line)
            if (free_practice(setup) && i == 0) e.start_kind = 6, e.start_speed = 0;
            else if (free_practice(setup)) e.start_speed = race::kQualifyStartKmh / 3.6f, e.start_kind = 5, e.start_distance = race::qualify_start_distance(size_t(i));
            if (i == 0) { // (what the player chose: RaceWorld::PlayerChoice)
                e.automatic = setup.player.automatic, e.asm_on = setup.player.asm_on, e.tcs_on = setup.player.tcs_on;
                e.wheel_aid = setup.player.wheel_aid, e.driver = setup.player.wheel_lock;
            }
            else e.wheel_aid = app.db() && !app.db()->prologue(); // (a computer's entry has it: every recorded race's, replay.md)
            if (i == 0) e.equipment = setup.player_equipment, e.condition = setup.player_condition, e.wing = setup.wing, e.wheel = setup.wheel;
            else if (size_t(i - 1) < setup.opponent_equipment.size() && setup.opponent_equipment[size_t(i - 1)]) {
                // An opponent entered as its pool enters it: its parts, settings and the paint the pool
                // gives (0xFF: the race's choice, here by its number).
                e.equipment = setup.opponent_equipment[size_t(i - 1)];
                if (const u8 p = e.equipment->b(0x18); p != 0xFF && size_t(i) >= setup.paints.size()) e.paint = p;
            }
            if (setup.online && i > 0) { // (its owner's gearbox, aids and condition)
                const net::RaceCar& c = setup.online->cars[setup.online_order[size_t(i)]];
                e.automatic = c.automatic, e.asm_on = c.asm_on, e.tcs_on = c.tcs_on, e.wheel_aid = c.wheel_aid, e.driver = c.driver, e.condition = c.condition, e.wing = c.wing;
                e.remote = true;
            }
            ws.entries.push_back(e);
        }
        if (setup.world_record) { // (a saved replay's race as it was set up; the music this race's)
            std::shared_ptr<audio::RacePlaylist> playlist = ws.playlist;
            ws = setup.world_record->setup, ws.playlist = std::move(playlist);
        }
        world_ = std::make_unique<RaceWorld>(app, ws);
        world_->check_steps(setup.check_replay);
        world_->set_player(setup.player);
        inputs_.resize(size_t(setup.cars));
        if (const ByteSpan rep = world_->course().section(course::kSlotReplay); race::ReplayScript::is_script(rep)) {
            try {
                replay_script_ = race::ReplayScript::parse(rep);
            } catch (const std::exception& e) {
                LOG_WARN("Replay cameras: %s", e.what());
            }
        }
        if (const ByteSpan scenic = world_->course().section(kSlotScenic); race::ReplayScript::is_script(scenic)) {
            try {
                scenic_script_ = race::ReplayScript::parse(scenic);
            } catch (const std::exception& e) {
                LOG_WARN("Scenic shots: %s", e.what());
            }
        }
        for (int k = 0; k < 2; ++k)
            if (const ByteSpan mot = world_->course().section(k ? race::kSlotReplayStartMotion : race::kSlotStartMotion); race::CameraMotion::is_motion(mot)) {
                try {
                    (k ? replay_motion_ : start_motion_) = race::CameraMotion::parse(mot);
                } catch (const std::exception& e) {
                    LOG_WARN("Start shots: %s", e.what());
                }
            }
        if (start_motion_.clips.empty())
            for (int k = 0; k < 2; ++k) // (Prologue's start cameras, race/start_camera_prologue.h)
                if (const ByteSpan rep = world_->course().section(k ? race::kSlotPrologueReplayStart : race::kSlotPrologueStart); race::ReplayScript::is_script(rep)) {
                    try {
                        start_paths_[k] = race::ReplayScript::parse(rep);
                    } catch (const std::exception& e) {
                        LOG_WARN("Start shots: %s", e.what());
                    }
                }
        for (const course::Runway::Triangle& t : world_->course().road().triangles) stop_area_ = stop_area_ || (t.kind & 4) != 0;
        if (disc_ && disc_->info().game == Game::GT4) release_ = sim::Program::load(*disc_).release();
        {
            // (Gran Turismo 3's road, Prologue's: a goal distance inside the lap ends a license test there)
            const course::Runway& r = world_->course().road();
            goal_v_ = r.gtrw && r.goal_v > 0 && r.goal_v < r.length - 1 ? r.goal_v : -1;
            gt3_road_ = r.gtrw != nullptr;
            camera_.set_prologue(gt3_road_);
            if (gt3_road_ && app.disc()) try { // (Prologue's camera on a finished license test)
                    const sim::Program program = sim::Program::load(*app.disc());
                    const auto real = [&](u32 at) { return std::bit_cast<float>(program.w(at)); };
                    if (is_license(setup.sequence)) // (the judge's pit zone, 0x42A670)
                        if (const std::optional<course::AiData> data = sim::ai::Field::read(*app.disc(), setup.course)) {
                            const sim::RoadGround ground(r);
                            pit_zone_ = race::prologue::pit_zone(sim::ai::CourseLines(*data, ground, sim::ai::Tables::load(program)));
                        }
                    if (sim::PrologueProgram::locate(program).recognized()) finish_camera_.fov = real(0x504674), finish_camera_.pitch = real(0x504678), finish_camera_.distance = real(0x50467C);
                } catch (const std::exception&) {
                }
        }
        ByteSpan road_section = world_->course().section(course::kSlotRunway);
        if (road_section.empty()) road_section = world_->course().section(course::kSlotRoadGtrw); // (Prologue's)
        splits_ = race::road_list(road_section, 0);
        if (splits_.size() > 3 && gt3_road_) splits_.resize(3); // (0x3B5FF8: four sectors at most)
        // Custom .glb tracks without kSlotRunway: synthesize 2 splits (1/3 and 2/3) so sectors & partial delta work.
        if (splits_.empty() && world_->lap_length() > 300.0f) {
            const float len = world_->lap_length();
            splits_ = {len / 3.0f, len * 2.0f / 3.0f};
        }
        const size_t n_sec = splits_.size() + 1;
        sector_cur_ms_.assign(n_sec, -1);
        sector_best_ms_.assign(n_sec, -1);
        sector_ref_ms_.assign(n_sec, -1);
        sector_state_.assign(n_sec, 0);
        judge_ = race::LicenseJudge(setup.rules);
        if (setup.rules.section >= 0)
            LOG_INFO("Drive: the test's section %d: from %.1f m to the goal at %.1f m", setup.rules.section, double(world_->start_race().section_start),
                     double(world_->start_race().goal));
        mount_ = gt3_road_ ? race::DriveCamera::prologue_view(setup.view) : setup.view;
        auto_load_ghost();
        begin_run(setup.bspec);
        built_ = true;
        // A scripted run that skips ahead: those steps unseen.
        if (setup.pit) world_->pit_command(0), pit_pending_ = !world_->pit_requested(0);
        for (int i = 0; i < setup.skip; ++i) step({}, true);
        if (setup.replay > 0) {
            // A run driven unseen, then shown through the replay cameras.
            for (int i = 0; i < setup.replay; ++i) step({}, true);
            start_replay();
        }
    }

    // The cars on the grid and the start's hold from the beginning; `watched`: the computer drives the
    // player's car too (B-spec).
    void set_bspec_book(const std::array<u16, 3 * 64>& book, const std::array<u8, 8>& marks) { world_->set_bspec_book(book, marks); }
    // The player's garage car's condition block from the next run on (each run of a sequence starts from the riding car's,
    // 0x10F948, as the last run left it, 0x10FA58).
    void set_player_condition(const std::optional<std::array<u8, 0x20>>& c) {
        if (!setup_.player_condition || !c || *c == *setup_.player_condition) return;
        setup_.player_condition = c, world_->set_condition(0, c), stale_ = true;
    }
    const WorldSetup& world_setup() const { return world_->setup(); }
    // What the player chose for his car (the next run's).
    void set_player(const RaceWorld::PlayerChoice& c) { stale_ = world_->set_player(c) || stale_; }
    // The player's car's parts and settings from the next run on.
    void set_player_equipment(const sim::Equipment& eq) {
        setup_.player_equipment = eq;
        world_->set_equipment(0, eq);
        stale_ = true;
    }
    // The race's flow of a run (a replay's: its cars' crossings by its first state's places).
    race::FlowSetup flow_setup(std::span<const race::CarState> first = {}) const {
        race::FlowSetup fs;
        fs.start = setup_.skip > 0 ? race::StartType::None : setup_.start;
        fs.start_seconds = setup_.start_seconds;
        if (is_time_trial_mode() && fs.start == race::StartType::Ten) {
            fs.start = race::StartType::Given;
            fs.start_seconds = 3;
        }
        fs.laps = setup_.laps;
        fs.limit_ms = setup_.online || setup_.conductor != race::Conductor::Other ? 0 : race::row_time_limit_ms(setup_.event_row);
        if (setup_.limit_seconds > 0) fs.limit_ms = s64(setup_.limit_seconds) * 1000;
        fs.player = 0;
        fs.lap_length = world_->lap_length();
        fs.player_clock = !setup_.test_starts.empty();
        for (const std::array<float, 2>& s : setup_.test_starts) fs.past_line.push_back(s[1] > 0);
        // Where the cars' crossings start, the goal, a test's section (GT4's roads).
        const course::Runway& road = world_->course().road();
        // (Prologue, 0x3C9790, counts by the split points alone: a road without any 0.)
        fs.counted = !road.gtrw || !splits_.empty();
        fs.goal = road.gtrw ? -1 : world_->start_race().goal;
        if (!road.gtrw && world_->simulated()) {
            fs.sectors = world_->start_race().sectors;
            fs.section_start = world_->start_race().section_start;
            for (size_t i = 0; i < world_->car_count(); ++i) {
                const bool at = i < first.size();
                fs.crossings.push_back(at ? world_->start_crossings(i, first[i].course_v) : world_->start_crossings(i));
                fs.marks.push_back(world_->start_of(i).start.mark);
                fs.back.push_back(u8(at ? world_->start_back(i, first[i].course_v) : world_->start_back(i)));
            }
            if (setup_.conductor != race::Conductor::Other) fs.test_kind = setup_.rules.kind, fs.mission = setup_.conductor == race::Conductor::Mission;
            fs.timed_from_start = setup_.row_start_kmh > 0;
            fs.no_lap = world_->start_race().way == 1;
        } else fs.sectors = splits_;
        if (free_practice(setup_) && !(db_ && db_->prologue()))
            for (size_t i = 0; i < world_->car_count(); ++i) fs.practice_grid.push_back(grid_place(i));
        // A machine test: its goal and split points by its kind (vf39 / vf42 / vf43), the run ended at the goal.
        if (setup_.machine_test != 0 && disc_) {
            const race::MachineTestCourse mt = race::machine_test_course(sim::Program::load(*disc_), setup_.machine_test);
            fs.machine_test = setup_.machine_test, fs.goal = mt.goal, fs.sectors = mt.splits;
        }
        return fs;
    }
    // `shown`: the time trial's and free run's Demonstration (race mode 4): the player's car driven by the computer, shown as a
    // replay is (race_flow.md "The time trial's and free run's Demonstration").
    void begin_run(bool watched = false, bool demo = false, bool shown = false) {
        if (!demo && demo_run_) end_demo();
        live_demo_ = shown;
        // (A demonstration drives the player's car by its recording.)
        world_->set_computer_player(demo ? demo_bspec_ : watched || shown || setup_.auto_drive);
        // (the lesson page's recorded run drove with its own aids: the player's again; GT4R_LESSON_DRIVE=1: the recording drives
        // the lesson itself, for checks)
        const bool recorded = !demo && preview_pads_;
        lesson_pads_ = nullptr, lesson_at_ = 0;
        if (recorded) {
            std::vector<std::optional<WorldEntry>> over;
            if (SDL_getenv("GT4R_LESSON_DRIVE")) lesson_pads_ = preview_pads_, over = recorded_entry();
            preview_pads_ = nullptr;
            world_->set_entry_overrides(std::move(over)); // (restarts)
        } else if (!demo && (ran_ || watched != watched_ || stale_)) world_->restart();
        if (!demo) stale_ = false;
        watched_ = watched;
        ran_ = true;
        // B-spec: the pace "Steady", the course's cameras (the camera manager's mode 1), the help strip shown.
        bspec_pace_ = 3, overtake_steps_ = 0, bspec_help_ = true, focus_ = 0, name_steps_ = -1;
        mail_ = {}, records_.clear();
        recording_ = !demo && recordable();
        bspec_start_ = watched ? world_->bspec_record(0) : std::nullopt;
        snapshot_ = false, dissolve_total_ = dissolve_left_ = 0; // (a cut of the menus' scene behind the page ends with it)
        if (before_tv_ && mount_ == kTvView) mount_ = *before_tv_; // (the results page's cameras, back to the player's view)
        before_tv_.reset();
        if (own_view_ && !watched) mount_ = *own_view_, own_view_.reset();
        if (watched && !own_view_) own_view_ = mount_;
        if (watched) mount_ = kTvView;
        menu_scene_ = false;
        prev_cars_.clear();
        flow_.begin(flow_setup(), world_->cars());
        world_->begin_animations(float(flow_.hold_total()) / 60);
        for (size_t i = 0; i < world_->car_count(); ++i) world_->set_crossings(i, flow_.car(i).counter), world_->set_back_crossings(i, flow_.car(i).back), world_->set_rank(i, flow_.place(i));
        // A recorded free run starts at its lap's line (the recorder's state: the clock two steps on, its times from the line, 0x359D40).
        if (demo && demo_run_ && setup_.solo && !demo_run_->demo.streams.empty())
            if (const std::optional<replay::RecorderState> st = replay::recorder_state(demo_run_->demo.streams[0]); st && world_->resume(*st)) {
                flow_.resume(0, 2, (100 - s64(st->units) + s64(st->remainder) - 1) / 3, 100, world_->cars()[0].course_v);
                world_->set_crossings(0, flow_.car(0).counter), world_->set_back_crossings(0, flow_.car(0).back);
            }
        license_failed_ = false, cones_met_ = 0, graded_place_ = 0, run_ended_ = run_driven_ = false;
        wrong_way_ = false, wrong_prev_ = -1;
        judge_ = race::LicenseJudge(judge_.rules());
        finish_camera_.angle = 0;
        goal_prev_ = -1;
        board_.begin(world_->car_count(), 0, result_words_, flow_.setup().limit_ms > 0);
        camera_.reset(world_->cars()[0]);
        history_.clear(), pit_history_.clear(), run_dist_.clear(), saved_recording_.clear(), behind_.reset();
        ran_steps_ = 0, record_.reset(), rerun_ = false;
        demo_history_ = demo;
        if (!demo) page_demo_ = false;
        begin_ghost(watched || demo || shown);
        if (audio::RaceSound* sound = world_->sound()) {
            sound->forget_recording();
            // (built for its menus, the run is not begun yet: its page comes first)
            if (built_ || setup_.sequence.empty()) sound->begin_run(audio::race_music(setup_.sequence, setup_.race, last_race_), int(flow_.setup().start));
            license_sounded_ = false;
        }
        split_prev_.clear(), split_first_.clear(), split_through_.clear(), split_steps_ = -1;
        cur_delta_table_.assign(delta_bins(), -1);
        sector_cur_ms_.assign(splits_.size() + 1, -1);
        sector_state_.assign(splits_.size() + 1, 0);
        sector_prev_split_ms_ = 0;
        last_delta_lap_counter_ = -1;
        pace_lists_.reset(int(splits_.size()) + 1), pace_prev_.clear();
        lap_first_.clear(), laps_seen_.clear(), lap_through_.clear(), event_gap_ms_ = 0, event_gap_car_ = -1, event_to_best_ = false, split_to_best_ = false;
        lead_gap_steps_ = gap_line_steps_ = -1;
        distance_ = 0, bspec_distance_ = 0, shown_steps_ = 0, hand_over_step_ = -1;
        replaying_ = page_replay_ = false, over_ = false;
        event_steps_ = -1, license_line_ms_ = -1, machine_line_.clear(), machine_speed_ = gt3r::ee::F();
        release_past_line();
        begin_start_camera(false);
        if (net_) attach_online(net_); // (the world's session may be a new one)
    }

    // The scene behind the race's menus: the cars standing on the grid, the course's scenic shots
    // (the last run is kept for its replay). `demo_label`: a license test's recorded demonstration.
    void stand(bool guide = false, const std::string& demo_label = {}) {
        keep_record(); // (the scene restarts the race)
        world_->set_ghost(std::nullopt, kGhostAlpha);
        page_demo_ = false;
        // A Gran Turismo 4 license test's page (quick-license) runs the race in mode 2 behind it (0x11D1B8): the player's last
        // run as its replay, the replay's start shots and cameras; before any run, the test's demonstration, the recorded run
        // driven again under the same cameras, with no race display and no sound, from its start again when it ends (✔ the
        // original on a console: the B-1 page before any run, Best 0'00.000, over the Demio on the Test Course). The course's
        // scenic shots are not used there. (PCSX2 shows the page black before a run, its "View a demo run" doing nothing
        // then too: there the demonstration's recording is not there to play.)
        if (!gt3_road_ && is_license(setup_.sequence)) {
            if (players_run()) {
                start_replay(true);
                return;
            }
            if (!demo_label.empty() && begin_demo(*app_, demo_label)) {
                page_demo_ = true, page_demo_label_ = demo_label;
                world_->quiet();
                return;
            }
        }
        // Prologue's page (Gran Turismo 3's road) runs the race behind it as a replay shows one: the computer drives the
        // player's car too, the start's hold under the replay's start shots, then the course's replay cameras, the cars
        // not heard (the original's Tsukuba page, reference/14-prologue/round5). A lesson's page plays the lesson's recorded run
        // (✔ the original's lesson 1, its car on our run's line: reference/37-prologue-medal).
        preview_ = gt3_road_ && setup_.skip == 0;
        preview_pads_ = preview_ ? &recorded_run() : nullptr;
        if (preview_pads_ && preview_pads_->pads.empty()) preview_pads_ = nullptr;
        preview_at_ = 0;
        // The lesson's guide film: the course's scenic shots once, then the run under the replay's monitors (✔ lesson 1's).
        guide_ = !guide || !preview_ ? 0 : scenic_script_.records.empty() ? 2 : 1;
        guide_done_ = false, guide_steps_ = 0;
        if (preview_) world_->set_computer_player(!preview_pads_);
        if (preview_pads_) {
            world_->set_entry_overrides(recorded_entry()); // (restarts)
        } else if (ran_ || preview_) world_->restart();
        ran_ = true;
        menu_scene_ = true, replaying_ = page_replay_ = false, over_ = false;
        prev_cars_.clear();
        world_->quiet();
        world_->clear_effects();
        scenic_.reset(&scenic_script_);
        start_camera_.begin(nullptr, false, 0, {}, world_->cars()[0]);
        if (preview_) {
            preview_hold_ = preview_start();
            if (preview_pads_) { // (its crossings of the line: the car let go by the driver that brings it there, the places)
                preview_flow_.begin(flow_setup(), world_->cars());
                for (size_t i = 0; i < world_->car_count(); ++i) world_->set_crossings(i, preview_flow_.car(i).counter), world_->set_back_crossings(i, preview_flow_.car(i).back), world_->set_rank(i, preview_flow_.place(i));
                release_past_line();
            }
            camera_.reset(world_->cars()[0]);
            replay_camera_.reset();
            tv_valid_ = false;
            begin_start_camera(true, preview_hold_);
        }
    }
    // The guide film: whether the run is on (not the shots before it), its seconds from its start's end, and its end.
    bool guide_run() const { return menu_scene_ && guide_ == 2; }
    bool guide_done() const { return guide_ != 0 && guide_done_; }
    float guide_time() const { return std::max(0.0f, float(guide_steps_ - preview_start()) / 60); }
    // The start's hold of the page's run: a lesson's 4 s (none on the move), else 10 s.
    int preview_start() const { return !preview_pads_ ? 10 * 60 : setup_.test_starts.empty() ? 4 * 60 : 0; }
    // The cars that start past the line.
    void release_past_line() {
        for (size_t i = 0; i < setup_.test_starts.size() && i < world_->car_count(); ++i)
            if (setup_.test_starts[i][1] > 0) world_->release_start(i);
    }
    bool has_run() const { return ran_steps_ > 0 || !history_.empty(); }
    bool players_run() const { return has_run() && !demo_history_; } // (the history is the player's run, not a demonstration's)
    bool page_demo() const { return page_demo_; }
    size_t run_steps() const { return ran_steps_; }

    // The last run as a saved replay, and a saved replay played back.
    race::ReplayFile replay_file(const std::string& sequence, const std::string& race_label) const {
        race::ReplayFile f;
        f.course = setup_.course, f.sequence = sequence, f.race = race_label, f.laps = setup_.laps;
        for (size_t i = 0; i < world_->car_count(); ++i) f.cars.push_back({world_->setup().entries[i].label, world_->setup().entries[i].paint});
        if (const std::shared_ptr<const WorldRecord> r = run_record()) f.other.emplace_back(race::ReplayFile::kWorldRecord, r->encode());
        if (recording_ && !records_.empty()) try {
                const Bytes b = recording();
                if (!b.empty()) f.other.emplace_back(race::ReplayFile::kRecording, b);
            } catch (const std::exception& e) {
                LOG_WARN("Drive: the run's recording: %s", e.what());
            }
        return f;
    }
    // Whether a run of this race is kept as the program keeps it too (race/race_recording.h): an arcade single race or a license test
    // from its start.
    bool recordable() const {
        if (!disc_ || !db_ || db_->prologue() || setup_.event_row.empty() || setup_.skip != 0 || setup_.auto_drive || !world_->simulated()) return false;
        if (is_license(setup_.sequence)) return setup_.conductor == race::Conductor::License || setup_.conductor == race::Conductor::Training;
        return setup_.sequence == "single_race" && world_->computer_drivers();
    }
    Bytes recording() const {
        race::RecordingSetup rs;
        const db::Labels *races = db_->labels("RACE"), *courses = db_->labels("COURSE");
        const std::string name = setup_.race.empty() ? "sample_entry_6" : setup_.race;
        std::optional<u32> event;
        for (const std::string& l : db::race_labels(name, disc_ ? disc_->info().region : std::string())) // (a test's code by its region: find_event)
            if (!event && races) event = races->id(l);
        const std::optional<u32> course = courses ? courses->id(setup_.course) : std::nullopt;
        if (!event || !course) return {};
        rs.event = u64(races->table_id) << 32 | *event, rs.course = u64(courses->table_id) << 32 | *course;
        if (is_license(setup_.sequence)) rs.race_class = setup_.conductor == race::Conductor::Training ? "RaceTraining" : "RaceLicense";
        rs.bspec = watched_, rs.laps = setup_.laps;
        rs.penalty = setup_.penalty_option, rs.tire_damage = setup_.tire_damage;
        if (bspec_start_) rs.driver = *bspec_start_;
        const auto& me = flow_.car(0);
        rs.time_ms = flow_.player_finished() ? flow_.run_ms(0) : std::max<s64>(0, me.last_lap_ms);
        rs.best_ms = me.laps_done > 0 ? me.best_lap_ms : -1;
        if (is_license(setup_.sequence)) { // (a test's time is its best too; a failed one has none)
            if (license_failed_ || !flow_.player_finished()) rs.time_ms = 0;
            rs.best_ms = rs.time_ms > 0 ? rs.time_ms : -1;
        }
        rs.playlist = setup_.playlist_bytes;
        std::vector<sim::Entry> entries = world_->session_entries();
        for (size_t i = 0; i < entries.size(); ++i) entries[i].equipment.bytes[0x18] = u8(world_->setup().entries[i].paint);
        return race::recording_file(race::make_recording(rs, entries, records_), sim::Program::load(*disc_), u32(std::time(nullptr)));
    }
    // The last run's record (kept once its replay plays: the replay leaves the world where it stops); none for a run that is not
    // kept so (RaceWorld::recordable).
    std::shared_ptr<const WorldRecord> run_record() const {
        if (record_) return record_;
        if (ran_steps_ > 0 && world_->recordable() && !world_->playing()) return std::make_shared<const WorldRecord>(world_->record());
        return nullptr;
    }
    // The run's record kept before the race is restarted for something else (the scene behind the menus): its replay's.
    void keep_record() {
        if (!record_) record_ = run_record();
    }
    void play_saved(race::ReplayFile&& f) {
        (void)f;
        record_ = setup_.world_record;
        if (!record_) return;
        ran_steps_ = record_->steps;
        if (audio::RaceSound* sound = world_->sound()) sound->forget_recording(); // (heard from the race run again)
        ran_ = true;
        // (The replay's music: the play list's next piece, as a race's first.)
        if (audio::RaceSound* sound = world_->sound()) sound->rolling();
        start_replay();
    }

    void begin_start_camera(bool replay, int hold_steps = -1) {
        const race::CameraMotion& m = replay ? replay_motion_ : start_motion_;
        const course::Runway& road = world_->course().road();
        course::Runway::Place grid;
        if (!road.grid.empty()) grid = road.grid[0];
        // (The long clip's anchor: the place, its height from the road under it (0x3FCA08); a grid place's
        // own height is rough on some courses: Apricot Hill's are 4 m under the road, playtest B25.)
        if (float y; !road.grid.empty() && road.height_at(grid.pos.x, grid.pos.z, grid.pos.y + 50.0f, y)) grid.pos.y = y;
        const int hold = hold_steps >= 0 ? hold_steps : replay ? flow_.hold_total() : flow_.hold_left();
        if (m.clips.empty() && !start_paths_[replay ? 1 : 0].records.empty()) {
            start_camera_.begin_prologue(&start_paths_[replay ? 1 : 0], replay, hold);
            return;
        }
        start_camera_.begin(m.clips.empty() ? nullptr : &m, replay, hold, grid, replay && hold_steps < 0 && !history_.empty() ? history_[0][0] : world_->cars()[0]);
    }

    // One simulation step: the player's car from the pad (or the simple driver), the others by the
    // simple driver, each on its own side of the line.
    // `player`: the controller's answer (input/player_controls.h).
    void step(const input::RaceInput& player, bool auto_drive) {
        step_narration();
        if (menu_scene_ && preview_ && guide_ == 1) {
            const size_t shot = scenic_.shot();
            scenic_.step();
            if (scenic_.shot() != shot && scenic_.dissolve() > 0) begin_dissolve(int(std::lround(scenic_.dissolve_seconds() * 60)));
            step_dissolve();
            if (scenic_.shot() < shot || scenic_script_.records.size() == 1) guide_ = scenic_.shot() < shot ? 2 : guide_;
            return;
        }
        if (menu_scene_ && preview_) {
            keep_previous();
            if (guide_ == 2) {
                ++guide_steps_;
                const size_t length = std::max<size_t>(recorded_run().pads.size(), 600);
                if (size_t(guide_steps_) > length + 60) guide_done_ = true;
            }
            const bool hold = preview_hold_ > 1; // (as RaceFlow::holding)
            if (preview_hold_ > 0) --preview_hold_;
            for (race::CarInput& in : inputs_) in = {};
            if (preview_pads_) {
                if (preview_at_ < preview_pads_->pads.size()) {
                    inputs_[0] = sim::ai::pad_input(replay::PadRecord{preview_pads_->pads[preview_at_].bytes});
                    inputs_[0].pad = &preview_pads_->pads[preview_at_];
                }
                if (const char* every = SDL_getenv("GT4R_DEMO_LOG"); every && std::atoi(every) > 0 && preview_at_ % size_t(std::atoi(every)) == 0) {
                    const race::CarState& c = world_->cars()[0];
                    LOG_INFO("Drive: the page's run step %zu: %.2f km/h at (%.2f, %.2f)", preview_at_, double(c.speed) * 3.6, double(c.position.x), double(c.position.z));
                }
                ++preview_at_;
                world_->step(inputs_, hold, false, u32(std::max(0, preview_hold_)));
                const race::RaceFlow::Events ev = preview_flow_.step(world_->cars());
                for (const size_t i : ev.started) world_->release_start(i);
                for (size_t i = 0; i < preview_flow_.car_count(); ++i) world_->set_crossings(i, preview_flow_.car(i).counter), world_->set_back_crossings(i, preview_flow_.car(i).back), world_->set_rank(i, preview_flow_.place(i));
            } else world_->step(inputs_, hold, true);
            if (preview_pads_ && preview_at_ > preview_pads_->pads.size() && guide_ == 0) { // (the recording has run out: again)
                stand();
                return;
            }
            start_camera_.step();
            camera_.step(world_->cars()[0], kStep);
            step_tv(world_->cars()[0], 0);
            return;
        }
        if (menu_scene_) {
            const size_t shot = scenic_.shot();
            scenic_.step();
            // The scenic shots' cuts dissolve (mode 5: the ended record's seconds).
            if (scenic_.shot() != shot && scenic_.dissolve() > 0) begin_dissolve(int(std::lround(scenic_.dissolve_seconds() * 60)));
            step_dissolve();
            return;
        }
        keep_previous();
        if (replaying_) {
            // The recorded run again; it ends at its end.
            extend_replay();
            if (replay_at_ + 1 >= history_.size()) {
                if (page_replay_) return start_replay(true);
                replay_done_ = true;
                return;
            }
            ++replay_at_;
            note_shown_step();
            if (!rerun_) world_->animate_on(1, history_[replay_at_]); // (a race run again animates them in its steps)
            const bool replay_hold = replay_flow_.holding();
            // (A free run's hand-over again at the run's step of it: the replay's START, its sound and the free run's plate.)
            if (hand_over_step_ >= 0 && replay_at_ + 1 == size_t(hand_over_step_)) replay_flow_.signal_start();
            const race::RaceFlow::Events replay_ev = replay_flow_.step(history_[replay_at_]);
            step_replay_lines(replay_ev);
            step_behind();
            start_camera_.step();
            step_view(history_[replay_at_]);
            if (replay_ev.start) free_run_start();

            const size_t car = focus();
            camera_.step(history_[replay_at_][car], kStep);
            step_gear(history_[replay_at_][car]);
            if (diving()) step_dive(history_[replay_at_]);
            else step_tv(history_[replay_at_][car], car);
            // The music ducked under the course's replay-script shots (the designer's cameras).
            if (page_replay_) return;
            if (audio::RaceSound* sound = world_->sound()) {
                sound->set_replay_shot(tv_valid_ && !start_camera_.active());
                // The start's count heard again from the replay's own (RaceSound::replay: a run started from a hold).
                if (replay_hold) sound->count(replay_flow_.hold_left());
                if (replay_ev.start) sound->start();
            }
            hear(history_[replay_at_], false);
            return;
        }
        // The demonstration behind a license test's page: again from its start when its recording runs out.
        if (page_demo_ && demo_over()) {
            enter_demo(false);
            world_->quiet();
            return;
        }
        const std::span<const race::CarState> cars = world_->cars();
        ++shown_steps_;
        const bool hold = flow_.holding();
        // A rolling start: the player's car is driven for him until it takes the line.
        auto_drive = auto_drive || flow_.player_finished() || handing_over();
        // The computer drivers (race_world.h) drive their cars; without them the simple driver follows
        // the road's line.
        const bool drivers = world_->computer_drivers();
        for (size_t c = 0; c < inputs_.size(); ++c)
            inputs_[c] = hold || (drivers && (c > 0 || watched_ || live_demo_ || setup_.auto_drive)) || (c == 0 && !auto_drive) ? race::CarInput{}
                                                                                       : race::follow_line(world_->line(), cars[c], c & 1 ? 2.0f : -2.0f, 1.0f - 0.05f * float(c));
        // (What the pad asks during the hand-over: "GET READY TO DRIVE" once the throttle is held.)
        // (The request's part of the input phase: B-spec's commands and the pit menu's choice in the frame, taken as a recording's are.)
        sim::rules::PadFrame pad = watched_ || live_demo_ ? sim::rules::PadFrame{} : player.frame;
        if (setup_.line_pad > 0 && !watched_ && !auto_drive && !hold) {
            // `drive=line`: the simple driver's input as an analog pad's frame (steer, throttle, brake at 1 / 4096).
            const race::CarInput l = race::follow_line(world_->line(), cars[0], 0.0f, setup_.line_pad);
            pad = {};
            pad.flags = 7, pad.kind = 3;
            pad.steer = gt3r::s16(std::lround(std::clamp(-l.steer, -1.0f, 1.0f) * 4096.0f));
            pad.throttle = u16(std::lround(std::clamp(l.throttle, 0.0f, 1.0f) * 4096.0f));
            pad.brake = u16(std::lround(std::clamp(l.brake, 0.0f, 1.0f) * 4096.0f));
        }
        sim::rules::post_mail(pad, mail_, watched_ ? 1 : 0, true);
        const auto pedal = [](bool analog, u16 v) { return analog ? float(v) / 4096.0f : v ? 1.0f : 0.0f; };
        if (handing_over()) throttle_held_ = pedal(pad.flags & 2, pad.throttle) > 0.5f;
        if (!auto_drive) {
            // The program's own frame, read by the input phase as it is; the fields beside it are the stand-in simulation's.
            pad.to_bytes(player_frame_.bytes.data());
            race::CarInput& me = inputs_[0];
            me = {};
            me.pad = &player_frame_;
            me.steer = pad.flags & 1 ? -float(pad.steer) / 4096.0f : pad.steer > 0 ? -1.0f : pad.steer < 0 ? 1.0f : 0.0f;
            me.reverse = pad.back != 0 && pedal(pad.flags & 8, pad.back) >= pedal(pad.flags & 2, pad.throttle);
            me.throttle = std::max(pedal(pad.flags & 2, pad.throttle), pedal(pad.flags & 8, pad.back)), me.brake = pedal(pad.flags & 4, pad.brake);
            me.handbrake = pad.third != 0, me.shift_up = pad.shift > 0, me.shift_down = pad.shift < 0;
        }
        if (!demo_run_) {
            if (recording_) {
                replay::PadRecord& r = records_.emplace_back();
                pad.to_bytes(r.bytes.data());
            }
            demo_commands({pad.buttons[0], pad.buttons[1], pad.buttons[2], pad.buttons[3], pad.buttons[4], pad.buttons[5]});
        }
        if (lesson_pads_ && !flow_.player_finished()) {
            auto_drive = false;
            inputs_[0] = {};
            if (lesson_at_ < lesson_pads_->pads.size()) {
                inputs_[0] = sim::ai::pad_input(replay::PadRecord{lesson_pads_->pads[lesson_at_].bytes});
                inputs_[0].pad = &lesson_pads_->pads[lesson_at_];
            }
            ++lesson_at_;
        }
        // Prologue's license test ended: its driver drives on or stops the car, the other cars' drive on (license_prologue.h).
        if (gt3_road_ && is_license(setup_.sequence) && flow_.player_finished() && !run_ended_) {
            run_ended_ = true;
            const bool others = world_->car_count() > 1;
            const race::LicenseRules& r = judge_.rules();
            run_driven_ = world_->finish_car(0, license_failed_ ? race::prologue::fail_mode(r, others, judge_.fail()) : race::prologue::end_mode(r, others), true);
            for (size_t i = 1; i < world_->car_count(); ++i) world_->finish_car(i, 3, false);
        }
        if (finish_view() && !run_driven_) inputs_[0] = {}, inputs_[0].brake = 1, auto_drive = false;
        // A demonstration: car 0 by its recording, step by step from the race's first.
        const bool demo = demo_run_.has_value();
        if (demo) {
            auto_drive = false;
            demo_commands(demo_run_->mail(demo_step_));
            if (!demo_bspec_) inputs_[0] = demo_run_->input(demo_step_);
            ++demo_step_;
        }
        const bool opening = opening_tv();
        if (net_) net_->before_step(net_step_clock_ = net_clock());
        world_->step(inputs_, hold, demo ? demo_bspec_ : (auto_drive || watched_ || live_demo_ || setup_.auto_drive), u32(std::max(0, flow_.hold_left() - 1)));
        if (recording_ && !demo && world_->pit_took_default(0) && records_.back().bytes[0x10] == 0)
            for (size_t k = 0; k < 4; ++k) records_.back().bytes[0x10 + k] = k ? 0xFE : 1; // (0x35BF08 posts it in the step's mail)
        // GT4R_DEMO_LOG=<n>: a demonstration's car every n steps (the record's x, y: the course's x, -z), to compare with a
        // run of the program's own step (gt4r_diff demo).
        if (demo)
            if (const char* every = SDL_getenv("GT4R_DEMO_LOG"); every && std::atoi(every) > 0 && (demo_step_ - 1) % size_t(std::atoi(every)) == 0) {
                const race::CarState& c = world_->cars()[0];
                LOG_INFO("Drive: demo step %zu: %.2f km/h at (%.3f, %.3f) v %.2f%s", demo_step_ - 1, double(c.speed) * 3.6, double(c.position.x), double(-c.position.z),
                         double(c.course_v), (std::string(hold ? " held" : "") + " fuel " + std::to_string(world_->fuel(0)) + " car1 v " + std::to_string(world_->car_count() > 1 ? world_->cars()[1].course_v : 0.0f)).c_str());
            }
        // GT4R_RUN_LOG=<n>: every car's distance, speed and place every n steps of a run (to compare with the original's states).
        if (const char* every = SDL_getenv("GT4R_RUN_LOG"); every && std::atoi(every) > 0 && ++run_steps_ % size_t(std::atoi(every)) == 0)
            for (size_t i = 0; i < world_->car_count(); ++i) {
                const race::CarState& c = world_->cars()[i];
                LOG_INFO("Drive: run step %zu car %zu: d %.3f at %.4f km/h (%.3f, %.3f) gear %d lap %d", run_steps_, i, double(c.course_v), double(c.speed) * 3.6, double(c.position.x), double(-c.position.z), c.gear,
                         flow_.car(i).counter);
            }
        // (A rolling start's clock stands until the first car takes the line: RaceFlow.)
        // A free run's hand-over, 3 s from the set-up (DynamicsConductorFreeRun::vf14).
        if (!hold && world_->count_rolling(0)) world_->release_start(0), flow_.signal_start(), hand_over_step_ = shown_steps_;
        const race::RaceFlow::Events ev = flow_.step(world_->cars());
        // (`pit=1`: the command taken once the race lets the car ask, after its first crossing)
        if (pit_pending_ && !hold) world_->pit_command(0, true), pit_pending_ = !world_->pit_requested(0);
        if (net_) step_online(ev);
        // A car held in its rolling start let go as its start is counted (vf20 0x347928, the license's 0x3F64D0).
        for (const size_t i : ev.started) world_->release_start(i);
        for (size_t i = 0; i < flow_.car_count(); ++i) world_->set_crossings(i, flow_.car(i).counter), world_->set_back_crossings(i, flow_.car(i).back), world_->set_rank(i, flow_.place(i));
        if (!ev.finished.empty()) board_.finished(flow_, ev.finished);
        for (const size_t i : ev.finished)
            if (i != 0 || !is_license(setup_.sequence) || gt3_road_) world_->finish_car(i, i == 0 && is_license(setup_.sequence)); // (a test's player's: end_test)
        // Each car's distance from the line (crossings x lap + along) each step from the start: the gaps.
        if (flow_.steps_since_start() >= 0) {
            const std::span<const race::CarState> now = world_->cars();
            run_dist_.resize(now.size());
            for (size_t i = 0; i < now.size(); ++i) run_dist_[i].push_back(float(flow_.car(i).counter) * world_->lap_length() + now[i].course_v);
        }
        if (const float run = std::fabs(world_->cars()[0].speed) * kStep; !hold) distance_ += run, bspec_distance_ += watched_ ? run : 0;
        {
            // The G meter's value: the program's (the car's lateral acceleration followed, over -9.81: + the push felt to
            // the right, the point to the right); off its rules the sideways acceleration measured here, smoothed over a
            // few steps, the same way round.
            const race::CarState& c = world_->cars()[0];
            const float ax = (c.velocity.x - last_v_.x) / kStep, ay = (c.velocity.y - last_v_.y) / kStep, az = (c.velocity.z - last_v_.z) / kStep;
            const float g = -(ax * c.right.x + ay * c.right.y + az * c.right.z) / 9.81f;
            lateral_g_ += (std::clamp(g, -4.0f, 4.0f) - lateral_g_) * 0.2f;
            if (float program = 0; world_->meter_g(0, program)) lateral_g_ = program;
            last_v_ = c.velocity;
        }
        if (audio::RaceSound* sound = world_->sound()) {
            if (hold) sound->count(flow_.hold_left());
            // A rolling start: the racing music with the run's beginning (begin_run), the start's sound when the player's
            // car takes the line; a moving one its music and the sound then.
            const bool runs_up = flow_.setup().start == race::StartType::Rolling || flow_.setup().start == race::StartType::Moving;
            if (ev.start && runs_up && flow_.setup().start == race::StartType::Rolling) sound->start_signal();
            else if (ev.start) sound->start(); // (a standing start: the last held step is let go, so not counted above)
            if (ev.player_finished && !is_license(setup_.sequence)) sound->finish();
        }
        if (ev.start && demonstrating()) free_run_start();
        if (ev.clock_started) LOG_INFO("Drive: the rolling start's clock starts (the first car takes the line); the player %.1f m from it", double(to_line_raw()));
        if (opening_was_ && !opening_tv()) LOG_INFO("Drive: the opening shots end %.1f m from the line, %.2f s on the clock", double(to_line_raw()), double(flow_.time_ms()) / 1000);
        opening_was_ = opening_tv();
        if (ev.start && flow_.setup().start == race::StartType::Rolling)
            LOG_INFO("Drive: the player's car takes the line at %.1f km/h, %.2f s on the clock", double(world_->cars()[0].speed * 3.6f), double(flow_.time_ms()) / 1000);
        if (is_license(setup_.sequence) || setup_.sequence == "mission") judge_license();
        if (is_license(setup_.sequence)) judge_goal();
        end_test();
        if (ev.player_finished && setup_.machine_test != 0) end_machine_test();
        // A test failed by its rules: the camera circling the car from the fail on (CameraSys::CameraFinishType1, 0x37CCA8: half a
        // degree a step).
        if (license_fail_view()) fail_orbit_deg_ = std::fmod(fail_orbit_deg_ + 0.5f, 360.0f);
        if (!flow_.player_finished()) graded_place_ = flow_.place(0);
        step_wrong_way(auto_drive);
        if (demo_run_ && flow_.player_finished() && !demo_logged_) {
            demo_logged_ = true;
            LOG_INFO("Drive: the demonstration %s ended at step %zu: %s %lld ms (recorded %d ms)", demo_run_->label.c_str(), demo_step_ - 1, license_failed_ ? "failed" : "timed",
                     (long long)flow_.run_ms(0), demo_run_->recorded_ms());
        }
        if (demo_run_ && ev.lap_done(0)) LOG_INFO("Drive: the demonstration %s: lap %d in %lld ms, at step %zu", demo_run_->label.c_str(), flow_.car(0).laps_done, (long long)flow_.car(0).last_lap_ms, demo_step_ - 1);
        step_lap_gaps(flow_);
        // The lap's line is the display's car's (RaceDisplayGeneralTimeEvent with the display's target, +0x2E).
        if (ev.lap_done(display_car())) event_steps_ = 0, event_lap_ = flow_.car(display_car()).laps_done, split_steps_ = -1, license_line_ms_ = -1;
        step_splits(flow_, world_->cars());
        step_time_trial_delta(ev);
        step_pace_lists();
        if (const int mark = world_->pit_mark(0), stage = world_->pit_stage(0); mark != logged_mark_ || stage != logged_stage_) {
            LOG_INFO("Drive: the player's pit mark %d, pit stage %d at %.1f m, %.2f s", mark, stage, double(world_->cars()[0].course_v), double(flow_.time_ms()) / 1000);
            logged_mark_ = mark, logged_stage_ = stage;
        }
        if (finish_view()) finish_camera_.angle += 0.5f;
        beeps_ += ev.beep;
        start_camera_.step();
        if (const float d = start_camera_.dissolve(); d > 0) begin_dissolve(int(std::lround(d * 60)));
        const bool shown = demonstrating(); // (a recorded demonstration or the time trial's and free run's)
        if (mount_ != kTvView && !opening && !shown) step_dissolve(); // (else step_tv's)
        if (shown) step_view(world_->cars());
        const size_t f = focus();
        camera_.step(world_->cars()[f], kStep);
        step_gear(world_->cars()[f]);
        if (shown && diving()) step_dive(world_->cars());
        else if (mount_ == kTvView || opening || shown) step_tv(world_->cars()[f], f);
        if (event_steps_ >= 0) ++event_steps_;
        if (split_steps_ >= 0) ++split_steps_;
        if (lead_gap_steps_ >= 0) ++lead_gap_steps_;
        if (gap_line_steps_ >= 0) ++gap_line_steps_;
        if (name_steps_ >= 0) ++name_steps_;
        step_ghost(ev, hold);
        ++ran_steps_;
        note_shown_step();
        // A race that is not recorded (another player's cars from his machine) keeps its states for its replay, its first
        // ten minutes.
        if (!world_->recordable() && history_.size() < kStatesKept) {
            history_.push_back(std::vector<race::CarState>(world_->cars().begin(), world_->cars().end()));
            std::vector<u8> stages(world_->car_count());
            for (size_t i = 0; i < stages.size(); ++i) stages[i] = u8(world_->pit_stage(i));
            pit_history_.push_back(std::move(stages));
        }
        if (!page_demo_) hear(world_->cars(), true);
    }

    // An online race: the race's clock, its state after a step to the others, their cars' laps here.
    void attach_online(net::NetRace* net) {
        net_ = net;
        world_->note_service(net_ != nullptr);
        if (net_) net_->set_tire_change(world_->prediction_tire_change()); // (the others' pit stops on their predictions)
        if (net_ && world_->session()) net_->attach(*world_->session());
    }
    s64 net_clock() const { return net::NetRace::race_clock(flow_.hold_left(), flow_.clock()); }
    void step_online(const race::RaceFlow::Events& ev) {
        std::vector<double> along(flow_.car_count());
        const std::span<const race::CarState> cars = world_->cars();
        for (size_t i = 0; i < along.size() && i < cars.size(); ++i) {
            const bool behind = flow_.car(i).counter == 0 && cars[i].course_v > world_->lap_length() * 0.5f; // (short of the line on the grid)
            along[i] = double(flow_.car(i).counter) * world_->lap_length() + cars[i].course_v - (behind ? world_->lap_length() : 0.0f);
        }
        net_->set_progress(along, world_->lap_length());
        if (const net::NetField* f = net_->field())
            for (size_t i = 1; i < f->size(); ++i) world_->set_car_alpha(i, f->ghost(i) ? 0.5f : 1.0f);
        // What our car's pit stop did outside its state, by the race's clock (before the step: its start's; after it: its end's).
        for (const RaceWorld::ServiceNote& n : world_->take_service())
            net_->service({s32(n.after ? net_clock() : net_step_clock_), n.kind, n.value});
        net_->after_step(net_clock(), inputs_[0], flow_.car(0).laps_done);
        for (const size_t i : ev.finished) {
            if (i == 0) net_->finished(flow_.car(0).finish_units, flow_.car(0).best_lap_ms >= 0 ? flow_.car(0).best_lap_ms * 3 : -1);
            else net_->observed_finish(i, flow_.car(i).seen_units);
        }
        for (const net::NetRace::Finish& f : net_->take_finishes()) flow_.claim_finish(f.car, f.units, f.best >= 0 ? f.best / 3 : -1);
    }

    // The gear's flash (0x3A6D60): lit as a new gear is taken with the clutch locked, off in 0.15 s.
    void step_gear(const race::CarState& c) {
        if (c.clutch_closed && c.gear != gear_shown_) gear_shown_ = c.gear, gear_flash_ = 1;
        else gear_flash_ = std::max(0.0f, gear_flash_ - kStep / 0.15f);
    }

    // Each car's laps: the race clock when the first car completed each lap (a car's crossing, F +0x614), and the player's
    // gap to it at his own (the lap line's gap: ✔ the original's chase race, "+0'14.284" at lap 1 and the winner's
    // "+0'25.374" at the finish; 0x359238's TimeDiffEvent to the first car through the line; ❓ its rule that a car's place be at
    // most its count through, not kept), and the leader's lead (lead_gap).
    void step_lap_gaps(const race::RaceFlow& flow) {
        laps_seen_.resize(world_->car_count(), 0);
        for (size_t i = 0; i < laps_seen_.size(); ++i) {
            const race::RaceFlow::CarRecord& r = flow.car(i);
            if (r.laps_done <= laps_seen_[i]) continue;
            laps_seen_[i] = r.laps_done;
            const auto [it, first] = lap_first_.try_emplace(r.laps_done, std::pair<s64, size_t>{r.line_ms, i});
            const int through = lap_through_[r.laps_done]++;
            if (i == display_car()) {
                event_gap_ms_ = first ? 0 : r.line_ms - it->second.first, event_gap_car_ = first ? -1 : int(it->second.second), lead_gap_steps_ = -1;
                // (a mission keeps no lap times, so its line has no time: the gap alone, as at its split points)
                if (flow.setup().mission) gap_line_steps_ = 0, split_steps_ = -1;
            } else if (!gt3_road_) lead_gap(flow, i, through, it->second.second, it->second.first - r.line_ms);
            // (the license test's, the time trial's and the free run's: to the race's best-lap recorder's time, race +0x968, none
            // while it has none: 0x35E740 from DynamicsConductorFreeRun::vf21 and the license's end 0x3F8AB0)
            if (const std::string& q = setup_.sequence; i == display_car() && (q == "time_trial" || q == "freerun" || is_license(q))) {
                event_gap_ms_ = 0, event_gap_car_ = -1, event_to_best_ = false;
                const s64 ms = is_license(q) ? flow.run_ms(0) : r.last_lap_ms;
                if (i == 0 && ghost_best_ && ghost_best_->ms > 0 && ms > 0) event_to_best_ = true, event_gap_ms_ = ms - ghost_best_->ms;
            } else if (i == display_car()) {
                event_to_best_ = false;
            }
        }
    }

    // The leader's gap (0x359238, each line's crossings in their order: the lap line and the split points): when the second car
    // through a line is in second place, the first car through it is shown that car's gap to it, its lead (TimeDiffEvent with
    // the first car's time less the second's, under 0: blue), as that car crosses. None in the sequences timed against the best lap.
    void lead_gap(const race::RaceFlow& flow, size_t car, int through, size_t first_car, s64 gap_ms) {
        if (through != 1 || first_car != display_car() || flow.place(car) != 2) return;
        if (const std::string& q = setup_.sequence; q == "time_trial" || q == "freerun" || is_license(q)) return;
        lead_gap_ms_ = gap_ms, lead_gap_car_ = int(car), lead_gap_steps_ = 0;
    }

    // The section times: each car through the course's split points (the road's first checkpoint list,
    // race/sections.h) on its laps from the start; the display's car's time and its gap to the first car there
    // (0x359238, as at the lap line) and the leader's lead (lead_gap). The license test's, the
    // time trial's and the free run's (DynamicsConductorLicense vf19 / vf21, DynamicsConductorFreeRun vf19 -> 0x35E6B0): the gap
    // to the race's best-lap recorder's time at that split (race +0x928 + 4 x the split), none while it has none, so never to
    // another car (a test's pace car included) and none on a first run.
    // (A replay's from its own count over the recorded states: replay_flow.)
    void step_splits(const race::RaceFlow& flow, std::span<const race::CarState> cars) {
        if (splits_.empty() || flow.steps_since_start() < 0) return;
        // A mission keeps no section times but its conductor posts the gaps at the split points (0x359238): the gap alone.
        const bool mission = flow.setup().mission;
        if (const int kind = flow.setup().test_kind; !mission && kind != 0 && kind != 6 && world_->car_count() > 1) return; // (0x3F63A0: no section times in a test with other cars)
        // (a test's section times only while its laps x sectors are at most 16, 0x3F6320; SCPS-17001 v1.05's at most 4, 0x3EF010)
        if (!mission && flow.setup().test_kind != 0 && std::max(1, flow.setup().laps) * (int(splits_.size()) + 1) > (release_ == sim::Release::Japan ? 4 : 16)) return;
        split_prev_.resize(cars.size(), -1);
        for (size_t i = 0; i < cars.size(); ++i) {
            const float v = cars[i].course_v, before = split_prev_[i];
            split_prev_[i] = v;
            const int counter = flow.car(i).counter;
            if (before < 0 || counter < 1 || !(v > before) || flow.car(i).finished) continue;
            for (size_t k = 0; k < splits_.size(); ++k) {
                if (!(before < splits_[k] && splits_[k] <= v)) continue;
                const s64 t = flow.time_ms();
                auto [it, first] = split_first_.try_emplace({counter, int(k)}, std::pair<s64, size_t>{t, i});
                const int through = split_through_[{counter, int(k)}]++;
                if (i != display_car()) lead_gap(flow, i, through, it->second.second, it->second.first - t);
                if (i == 0 && ghost_lap_open_ && !replaying_) {
                    if (ghost_sections_.size() <= k) ghost_sections_.resize(k + 1, -1);
                    ghost_sections_[k] = flow.lap_ms(0);
                }
                if (i == 0 && is_time_trial_mode() && !replaying_ && k < sector_cur_ms_.size()) {
                    const s64 split_ms = flow.lap_ms(0);
                    if (k == 0) {
                        sector_cur_ms_.assign(splits_.size() + 1, -1);
                        sector_state_.assign(splits_.size() + 1, 0);
                        sector_prev_split_ms_ = 0;
                    }
                    const s64 sec_ms = split_ms - sector_prev_split_ms_;
                    sector_prev_split_ms_ = split_ms;
                    if (sec_ms > 0) {
                        sector_cur_ms_[k] = sec_ms;
                        if (sector_best_ms_[k] < 0 || sec_ms < sector_best_ms_[k]) {
                            sector_best_ms_[k] = sec_ms;
                            sector_state_[k] = 1; // purple: session best
                        } else if (k < sector_ref_ms_.size() && sector_ref_ms_[k] > 0 && sec_ms <= sector_ref_ms_[k]) {
                            sector_state_[k] = 2; // green: ahead of reference
                        } else {
                            sector_state_[k] = 3; // amber: slower
                        }
                    }
                }
                if (i == display_car()) {
                    split_index_ = int(k), split_ms_ = flow.lap_ms(i), split_steps_ = 0, lead_gap_steps_ = -1, split_timed_ = !mission;
                    split_gap_ms_ = first ? 0 : t - it->second.first, split_gap_car_ = first ? -1 : int(it->second.second);
                    split_to_best_ = false;
                    if (const std::string& q = setup_.sequence; q == "time_trial" || q == "freerun" || is_license(q)) {
                        split_gap_ms_ = 0, split_gap_car_ = -1;
                        if (i == 0 && ghost_best_ && k < ghost_best_->sections.size() && ghost_best_->sections[k] >= 0)
                            split_to_best_ = true, split_gap_ms_ = split_ms_ - ghost_best_->sections[k];
                    }
                }
            }
        }
    }

    // The step's smoke and sound, heard from the camera (or VR tracked head in stereo).
    void hear(std::span<const race::CarState> cars, bool live) {
        const race::ViewPose flat_pose = current_pose(cars, false);
        const race::ViewPose& pose = (vr_stereo_active_ && vr_head_pose_) ? *vr_head_pose_ : flat_pose;
        const auto& m = pose.view.m;
        audio::SoundListener l;
        l.position = {pose.eye.x, pose.eye.y, pose.eye.z};
        l.right = {m[0], m[4], m[8]}, l.up = {m[1], m[5], m[9]}, l.forward = {-m[2], -m[6], -m[10]};
        const size_t heard = focus(); // the car the camera follows: a replay's, B-spec's chosen car, else the player's
        l.velocity = cars[heard].velocity;
        const bool own = !start_camera_.active() && !replaying_ && mount_ != kTvView;
        l.kind = flat_pose.heard_in_car ? audio::SoundListener::Kind::InCar : own && race::DriveCamera::chase(mount_) ? audio::SoundListener::Kind::Chase
                                                                                                                      : audio::SoundListener::Kind::Other;
        if (vr_stereo_active_ && vr_head_pose_ && l.kind == audio::SoundListener::Kind::InCar) {
            const race::Vec3& cf = cars[heard].forward;
            const race::Vec3& cr = cars[heard].right;
            l.look = std::atan2(l.forward.x * cr.x + l.forward.y * cr.y + l.forward.z * cr.z,
                                l.forward.x * cf.x + l.forward.y * cf.y + l.forward.z * cf.z);
        }
        if (app_ && app_->sound() && (!audio_opts_synced_ || audio_opts_stereo_ != vr_stereo_active_)) {
            gt3r::VoiceMixer& mixer = app_->audio().voices();
            const std::string dsp = app_->config().get("audio", "engine_dsp").value_or("on");
            mixer.set_engine_dsp(dsp != "off" && dsp != "0" && dsp != "false");
            const std::optional<std::string> hrtf_cfg = app_->config().get("audio", "hrtf");
            const bool hrtf_on = hrtf_cfg ? (*hrtf_cfg != "off" && *hrtf_cfg != "0" && *hrtf_cfg != "false") : vr_stereo_active_;
            mixer.set_hrtf(hrtf_on);
            audio_opts_synced_ = true;
            audio_opts_stereo_ = vr_stereo_active_;
        }
        const sim::Session* rerun = replaying_ && rerun_ ? world_->session() : nullptr; // (the race run again: its hits, wheels, torques)
        world_->present(cars, &l, int(heard), live, rerun ? rerun : replaying_ && behind_ ? &behind_->session() : nullptr);
    }
    void pause_sound(bool paused) {
        if (!paused) audio_opts_synced_ = false; // re-sync audio DSP/HRTF options once on resume from Pause/Settings
        if (audio::RaceSound* sound = world_->sound()) sound->pause(paused);
        if (audio::Narration* n = narration(); n && narrating_) paused ? n->pause() : n->resume();
    }

    // The run is over (the results page left): the replay plays at once when the player drove a
    // lap or more.
    // `replay`: the sequence plays it (the single race and Gran Turismo mode's events, after a driven run).
    void end_run(bool replay = true) {
        over_ = true;
        if (replay && !watched_ && flow_.car(0).counter >= 2) start_replay();
    }

    // ---- The best lap's ghost (the time trial's and free run's RaceFreeRun, the license test's RaceLicense: RaceSolitaire's
    // recorders). The option automatic_ghost (MOption +0x10CC, 1 in a new game) on: the race's recorder keeps each lap the
    // player drives from its crossing of the line, its moment (the recorder's header: 0x35AB08) and the controller's record
    // every step (0x346138); a lap faster than the ghost's becomes the ghost (RaceFreeRun::vf67 0x3BA0E8: the recorder copied
    // to the best one, the car's equipment to the ghost's entry 0x3EA768), and from the next crossing the ghost's entry is put
    // at the lap's moment (0x35ABA8) and driven by the lap's records (0x3C08C0: entry 1, its recorder's playback 0x345D70)
    // beside the player's car, drawn see-through, no sound, out of the collisions (F + 0x441). ✔ 25-sound-cars: the time
    // trial's ghost after a first lap, its blue mark on the map, Position 2 while it leads and 1 once its lap is over (1'15).
    // The sequence keeps it for its next runs (0x3C0B30 keeps the run's best lap, 0x3C08C0 gives it to the next run's race:
    // the race information's +0x98, +0x94). A license test's run is its lap, from its start to its end; a graded run faster
    // than the ghost's becomes the ghost of the next run (report_result: ghost_run_graded). Up (BUTTON_GHOST) shows or hides it.
    // A training test (tests 5, 10 and 15 behind a pace car: RaceTraining, a RaceSinglePlayer) has none: its class keeps
    // RaceBase's empty virtuals 64 and 67 (no ghost loaded, no best lap kept), and its sequence (0x114E38) calls neither
    // 0x3C0B30 nor 0x3C08C0 (✔ 41-training-ghost: no ghost on a retry). A section test's moving start drives the car for the player until it takes the section's start
    // (handing_over): its lap, and its ghost's, begin as the car is handed over.
    // Here the ghost's entry is a car of its own on a session of its own (sim::Session::solo: the player's car as the lap's
    // crossing left it, alone on the course), stepped with the lap's records; ❓ a lap the computer drove (B-spec, a scripted
    // run) is not kept: its record is the driver's decision, not a controller's frame. ❓ The look (see-through at a half) is
    // judged. Not in Prologue (its own program, not read).
    struct GhostLap {
        std::shared_ptr<const sim::Session> seed; // the car at the lap's crossing, alone (the recorder's moment)
        std::vector<race::PadRecord> frames;      // the controller's record each step after it
        s64 ms = -1;                              // the lap's time
        std::vector<s64> sections;                // its time at each split point (-1 not passed): the recorder's +0x928 ..
        replay::RecorderState moment{};           // the recorder header's clock fields (units, remainder, share)
        // What the race gave the car each step besides its frame (its driver's line, the pit flow's flags): the ghost's car,
        // alone, is given the same (the original's ghost entry has a driver of its own). Empty for a lap from a file.
        std::vector<sim::Session::Given> given;
        // The record after which the race let the car go from its start's pace (-1: never held in the lap). A license test's
        // lap begins as its hold ends, with the car still held on its moving start until it takes the line (RaceFlow::start_car,
        // RaceWorld::release_start); its copy is let go after the same record.
        s64 release_at = -1;
        // The input the car took at each record while it was held (its driver's, not its controller's): its copy takes the same.
        std::vector<race::CarInput> held;
    };
    // A lap's car run again: the lap's moment's copy of it, and for a lap that kept no record of what the race gave the car (a
    // file's) a driver of its own that plans as the player's does (its line, for the active steering), as the original's ghost
    // entry has. (The planner goes before the car it plans for.)
    struct LapRun {
        std::unique_ptr<sim::Session> car;
        std::unique_ptr<sim::ai::Field> planner;
        explicit operator bool() const { return car != nullptr; }
    };
    LapRun lap_run(const GhostLap& lap) const {
        LapRun r;
        if (!lap.seed || !(r.car = lap.seed->solo(0)) || !lap.given.empty() || !disc_) return r;
        try {
            const std::vector<size_t> one{0};
            const db::ModCourseDef* mod_course = app_ && app_->db() ? app_->db()->mod_course(setup_.course) : nullptr;
            const course::AiData* fallback_ai = world_ && world_->course().ai_data() ? &*world_->course().ai_data() : nullptr;
            gt3r::Vfs* vfs = app_ ? app_->vfs() : nullptr;
            r.planner = sim::ai::Field::open(*disc_, vfs, setup_.course, *r.car, one, sim::ai::Pace{}, mod_course, fallback_ai);
            r.planner->set_shadow(0);
        } catch (const std::exception& e) {
            LOG_WARN("Drive: the lap's car runs without a driver of its own: %s", e.what());
        }
        return r;
    }
    // A lap's step `k` on `run`: what the race gave the car then (or its own driver's plan), its controller's record.
    static void step_lap(LapRun& run, const GhostLap& lap, size_t k) {
        if (k < lap.given.size()) run.car->give(0, lap.given[k]);
        const race::PadRecord& f = lap.frames[k];
        race::CarInput in = k < lap.held.size() ? lap.held[k] : sim::ai::pad_input(replay::PadRecord{f.bytes});
        in.pad = &f;
        if (run.planner) run.planner->step(*run.car, std::span<race::CarInput>(&in, 1), -1, 0);
        else run.car->step_once(std::span<const race::CarInput>(&in, 1));
        if (s64(k) == lap.release_at && run.car->cars()[0].rolling && (!run.planner || run.planner->release_rolling(0))) run.car->release_start(0);
    }
    static constexpr float kGhostAlpha = 0.5f;
    void set_ghost_option(bool on) { ghost_option_ = on; }
    void toggle_ghost() { ghost_shown_ = !ghost_shown_; }
    bool ghost_available() const { return ghost_best_ != nullptr; }
    const GhostLap* ghost_best() const { return ghost_best_.get(); }
    // The ghost while its lap runs: its car's state and its crossings (for the race display's Position and map).
    const race::CarState* ghost_car() const { return ghost_run_ && ghost_shown_ ? &ghost_run_.car->cars()[0] : nullptr; }
    // The race display's Position with the ghost counted (25-sound-cars: 2 while the running ghost leads).
    int place_with_ghost(int place) const {
        if (!ghost_run_ || !ghost_on_) return place;
        const race::CarState& me = world_->cars()[0];
        const race::CarState& g = ghost_run_.car->cars()[0];
        const float len = world_->lap_length();
        const double mine = double(flow_.car(0).counter) * len + me.course_v, its = double(ghost_counter_at_start_) * len + double(g.course_v) + (g.course_v + 1.0f < ghost_v0_ ? len : 0.0f);
        return its > mine ? place + 1 : place;
    }
    void begin_ghost(bool watched_or_demo) {
        const std::string& q = setup_.sequence;
        const bool license = q == "license" && setup_.conductor != race::Conductor::Training;
        ghost_on_ = ghost_option_ && !watched_or_demo && !gt3_road_ && world_->session() && (q == "time_trial" || q == "freerun" || license);
        ghost_frames_.clear(), ghost_given_.clear(), ghost_flags_ = 0, ghost_sections_.clear(), ghost_seed_.reset(), ghost_lap_open_ = false, ghost_run_done_ = false, ghost_pads_ = true;
        ghost_held_ = false, ghost_release_at_ = -1, ghost_held_inputs_.clear();
        ghost_run_ = {}, ghost_at_ = 0;
        ghost_counter_ = flow_.car(0).counter;
        world_->set_ghost(std::nullopt, kGhostAlpha);
    }
    // The recorder's moment at a crossing: the race clock's units since the line, the units its milliseconds leave, the share
    // of the step after the line (the recorder's header +0x02, +0x03, +0x0C).
    replay::RecorderState crossing_moment() const {
        replay::RecorderState m{};
        const race::RaceFlow::CarRecord& c = flow_.car(0);
        const s64 units = std::clamp<s64>(flow_.clock() - c.base_ms * 3, 0, race::kClockPerStep);
        m.units = u8(units), m.remainder = u8(units % 3);
        const float share = float(units) / float(race::kClockPerStep);
        std::memcpy(&m.share, &share, 4);
        return m;
    }
    void keep_ghost(s64 ms) {
        if (!ghost_seed_ || !ghost_pads_ || ghost_frames_.empty() || ms <= 0 || (ghost_best_ && ms >= ghost_best_->ms)) return;
        auto lap = std::make_shared<GhostLap>();
        lap->seed = std::move(ghost_seed_), lap->frames = std::move(ghost_frames_), lap->ms = ms, lap->moment = ghost_moment_;
        lap->sections = ghost_sections_, lap->given = std::move(ghost_given_), lap->release_at = ghost_release_at_, lap->held = std::move(ghost_held_inputs_);
        ghost_best_ = std::move(lap);
        ghost_frames_.clear();
        note_best(ms);
        save_auto_ghost();
        const race::CarState& c = world_->cars()[0];
        LOG_INFO("Drive: the ghost: a lap of %lld ms, %zu records, over at (%.3f, %.3f, %.3f), %.2f km/h", (long long)ms, ghost_best_->frames.size(), double(c.position.x),
                 double(c.position.y), double(c.position.z), double(c.speed) * 3.6);
    }
    // After a step: the lap's record kept (the input the player's car took this step), a crossing's lap kept or begun, the
    // ghost's car stepped by its lap's records.
    void step_ghost(const race::RaceFlow::Events& ev, bool hold) {
        if (!ghost_on_) return;
        const race::RaceFlow::CarRecord& c = flow_.car(0);
        const bool license = is_license(setup_.sequence);
        if (ghost_lap_open_) {
            if (inputs_.empty() || !inputs_[0].pad || inputs_[0].computer) ghost_pads_ = false;
            else {
                ghost_frames_.push_back(*inputs_[0].pad);
                sim::Session::Given g = world_->session()->given(0); // (the line its driver planned in this step)
                g.pit_flags = ghost_flags_;                            // (the flags the step read)
                ghost_given_.push_back(g);
                // Held to its start's pace through this step: the input its driver gave it; let go after it (its crossing
                // counted: RaceWorld::release_start).
                if (ghost_release_at_ < 0 && ghost_held_) {
                    race::CarInput in = world_->taken(0) ? *world_->taken(0) : race::CarInput{};
                    in.pad = nullptr;
                    ghost_held_inputs_.push_back(in);
                    if (!world_->rolling(0)) ghost_release_at_ = s64(ghost_frames_.size()) - 1;
                }
            }
        }
        ghost_flags_ = world_->session()->given(0).pit_flags; // (the pit flow's, after the step: the next step's)
        bool start = false;
        if (license) {
            // (not while the race drives the car for the player: no controller's frame to keep)
            start = !hold && !handing_over() && !ghost_lap_open_ && !ghost_run_done_;
        } else if (c.counter != ghost_counter_) {
            // A crossing of the line: the lap just completed kept when it is the best so far; a new lap begins.
            if (c.counter > ghost_counter_ && ghost_lap_open_ && ev.lap_done(0) && c.last_lap_ms > 0) keep_ghost(c.last_lap_ms);
            start = c.counter > ghost_counter_;
            ghost_counter_ = c.counter;
        }
        if (license && ghost_lap_open_ && (ev.player_finished || flow_.player_finished())) {
            ghost_lap_open_ = false, ghost_run_done_ = true;
        }
        if (start) {
            // The recorder's moment (0x35AB08): the player's car alone as it stands now; the lap's records from the next step.
            ghost_given_.clear();
            ghost_seed_ = world_->session()->solo(0), ghost_frames_.clear(), ghost_sections_.clear(), ghost_lap_open_ = ghost_seed_ != nullptr, ghost_pads_ = true;
            ghost_moment_ = crossing_moment();
            ghost_held_ = world_->rolling(0), ghost_release_at_ = -1, ghost_held_inputs_.clear();
            // The ghost's entry put at the best lap's moment, its playback from the start (0x3C08C0, 0x35ABA8).
            ghost_run_ = ghost_best_ ? lap_run(*ghost_best_) : LapRun{}, ghost_at_ = 0;
            ghost_counter_at_start_ = c.counter, ghost_v0_ = world_->cars()[0].course_v;
            if (ghost_run_) LOG_INFO("Drive: the ghost's lap of %lld ms starts", (long long)ghost_best_->ms);
        } else if (ghost_run_ && !hold) {
            if (ghost_at_ < ghost_best_->frames.size()) {
                step_lap(ghost_run_, *ghost_best_, ghost_at_++);
            } else {
                const race::CarState& g = ghost_run_.car->cars()[0];
                LOG_INFO("Drive: the ghost's lap over at (%.3f, %.3f, %.3f), %.2f km/h", double(g.position.x), double(g.position.y), double(g.position.z), double(g.speed) * 3.6);
                ghost_run_ = {}; // (its lap over: gone until the next crossing)
            }
        }
        float ghost_alpha = kGhostAlpha;
        if (const race::CarState* gc = ghost_car()) {
            bool fade_on = true;
            if (app_) {
#if GT3R_XR
                if (const gt3r::xr::Session* xr = app_->xr()) fade_on = xr->settings().ghost_fade;
                else
#endif
                {
                    const std::string v = app_->config().get("vr", "ghost_fade").value_or("on");
                    fade_on = (v != "off" && v != "0" && v != "false");
                }
            }
            if (fade_on) {
                const race::CarState& me = world_->cars()[0];
                const float dx = me.position.x - gc->position.x, dy = me.position.y - gc->position.y, dz = me.position.z - gc->position.z;
                const float dist = std::sqrt(dx * dx + dy * dy + dz * dz);
                if (dist >= 20.0f) ghost_alpha = 0.45f;
                else if (dist > 6.0f) ghost_alpha = 0.08f + (0.45f - 0.08f) * ((dist - 6.0f) / 14.0f);
                else if (dist > 3.0f) ghost_alpha = 0.08f * ((dist - 3.0f) / 3.0f);
                else ghost_alpha = 0.0f;
            }
            world_->set_ghost(std::optional<race::CarState>(*gc), ghost_alpha);
        } else {
            world_->set_ghost(std::nullopt, kGhostAlpha);
        }
    }

    bool is_time_trial_mode() const { return setup_.sequence == "time_trial" || setup_.sequence == "freerun"; }
    void set_show_mirror(bool on) { show_mirror_ = on; }

    static constexpr float kDeltaStepM = 10.0f;
    size_t delta_bins() const {
        const float len = world_ ? world_->lap_length() : 0.0f;
        return std::max<size_t>(2, size_t(std::ceil(std::max(len, 100.0f) / kDeltaStepM)) + 1);
    }
    void step_time_trial_delta(const race::RaceFlow::Events& ev) {
        if (!is_time_trial_mode() || replaying_ || watched_ || flow_.holding()) return;
        const race::RaceFlow::CarRecord& c = flow_.car(0);
        if (c.counter < 1) return;
        if (cur_delta_table_.size() != delta_bins()) cur_delta_table_.assign(delta_bins(), -1);
        if (c.counter != last_delta_lap_counter_) {
            if (ev.lap_done(0) && c.last_lap_ms > 0) {
                const size_t last_k = splits_.size();
                if (last_k < sector_cur_ms_.size()) {
                    const s64 sec_ms = c.last_lap_ms - sector_prev_split_ms_;
                    if (sec_ms > 0) {
                        sector_cur_ms_[last_k] = sec_ms;
                        if (sector_best_ms_[last_k] < 0 || sec_ms < sector_best_ms_[last_k]) {
                            sector_best_ms_[last_k] = sec_ms;
                            sector_state_[last_k] = 1;
                        } else if (last_k < sector_ref_ms_.size() && sector_ref_ms_[last_k] > 0 && sec_ms <= sector_ref_ms_[last_k]) {
                            sector_state_[last_k] = 2;
                        } else {
                            sector_state_[last_k] = 3;
                        }
                    }
                }
                if (best_delta_table_.empty() || best_ms_ <= 0 || c.last_lap_ms <= best_ms_) {
                    best_delta_table_ = cur_delta_table_;
                    sector_ref_ms_ = sector_cur_ms_;
                }
            }
            cur_delta_table_.assign(delta_bins(), -1);
            sector_prev_split_ms_ = 0;
            last_delta_lap_counter_ = c.counter;
        }
        const float v = std::max(0.0f, world_->cars()[0].course_v);
        const size_t bin = std::min(cur_delta_table_.size() - 1, size_t(v / kDeltaStepM));
        const s64 lms = flow_.lap_ms(0);
        if (lms >= 0 && cur_delta_table_[bin] < 0) cur_delta_table_[bin] = lms;
    }
    std::optional<s64> live_delta_ms() const {
        if (!is_time_trial_mode() || replaying_ || best_delta_table_.size() < 2 || flow_.car(0).counter < 1) return std::nullopt;
        const s64 lms = flow_.lap_ms(0);
        if (lms <= 0) return std::nullopt;
        const float pos = std::max(0.0f, world_->cars()[0].course_v) / kDeltaStepM;
        const int idx = std::clamp(int(std::floor(pos)), 0, int(best_delta_table_.size()) - 1);
        int lo = -1, hi = -1;
        for (int d = 0; d <= 6 && idx - d >= 0; ++d)
            if (best_delta_table_[size_t(idx - d)] >= 0) { lo = idx - d; break; }
        for (int d = 1; d <= 6 && idx + d < int(best_delta_table_.size()); ++d)
            if (best_delta_table_[size_t(idx + d)] >= 0) { hi = idx + d; break; }
        if (lo < 0 && hi < 0) return std::nullopt;
        s64 ref_ms = 0;
        if (lo >= 0 && hi >= 0 && hi > lo) {
            const float t = std::clamp((pos - float(lo)) / float(hi - lo), 0.0f, 1.0f);
            ref_ms = s64(std::llround(double(best_delta_table_[size_t(lo)]) + (double(best_delta_table_[size_t(hi)]) - double(best_delta_table_[size_t(lo)])) * double(t)));
        } else {
            ref_ms = best_delta_table_[size_t(lo >= 0 ? lo : hi)];
        }
        return lms - ref_ms;
    }

    std::filesystem::path ghost_file_path() const {
        if (!app_ || setup_.course.empty() || setup_.car.empty()) return {};
        auto clean = [](const std::string& s) {
            std::string out;
            out.reserve(s.size());
            for (unsigned char c : s) out.push_back((std::isalnum(c) || c == '_' || c == '-') ? char(c) : '_');
            return out;
        };
        return std::filesystem::path(app_->data_dir()) / "ghosts" / (clean(setup_.course) + "__" + clean(setup_.car) + ".gt4g");
    }
    static constexpr u32 kMaxAutoGhostSections = 64u;
    static constexpr u32 kMaxAutoGhostDeltaBins = 20000u;
    static constexpr u32 kMaxAutoGhostFrames = 60u * 60u * 50u; // 180,000 steps (50 min at 60 Hz)

    void save_auto_ghost() const {
        if (!is_time_trial_mode() || !app_ || !ghost_best_ || !ghost_best_->seed) return;
        if (ghost_best_->frames.empty() || ghost_best_->frames.size() > kMaxAutoGhostFrames) {
            LOG_WARN("Drive: skipping auto-save ghost (%zu frames exceeds limit %u)", ghost_best_->frames.size(), kMaxAutoGhostFrames);
            return;
        }
        if (ghost_best_->sections.size() > kMaxAutoGhostSections || best_delta_table_.size() > kMaxAutoGhostDeltaBins) {
            LOG_WARN("Drive: skipping auto-save ghost (sections=%zu, delta_bins=%zu exceed limits)", ghost_best_->sections.size(), best_delta_table_.size());
            return;
        }
        const std::filesystem::path path = ghost_file_path();
        if (path.empty()) return;
        std::filesystem::path tmp_path = path;
        tmp_path += ".tmp";
        try {
            std::error_code ec;
            std::filesystem::create_directories(path.parent_path(), ec);
            if (ec) {
                LOG_WARN("Drive: auto-save ghost mkdir failed: %s", ec.message().c_str());
                return;
            }
            const u32 frame_n = u32(ghost_best_->frames.size());
            bool write_ok = false;
            {
                std::ofstream f(tmp_path, std::ios::binary | std::ios::trunc);
                if (!f) {
                    LOG_WARN("Drive: auto-save ghost could not open %s", tmp_path.string().c_str());
                    return;
                }
                auto wr = [&](const void* p, size_t n) { f.write(reinterpret_cast<const char*>(p), std::streamsize(n)); };
                const char magic[4] = {'G', 'T', '4', 'G'};
                const u32 ver = 1;
                wr(magic, 4);
                wr(&ver, sizeof ver);
                wr(&ghost_best_->ms, sizeof ghost_best_->ms);
                wr(&ghost_best_->moment.units, 1);
                wr(&ghost_best_->moment.remainder, 1);
                wr(&ghost_best_->moment.share, sizeof ghost_best_->moment.share);
                std::vector<u8> car_rec(0x10A0, 0);
                sim::Record r;
                r.car = ghost_best_->seed->record(0), r.x = ghost_best_->seed->gt4_record(0), r.layout = ghost_best_->seed->wheel_layout(0);
                sim::store_car_record(r, std::span<u8>(car_rec.data(), car_rec.size()));
                wr(car_rec.data(), car_rec.size());
                const u32 sec_n = u32(ghost_best_->sections.size());
                wr(&sec_n, sizeof sec_n);
                if (sec_n) wr(ghost_best_->sections.data(), sec_n * sizeof(s64));
                const u32 delta_n = u32(best_delta_table_.size());
                wr(&delta_n, sizeof delta_n);
                if (delta_n) wr(best_delta_table_.data(), delta_n * sizeof(s64));
                wr(&frame_n, sizeof frame_n);
                for (const race::PadRecord& pr : ghost_best_->frames) wr(pr.bytes.data(), pr.bytes.size());
                wr(&ghost_best_->release_at, sizeof ghost_best_->release_at);
                f.flush();
                write_ok = f.good();
                f.close();
                if (!f.good()) write_ok = false;
            }
            if (!write_ok) {
                std::error_code rm_ec;
                std::filesystem::remove(tmp_path, rm_ec);
                LOG_WARN("Drive: auto-save ghost write failed for %s", path.filename().string().c_str());
                return;
            }
            std::filesystem::rename(tmp_path, path, ec);
            if (ec) {
                std::error_code rm_ec;
                std::filesystem::remove(tmp_path, rm_ec);
                LOG_WARN("Drive: auto-save ghost rename failed: %s", ec.message().c_str());
                return;
            }
            LOG_INFO("Drive: auto-saved ghost %s (%lld ms, %u frames)", path.filename().string().c_str(), (long long)ghost_best_->ms, frame_n);
        } catch (const std::exception& e) {
            std::error_code rm_ec;
            std::filesystem::remove(tmp_path, rm_ec);
            LOG_WARN("Drive: auto-save ghost failed: %s", e.what());
        }
    }
    void auto_load_ghost() {
        if (!is_time_trial_mode() || !app_ || ghost_best_ || !world_->session()) return;
        const std::filesystem::path path = ghost_file_path();
        std::error_code ec;
        if (path.empty() || !std::filesystem::exists(path, ec) || ec) return;
        try {
            std::ifstream f(path, std::ios::binary);
            if (!f) return;
            auto rd = [&](void* p, size_t n) -> bool { return bool(f.read(reinterpret_cast<char*>(p), std::streamsize(n))); };
            char magic[4]{};
            u32 ver = 0;
            if (!rd(magic, 4) || std::memcmp(magic, "GT4G", 4) != 0 || !rd(&ver, sizeof ver) || ver != 1) return;
            s64 ms = -1;
            replay::RecorderState moment{};
            if (!rd(&ms, sizeof ms) || ms <= 0 || !rd(&moment.units, 1) || !rd(&moment.remainder, 1) || !rd(&moment.share, sizeof moment.share)) return;
            std::vector<u8> car_rec(0x10A0, 0);
            if (!rd(car_rec.data(), car_rec.size())) return;
            u32 sec_n = 0;
            if (!rd(&sec_n, sizeof sec_n) || sec_n > kMaxAutoGhostSections) return;
            std::vector<s64> sections(sec_n, -1);
            if (sec_n && !rd(sections.data(), sec_n * sizeof(s64))) return;
            u32 delta_n = 0;
            if (!rd(&delta_n, sizeof delta_n) || delta_n > kMaxAutoGhostDeltaBins) return;
            std::vector<s64> delta_tbl(delta_n, -1);
            if (delta_n && !rd(delta_tbl.data(), delta_n * sizeof(s64))) return;
            u32 frame_n = 0;
            if (!rd(&frame_n, sizeof frame_n) || frame_n == 0 || frame_n > kMaxAutoGhostFrames) return;
            std::vector<race::PadRecord> frames(frame_n);
            for (u32 k = 0; k < frame_n; ++k)
                if (!rd(frames[k].bytes.data(), frames[k].bytes.size())) return;
            s64 release_at = -1;
            if (!rd(&release_at, sizeof release_at)) return;
            std::unique_ptr<sim::Session> seed = world_->session()->solo(0);
            if (!seed) return;
            sim::Record r;
            r.car = seed->record(0), r.x = seed->gt4_record(0), r.layout = seed->wheel_layout(0);
            sim::load_car_record(r, std::span<const u8>(car_rec.data(), car_rec.size()));
            seed->load_moment(0, r.car, r.x);
            auto lap = std::make_shared<GhostLap>();
            lap->seed = std::move(seed), lap->ms = ms, lap->moment = moment;
            lap->sections = std::move(sections), lap->frames = std::move(frames), lap->release_at = release_at;
            ghost_best_ = std::move(lap);
            best_ms_ = ms;
            best_delta_table_ = std::move(delta_tbl);
            // Derive reference individual sectors from loaded cumulative sections + lap time.
            const size_t n_sec = splits_.size() + 1;
            sector_ref_ms_.assign(n_sec, -1);
            s64 prev = 0;
            size_t valid_splits = 0;
            for (size_t k = 0; k < splits_.size() && k < ghost_best_->sections.size(); ++k) {
                if (ghost_best_->sections[k] > prev) {
                    sector_ref_ms_[k] = ghost_best_->sections[k] - prev;
                    prev = ghost_best_->sections[k];
                    ++valid_splits;
                }
            }
            if (ms > prev && n_sec > 0 && (splits_.empty() || valid_splits == splits_.size())) sector_ref_ms_[n_sec - 1] = ms - prev;
            LOG_INFO("Drive: auto-loaded ghost %s (%lld ms, %u frames)", path.filename().string().c_str(), (long long)ms, frame_n);
        } catch (const std::exception& e) {
            LOG_WARN("Drive: auto-load ghost failed: %s", e.what());
        }
    }
    // The ghost's lap as the program saves it (Serialize::GhostData through the race's virtuals 60 .. 62, RaceSolitaire's 61:
    // the race's header with one entry, +0x958 1; then the best lap's recorder: its header of 0x14F4 bytes, the moment it
    // starts from, 0x35AB08, and its records). The race keeps two: the best lap's (RaceSolitaire::vf72 with 0x100, 0x3EA8C8:
    // +0xE48C, RaceFreeRun's +0xE84C) and a loaded file's (vf72 with 1, 0x3EA908: +0xE66C / +0xEA2C, where vf64 loads); ❓ which
    // of them the save writes is not read (here the ghost's lap). Empty without the disc's tables.
    Bytes ghost_recording() const {
        if (!ghost_best_ || !ghost_best_->seed || !disc_ || !db_) return {};
        race::RecordingSetup rs;
        const db::Labels *races = db_->labels("RACE"), *courses = db_->labels("COURSE");
        std::optional<u32> event;
        for (const std::string& l : db::race_labels(setup_.race, disc_->info().region))
            if (!event && races) event = races->id(l);
        const std::optional<u32> course = courses ? courses->id(setup_.course) : std::nullopt;
        if (event && races) rs.event = u64(races->table_id) << 32 | *event;
        if (course && courses) rs.course = u64(courses->table_id) << 32 | *course;
        rs.race_class = is_license(setup_.sequence) ? "RaceLicense" : "RaceFreeRun";
        rs.laps = setup_.laps, rs.time_ms = ghost_best_->ms, rs.best_ms = ghost_best_->ms;
        rs.playlist = setup_.playlist_bytes;
        std::vector<sim::Entry> entries = world_->session_entries();
        entries.resize(1);
        entries[0].equipment.bytes[0x18] = u8(world_->setup().entries[0].paint);
        std::vector<replay::PadRecord> records;
        for (const race::PadRecord& f : ghost_best_->frames) records.push_back(replay::PadRecord{f.bytes});
        replay::Demonstration d = race::make_recording(rs, entries, records);
        // The recorder's header: +0x02 the units, +0x03 their remainder, +0x0C the share, +0x10 the lap's time, +0x54 the car's
        // record (0x10A0 bytes), +0x10F4 its body's contacts (❓ not kept: none).
        Bytes h(0x14F4, 0);
        h[2] = ghost_best_->moment.units, h[3] = ghost_best_->moment.remainder;
        std::memcpy(&h[0xC], &ghost_best_->moment.share, 4);
        const u32 ms = u32(ghost_best_->ms);
        std::memcpy(&h[0x10], &ms, 4);
        sim::Record r;
        r.car = ghost_best_->seed->record(0), r.x = ghost_best_->seed->gt4_record(0), r.layout = ghost_best_->seed->wheel_layout(0);
        sim::store_car_record(r, std::span<u8>(h.data() + 0x54, 0x10A0));
        d.streams[0].state = std::move(h);
        return d.encode(sim::Program::load(*disc_));
    }
    // A best lap's GhostData loaded (Load Best Lap Replay, 0x11CEF8; RaceBase::vf63 0x3894C0, RaceSolitaire::vf64 0x3EAE40):
    // the ghost's car put at its recorder's moment (as RaceWorld::resume puts a recorded free run's), its records the lap.
    // ❓ The program makes the file's entry the ghost's (its own car): here the lap of the player's own car alone is taken.
    bool load_ghost(const replay::Demonstration& d) {
        std::shared_ptr<GhostLap> lap = ghost_from(d);
        if (!lap) return false;
        best_ms_ = lap->ms;
        ghost_best_ = std::move(lap);
        return true;
    }
    // A GhostData file's lap: the race's car put at the recorder's moment, its records the lap.
    std::shared_ptr<GhostLap> ghost_from(const replay::Demonstration& d) const {
        if (d.streams.size() != 1 || d.time_ms <= 0 || !world_->session()) return nullptr;
        const std::optional<replay::RecorderState> st = replay::recorder_state(d.streams[0]);
        if (!st) return nullptr;
        std::unique_ptr<sim::Session> seed = world_->session()->solo(0);
        if (!seed) return nullptr;
        sim::Record r;
        r.car = seed->record(0), r.x = seed->gt4_record(0), r.layout = seed->wheel_layout(0);
        sim::load_car_record(r, st->car);
        seed->load_moment(0, r.car, r.x);
        auto lap = std::make_shared<GhostLap>();
        lap->seed = std::move(seed), lap->ms = d.time_ms, lap->moment = *st;
        lap->moment.car = {}, lap->moment.body = {}; // (they point into the file)
        for (const replay::PadRecord& f : d.streams[0].frames) lap->frames.push_back(race::PadRecord{f.bytes});
        return lap;
    }

    // A film's frames as the race's replay (its development): the cars' states of each frame, the first shown.
    void play_film(const photo::film::Film& f) {
        history_.clear(), pit_history_.clear(), rerun_ = false;
        for (const photo::film::Frame& fr : f.frames) {
            std::vector<race::CarState> cars(world_->car_count());
            for (size_t i = 0; i < cars.size() && i < fr.cars.size(); ++i) cars[i] = photo::film::state_of(fr.cars[i].params);
            history_.push_back(std::move(cars));
        }
        // The figures as the film holds them (its first frame's), in place of their postures.
        if (!f.frames.empty())
            for (size_t i = 0; i < world_->car_count() && i < f.frames[0].cars.size(); ++i) {
                const photo::film::CarFrame& c = f.frames[0].cars[i];
                const race::CarState st = photo::film::state_of(c.params);
                for (size_t seat = 0; seat < 2; ++seat) {
                    const std::optional<Bytes>& b = seat ? c.navigator : c.driver;
                    const std::optional<race::posture::Skeleton> base = world_->driver_skeleton(i, seat);
                    if (!b || !base) continue;
                    if (const auto sk = photo::film::figure_of(*b, c.params.ground_at, st.right, st.up, st.forward, *base)) world_->set_driver_skeleton(i, seat, *sk);
                }
            }
        shown_past_.clear();
        replaying_ = !history_.empty(), replay_done_ = false, replay_at_ = 0, rerun_ = false; // (a film: its frames' states alone)
        prev_cars_.clear();
    }
    // ---- The Analyzer's tracks (the project logger, menu/logger.h): Track A the best lap's recorder (the race's vf72(0x100),
    // 0x3EA8C8: the ghost's lap here), Track B the lap loaded into the other (vf72(1), 0x3EA908). The analysis runs a
    // track's lap again: its car put at the lap's moment, stepped by its records, each picture's distance along the course
    // (its distance in the lap and the laps before it, 0x11E450), speed, throttle, brake and gear.
    const GhostLap* logger_lap(int t) const { return t == 0 ? ghost_best_.get() : logger_b_.get(); }
    // After a file loaded into Track A (whose car the race's entry 0 took, 0x3EB040): the entry put back and the race's
    // recorders emptied (0x3EB0D0): no best lap, no ghost, no loaded lap.
    void forget_laps() { ghost_best_.reset(), logger_b_.reset(), ghost_run_ = {}, best_ms_ = -1; }
    bool load_logger_track(const replay::Demonstration& d, int t) {
        std::shared_ptr<GhostLap> lap = ghost_from(d);
        if (!lap) return false;
        if (t == 0) best_ms_ = lap->ms, ghost_best_ = std::move(lap);
        else logger_b_ = std::move(lap);
        return true;
    }
    std::optional<menu::LoggerLap> logger_run(int t) const {
        const std::shared_ptr<const GhostLap> lap = t == 0 ? ghost_best_ : logger_b_;
        if (!lap || !lap->seed) return std::nullopt;
        auto run = std::make_shared<LapRun>(lap_run(*lap));
        if (!*run) return std::nullopt;
        const float length = world_->lap_length();
        struct State {
            size_t at = 0;
            float base = 0, last = 0;
            bool first = true;
        };
        auto st = std::make_shared<State>();
        menu::LoggerLap out;
        out.frames = lap->frames.size();
        out.next = [lap, run, st, length](menu::LoggerPicture& p) {
            if (st->at >= lap->frames.size()) return false;
            step_lap(*run, *lap, st->at++);
            const race::CarState& c = run->car->cars()[0];
            // (the laps before it: the distance goes on past the line)
            if (!st->first && length > 0) {
                if (c.course_v < st->last - length * 0.5f) st->base += length;
                else if (c.course_v > st->last + length * 0.5f) st->base -= length;
            }
            st->first = false, st->last = c.course_v;
            p.distance = st->base + c.course_v, p.speed = c.speed, p.throttle = c.throttle, p.brake = c.brake, p.gear = c.gear;
            p.x = c.position.x, p.z = c.position.z;
            return true;
        };
        return out;
    }
    // A license run graded (report_result): its run becomes the ghost when faster than the ghost's.
    // Its time is the visit's best when faster, whether or not its lap was recorded (the Ghost setting off, a run driven
    // without a controller's record).
    void ghost_run_graded(s64 ms) {
        if (ghost_on_ && ghost_run_done_) keep_ghost(ms);
        note_best(ms);
    }
    void note_best(s64 ms) {
        if (ms > 0 && (best_ms_ <= 0 || ms < best_ms_)) best_ms_ = ms;
    }

    // `page`: behind a license test's page (stand), again from its start when it ends, not heard (🔎 the original's page is
    // quiet next to its menus' music; whether the replay's own sound plays under it is not read).
    // The replay's states up to the step after the one shown, run from the record (the world a step ahead), those before the
    // step shown let go.
    void extend_replay() {
        while (rerun_ && rerun_more_ && history_.size() < replay_at_ + 2) {
            if (!world_->play_step()) {
                rerun_more_ = false;
                break;
            }
            history_.push_back(std::vector<race::CarState>(world_->cars().begin(), world_->cars().end()));
            std::vector<u8> stages(world_->car_count());
            for (size_t i = 0; i < stages.size(); ++i) stages[i] = u8(world_->pit_stage(i));
            pit_history_.push_back(std::move(stages));
        }
        if (rerun_) history_.keep_from(replay_at_ > 0 ? replay_at_ - 1 : 0), pit_history_.keep_from(replay_at_ > 0 ? replay_at_ - 1 : 0);
    }
    // `check=1`: the record played through unseen first, every step's cars' places against the run's, with a log line.
    void check_replay(const WorldRecord& r) {
        const size_t kept = world_->checked_steps();
        world_->play_record(r);
        world_->play_to_end();
        const RaceWorld::StepCheck& c = world_->step_check();
        if (c.apart_step)
            LOG_WARN("Drive: replay check: apart at step %zu of %zu (car %zu, %.6f m)", c.apart_step, kept, c.car, double(c.metres));
        else if (c.compared != kept || c.compared != r.steps)
            LOG_WARN("Drive: replay check: %zu of the run's %zu steps compared (the record's %u), all equal", c.compared, kept, r.steps);
        else
            LOG_INFO("Drive: replay check: every car's place equal in every bit at every one of %zu steps", c.compared);
    }
    // The photo pause over a replay: the step after the one shown run as well (a race run again from its record runs it only
    // as the replay goes on), for the photo's cars between the two, L1 + Cross's camera carried with the car, a film's second frame.
    void photo_next_step() {
        if (replaying_) extend_replay();
    }
    void start_replay(bool page = false) {
        if (replaying_ && !page_replay_) return;
        // The run's race built again from its record and run a step ahead of the step shown (extend_replay).
        record_ = run_record();
        if (record_ && setup_.check_replay) check_replay(*record_);
        if (record_) {
            world_->play_record(*record_);
            world_->begin_animations(float(flow_.hold_total()) / 60);
            history_.clear(), pit_history_.clear();
            rerun_ = rerun_more_ = true, replay_at_ = 0, shown_past_.clear();
            extend_replay();
            if (history_.empty()) {
                rerun_ = false;
                return;
            }
        } else {
            // (a race not recorded: its states)
            if (history_.empty()) return;
            rerun_ = false;
            world_->begin_animations(float(flow_.hold_total()) / 60), world_->animate_on(1, history_[0]);
        }
        world_->set_ghost(std::nullopt, kGhostAlpha);
        replaying_ = true, replay_done_ = false, page_replay_ = page;
        begin_view();
        menu_scene_ = false; // (asked for from the race's menus: the scene behind them ends)
        prev_cars_.clear();
        if (audio::RaceSound* sound = world_->sound()) {
            if (page) world_->quiet();
            else sound->replay();
        }
        replay_at_ = 0, shown_past_.clear(); // (the replay's first picture: the run's first step)
        // The race's count again over the recorded states (the display's place, laps and times), from its start.
        // Its lap and section lines from that count (the gaps to the first car through each line counted anew).
        split_prev_.clear(), split_first_.clear(), split_through_.clear(), lap_first_.clear(), laps_seen_.clear(), lap_through_.clear();
        event_steps_ = split_steps_ = lead_gap_steps_ = gap_line_steps_ = -1, license_line_ms_ = -1, machine_line_.clear();
        event_gap_ms_ = 0, event_gap_car_ = -1, event_to_best_ = split_to_best_ = false;
        replay_flow_.begin(flow_setup(history_[0]), history_[0]);
        step_replay_lines(replay_flow_.step(history_[0]));
        begin_behind();
        camera_.reset(history_[0][0]);
        replay_camera_.reset();
        world_->clear_effects();
        begin_start_camera(true);
    }
    // A replay's lap and section lines (✔ the original's replay in Display: "T2 0'53.364" with "+ 0'05.058" under it), as the race's.
    void step_replay_lines(const race::RaceFlow::Events& ev) {
        step_lap_gaps(replay_flow_);
        if (ev.lap_done(display_car())) event_steps_ = 0, event_lap_ = replay_flow_.car(display_car()).laps_done, split_steps_ = -1;
        step_splits(replay_flow_, history_[replay_at_]);
        if (event_steps_ >= 0) ++event_steps_;
        if (split_steps_ >= 0) ++split_steps_;
        if (lead_gap_steps_ >= 0) ++lead_gap_steps_;
        if (gap_line_steps_ >= 0) ++gap_line_steps_;
    }
    // A saved replay's race run again behind it from its recording, for what its states do not hold (the sound's inputs: hits, wheels,
    // the engine's torques); left when the states are not its.
    void begin_behind() {
        behind_.reset();
        if (saved_recording_.empty() || !disc_ || !db_) return;
        try {
            std::string error;
            std::optional<sim::ai::DemoRun> run = sim::ai::DemoRun::load_replay(saved_recording_, sim::Program::load(*disc_), "saved", &error);
            if (!run) throw FormatError(error);
            behind_ = std::make_unique<race::RecordedRace>(*disc_, *db_, std::move(*run));
            step_behind();
        } catch (const std::exception& e) {
            LOG_WARN("Drive: the saved replay's recording: %s", e.what());
            behind_.reset();
        }
    }
    void step_behind() {
        if (!behind_) return;
        behind_->step();
        const std::span<const race::CarState> cars = behind_->session().cars();
        const std::vector<race::CarState>& shown = history_[replay_at_];
        for (size_t i = 0; i < cars.size() && i < shown.size(); ++i)
            if (std::memcmp(&cars[i].position, &shown[i].position, sizeof cars[i].position) != 0) {
                LOG_WARN("Drive: the saved replay's recording leaves its states at step %zu (car %zu): heard from the states", replay_at_ + 1, i);
                return behind_.reset();
            }
        if (replay_at_ + 1 == history_.size()) LOG_INFO("Drive: the saved replay's recording ran its %zu steps beside it", history_.size());
    }
    // A run watched with a replay's controls (the program's play modes 2 and 3).
    bool viewing() const { return replaying_ || demonstrating(); }
    // One of the car's own views (not a chase view, not the TV camera), outside replays.
    bool car_view() const { return !viewing() && !race::DriveCamera::chase(mount_) && mount_ != kTvView; }
    void set_replay_style(race::ReplayStyle s) { replay_style_ = s; }
    const race::ReplayView& view() const { return view_; }
    void begin_view() {
        if (db_ && db_->prologue()) view_.begin_prologue();
        else view_.begin(replay_style_);
        if (view_.style() == race::ReplayStyle::Dive) begin_dive();
        replay_focus_ = 0, view_pad_ = {}, mode_time_ = -1, music_off_ = false, view_time_ = 0, name_time_ = -1;
        replay_camera_.set_zoom(1);
        quiet_narration();
        narration_asked_ = false; // (asked at the run's START: free_run_start)
    }
    // A free run's START in its replay or its Demonstration (RaceFreeRun::vf79 0x3BA740: the race's modes 2 to 4, with the option
    // Narration on): the narration on where the disc has clips (0x3BA938), the music on again if it was off (vf128, vf129), and
    // the plate saying which (RaceFreeRun::vf130 0x3BAA58: "Narration" while a clip plays, else "BGM ON"). ✔ Gran Turismo mode's
    // Practice replay at Tsukuba shows "BGM ON" by itself; a race's replay shows the plate only for the keys.
    void free_run_start() {
        if (!viewing() || menu_scene_ || page_replay_ || !free_run(setup_.sequence) || !narration_option_) return;
        if (narrates()) narration_on();
        if (music_off_) {
            music_off_ = false;
            if (audio::RaceSound* sound = world_->sound()) sound->set_music_on(true);
        }
        mode_word_ = narrating_ ? "ReplayModeNarration" : "ReplayModeBGMOn", mode_time_ = 0;
    }

    // The car narrations (sound.md "The car narrations"): a disc with clips plays car 0's description over the time trial's and
    // the free run's replays and their Demonstration (RaceFreeRun's modes 2 .. 4). The option Narration on turns it on at the
    // run's START (vf79 0x3BA740, free_run_start); Circle goes round the music and the narration (vf129 0x3BA7F8); while the clip plays the
    // race's sound is down to 0.2 (vf7 0x3BA6A0).
    void set_narration_option(bool on) { narration_option_ = on; }
    audio::Narration* narration() const {
        audio::AppSound* sound = app_ ? app_->sound() : nullptr;
        return sound ? &sound->narration() : nullptr;
    }
    bool narrates() const {
        const std::string& q = setup_.sequence;
        if (!viewing() || demo_run_ || gt3_road_ || menu_scene_ || !db_ || (q != "time_trial" && q != "freerun")) return false;
        audio::Narration* n = narration();
        return n && n->available();
    }
    // The narration on: car 0's clip from its start the first time, else on from where it was held.
    void narration_on() {
        audio::Narration* n = narration();
        if (!n) return;
        if (n->paused()) n->resume();
        else if (const u32 clip = db_->description_id(world_->car_label(0)); n->clip() == 0 && !n->start(clip)) {
            LOG_INFO("Drive: no narration for %s (description %u)", world_->car_label(0).c_str(), clip);
            return;
        } else if (n->clip() == clip) LOG_INFO("Drive: the narration of %s (clip %u)", world_->car_label(0).c_str(), clip);
        narrating_ = true;
        if (music_off_) {
            music_off_ = false;
            if (audio::RaceSound* sound = world_->sound()) sound->set_music_on(true);
        }
    }
    void quiet_narration() {
        if (audio::Narration* n = narration(); n && n->clip() != 0) n->stop();
        narrating_ = false;
        if (audio::RaceSound* sound = world_->sound()) sound->set_free_run_duck(false);
    }
    void step_narration() {
        if (!narrates()) {
            if (narrating_ || (narration() && narration()->clip() != 0)) quiet_narration();
            return;
        }
        if (narration_asked_) narration_asked_ = false, narration_on();
        audio::Narration* n = narration();
        if (audio::RaceSound* sound = world_->sound()) sound->set_free_run_duck(narrating_ && n && n->playing());
    }
    // The pad's keys for the next step (the ones that go down are kept until it).
    void view_input(const race::ReplayPad& pad) {
        race::ReplayPad& q = view_pad_;
        q.up |= pad.up, q.down |= pad.down, q.cross |= pad.cross, q.square |= pad.square, q.circle |= pad.circle;
        q.l1 |= pad.l1, q.r1 |= pad.r1, q.l2 |= pad.l2, q.r2 |= pad.r2, q.l3 |= pad.l3;
        q.left_held = pad.left_held, q.right_held = pad.right_held, q.triangle_held = pad.triangle_held;
    }
    void step_view(std::span<const race::CarState> cars) {
        view_time_ += kStep / float(view_.speed());
        if (mode_time_ >= 0) mode_time_ += kStep / float(view_.speed());
        if (name_time_ >= 0) name_time_ += kStep / float(view_.speed());
        const race::ReplayView::Events e = view_.step(view_pad_);
        view_pad_ = {false, false, false, false, false, false, false, false, false, false, view_pad_.left_held, view_pad_.right_held, view_pad_.triangle_held};
        auto say = [&](const char* word) { mode_word_ = word, mode_time_ = 0; };
        if (e.style) say(view_.style() == race::ReplayStyle::Display ? "ReplayModeNormalDisplay" : view_.style() == race::ReplayStyle::Dive ? "ReplayModeDive" : "ReplayModeNormal");
        if (e.speed) say(view_.fast() ? "ReplayModeAccelerate" : "ReplayModeNormalSpeed");
        if (e.music && narrates()) {
            // With the music off, Circle turns it on; else the narration off turns it on, and the narration on is held and the
            // music turned off.
            auto say_word = [&](const char* word) { mode_word_ = word, mode_time_ = 0; };
            if (music_off_) {
                music_off_ = false;
                if (audio::RaceSound* sound = world_->sound()) sound->set_music_on(true);
                say_word("ReplayModeBGMOn");
            } else if (!narrating_) {
                narration_on();
                if (narrating_) say_word("ReplayModeNarration");
            } else {
                if (audio::Narration* n = narration()) n->pause();
                narrating_ = false, music_off_ = true;
                if (audio::RaceSound* sound = world_->sound()) sound->set_music_on(false);
                say_word("ReplayModeBGMOff");
            }
        } else if (e.music) {
            music_off_ = !music_off_;
            if (audio::RaceSound* sound = world_->sound()) sound->set_music_on(!music_off_);
            say(music_off_ ? "ReplayModeBGMOff" : "ReplayModeBGMOn");
        }
        if (e.select_car != 0) select_replay_car(cars, e.select_car);
        replay_camera_.set_zoom(view_.zoom());
        if (e.view || e.style) view_cut_ = true;
        if (e.style || (e.view && !view_.ride_on())) replay_camera_.reset();
        step_music();
        dive_asked_ = e.director || (e.style && view_.style() == race::ReplayStyle::Dive);
        if (e.style && view_.style() == race::ReplayStyle::Dive) begin_dive();
    }
    // The music's caption shows (a replay, from 7.2 s to 17.6).
    static constexpr float kCaptionStart = 7.2f, kCaptionEnd = 17.6f;
    bool caption_up() const { return replaying_ && view_time_ > kCaptionStart && view_time_ < kCaptionEnd; }
    bool diving() const { return viewing() && view_.style() == race::ReplayStyle::Dive && dive_loaded_ && !start_camera_.active(); }
    void begin_dive() {
        if (!dive_tried_) dive_tried_ = true, dive_loaded_ = world_->load_dive(dive_);
        dive_.reset(u32(SDL_GetTicksNS() >> 10) | 1, focus());
        dive_clock_.reset();
        dive_asked_ = true;
        if (music_off_) { // (Dive's cuts need the music: 0x33C610)
            music_off_ = false;
            if (audio::RaceSound* sound = world_->sound()) sound->set_music_on(true);
        }
    }
    // Where the piece of music is, by its own steps since it began (its markers: Dive's cuts).
    void step_music() {
        const audio::RaceSound* sound = world_->sound();
        const std::string playing = sound ? sound->report().music : std::string();
        if (playing != markers_for_) markers_for_ = playing, markers_ = world_->music_markers(playing), music_time_ = music_before_ = 0;
        music_before_ = music_time_;
        if (!music_off_) music_time_ += kStep / float(view_.speed());
        if (markers_.length > 0 && music_time_ >= markers_.length) music_time_ -= markers_.length;
    }
    void step_dive(std::span<const race::CarState> cars) {
        const bool beat = dive_clock_.step(markers_.next(music_time_), markers_.passed(music_before_, music_time_));
        race::ViewPose p;
        race::DiveDirector::World w = world_->dive_world(cars, replay_script_);
        if (replaying_)
            w.ahead = [this](size_t car, float seconds) -> std::optional<RVec> {
                const size_t at = replay_at_ + size_t(std::max(seconds, 0.0f) * 60);
                if (at >= history_.size() || car >= history_[at].size()) return std::nullopt;
                return RVec{history_[at][car].position.x, history_[at][car].position.y, history_[at][car].position.z};
            };
        tv_valid_ = dive_.step(w, beat || dive_asked_, dive_clock_.length(), p);
        dive_asked_ = false;
        if (tv_valid_) {
            // (kept as the program's angle, as the replay cameras' shots are)
            p.fov = 2 * std::atan(std::tan(p.fov * 0.5f) * (293.1175f / 426.6667f));
            tv_pose_ = p;
        }
        if (dive_.is_cut()) {
            view_cut_ = true;
            // (✔ the original's Dive: no car name as its cuts go to another car.)
            if (dive_.car() != replay_focus_) replay_focus_ = dive_.car(), camera_.reset(cars[replay_focus_]), camera_prev_ = camera_;
        }
        step_dissolve();
    }
    // Up / Down: the car ahead or behind in the race's order (0x3FD5A8), the shot chosen anew.
    void select_replay_car(std::span<const race::CarState> cars, int dir) {
        if (cars.size() < 2) return;
        const float lap = world_->lap_length();
        std::vector<size_t> order(cars.size());
        for (size_t i = 0; i < order.size(); ++i) order[i] = i;
        std::stable_sort(order.begin(), order.end(), [&](size_t a, size_t b) { return float(cars[a].lap) * lap + cars[a].course_v > float(cars[b].lap) * lap + cars[b].course_v; });
        size_t at = 0;
        for (size_t k = 0; k < order.size(); ++k)
            if (order[k] == focus()) at = k;
        replay_focus_ = order[(at + order.size() + size_t(dir > 0 ? 1 : order.size() - 1)) % order.size()];
        event_steps_ = split_steps_ = lead_gap_steps_ = gap_line_steps_ = -1; // (the display set up for another car: its lines cleared, vf54, its name shown)
        // (✔ the original's replay: a car chosen before the music's caption is over, under the opening card, between it and the
        // caption or under the caption, has no name, then or after.)
        name_time_ = replaying_ && view_time_ < kCaptionEnd ? -1 : 0;
        camera_.reset(cars[replay_focus_]);
        camera_prev_ = camera_;
        replay_camera_.reset();
        view_cut_ = true;
    }
    bool replaying() const { return replaying_ && !page_replay_; } // (not the replay behind a license test's page)
    sim::Release release() const { return release_; } // the disc's release
    bool replay_done() const { return replay_done_; }
    void stop_replay() { replaying_ = page_replay_ = false, replay_done_ = true; }

    // A demonstration ("View a demo run", sim/ai/demo_driver.h): the race set up with the file's cars
    // (their equipment, places, gearboxes and aids) and car 0 given the recorded pad record at every
    // step from the race's first (the start's hold included) until the recording runs out, then the
    // demonstration ends; shown as a replay is (the course's cameras, the opening card and the logo,
    // no race display). False without a recording for `label`.
    bool begin_demo(App& app, const std::string& label) {
        demo_run_.reset(), page_demo_ = false;
        Disc* disc = app.disc();
        if (!disc) return false;
        try {
            const sim::Program program = sim::Program::load(*disc);
            std::string error;
            for (const std::string& l : db::race_labels(label, disc->info().region)) {
                demo_run_ = sim::ai::DemoRun::load(*disc, program, l, &error);
                if (demo_run_) break;
            }
            if (!demo_run_) {
                LOG_WARN("Demonstration %s: %s", label.c_str(), error.c_str());
                return false;
            }
        } catch (const std::exception& e) {
            LOG_WARN("Demonstration %s: %s", label.c_str(), e.what());
            return false;
        }
        enter_demo(false);
        return true;
    }
    // A recorded race of the disc's played: its entries, car 0 by its records, or by its driver and the recorded commands (B-spec).
    void play_demo(const sim::ai::DemoRun& run, int unseen) {
        demo_run_ = run;
        enter_demo(run.demo.race_mode == 1);
        for (int i = 0; i < unseen && !demo_over(); ++i) step({}, false);
    }
    void enter_demo(bool bspec) {
        const std::vector<sim::Entry> entries = demo_run_->entries();
        std::vector<std::optional<WorldEntry>> over(world_->car_count());
        std::optional<sim::Program> program;
        if (disc_) program = sim::Program::load(*disc_);
        for (size_t i = 0; i < entries.size() && i < over.size(); ++i) {
            WorldEntry e = world_->setup().entries[i];
            // (a recorded car this disc's database does not build: the test's own, sim::ai::builds_on)
            if (!program || !db_ || sim::ai::builds_on(*db_, *program, entries[i].equipment)) e.equipment = entries[i].equipment;
            else LOG_INFO("Drive: the demonstration %s: car %zu is not in this disc's database; the test's own runs", demo_run_->label.c_str(), i);
            e.grid_place = entries[i].grid_place;
            e.automatic = entries[i].automatic, e.asm_on = entries[i].asm_on, e.tcs_on = entries[i].tcs_on;
            e.wheel_aid = entries[i].wheel_aid, e.condition = entries[i].condition, e.driver = entries[i].driver;
            over[i] = e;
        }
        world_->set_computer_player(bspec);
        world_->set_entry_overrides(std::move(over));
        demo_step_ = 0, demo_logged_ = false, demo_bspec_ = bspec;
        begin_run(false, true);
        begin_view();
        world_->pits_by_record();
        LOG_INFO("Drive: the demonstration %s: %zu steps recorded (%d ms); wear %d, fuel %.1f of %.1f l, race %s", demo_run_->label.c_str(), demo_run_->steps(), demo_run_->recorded_ms(),
                 int(world_->wears_tires()), double(world_->fuel(0)), double(world_->tank(0)), setup_.race.c_str());
    }
    bool demonstrating() const { return demo_run_.has_value() || live_demo_; }
    // The time trial's and free run's Demonstration (their sequences' command 4: race mode 4): the player's car alone, driven by the
    // computer and shown under the replay's cameras and display, no ghost; Start ends it.
    void begin_demonstration() {
        begin_run(false, false, true);
        begin_view();
    }
    bool demo_over() const { return demo_run_ && demo_run_->over(demo_step_); }
    // A recorded B-spec race's commands (DemoRun::mail).
    void demo_commands(const std::array<u8, 6>& m) {
        if (m[4] == 4) bspec_pace_ = std::clamp(int(m[5]) + 1, 1, 5), world_->command(0, bspec_pace_, overtake_steps_ > 0);
        else if (m[4] == 5) overtake_steps_ = m[5] ? 1 : 0, world_->command(0, bspec_pace_, overtake_steps_ > 0);
        else if (m[4] == 6) world_->pit_command(0, m[5] != 0);
        if (m[0] == 1) world_->pit_choose(0, m[1], m[2], m[3] != 0);
        else if (m[0] == 2) world_->stop_refuel(0);
    }
    void end_demo() {
        if (live_demo_) live_demo_ = false, world_->set_computer_player(false);
        if (!demo_run_) return;
        keep_record();
        demo_run_.reset();
        world_->set_entry_overrides({});
    }
    bool over() const { return over_; }
    const race::RaceFlow& flow() const { return flow_; }
    int mileage() const { return world_->mileage(0); } // (a hybrid's)
    int penalty_seconds() const { return world_->penalty_seconds(0); }
    void rev_marks(float& limit, float& shift) const { world_->rev_marks(0, limit, shift); }
    void aid_status(u8& asm_status, u8& tcs_status) const { world_->aid_status(0, asm_status, tcs_status); }
    race::ResultBoard& board() { return board_; }
    float player_distance() const { return distance_; } // metres the player's car ran this run
    float bspec_distance() const { return bspec_distance_; } // those of them the B-spec driver drove
    float lap_length() const { return world_->lap_length(); }
    // The race's words for one lap and several (the results' "+1Lap").
    void set_card(int tire, std::string race_word, int number = -1) { tire_index_ = tire, race_word_ = std::move(race_word), race_number_ = number; }
    void set_result_words(race::ResultBoard::Words w) { result_words_ = w, board_.set_words(std::move(w)); }
    int beeps() const { return beeps_; }
    std::span<const race::CarState> shown() const { return replaying_ ? std::span<const race::CarState>(history_[replay_at_]) : world_->cars(); }

    // What the race display shows now.
    // The top speed on the lap line (0x35E7C0 → RaceDisplay::vf2 → 0x3A0600 → 0x3A12A0): the speed in the display's unit
    // (0x472940: km/h v x 3.6, mph v x 3.6 x 0.6214) kept x 10, truncated, 0 .. 9,999 (RaceDisplaySpeedEvent::vf2 0x3A36E0),
    // read back x 0.1 (vf3 0x3A3778), then written by 0x3B0230: three digits, a point and the tenth ("085.3"; at or under 0
    // "\x7F\x7F\x7F.\x7F"), the unit's name joined with no space (0x472680: "km/h", "mph"). No word of the display's.
    std::string machine_speed_text(const RaceHud& hud) const { return race::machine_speed_line(machine_speed_, hud.mph()); }
    void fill(HudState& h, const RaceHud& hud) const {
        const std::span<const race::CarState> cars = shown();
        const bool demo = demonstrating();
        h.replay = replaying_ || demo;
        // B-spec: the meters are the followed car's (Select Car), as the race display shows its target car.
        const size_t shown_car = (watched_ && !replaying_) || viewing() ? std::min(focused(), cars.size() - 1) : 0;
        const race::CarState& me = cars[shown_car];
        const race::CarSpec& spec = world_->visual(shown_car).spec();
        h.speed = me.speed, h.rpm = me.engine_rpm, h.gear = me.gear;
        h.clutch_closed = me.clutch_closed, h.gear_flash = gear_flash_;
        h.stepless = world_->stepless(shown_car);
        h.signs = replaying_ ? std::array<int, 3>{} : world_->signs(shown_car);
        h.throttle = me.throttle, h.brake = me.brake;
        h.fuel_on = world_->counts_fuel() && !world_->course().road().gtrw && shown_car == 0;
        h.fuel = replaying_ ? 1.0f : world_->fuel_share(shown_car);
        // The tire diagram: only in a race that wears its tires (the display's flag), each wheel in the color of its
        // wear level; B-spec's pit command waiting.
        // (Both only for a car a player drives, by the pad or in B-spec (0x3451D8: F +0x466 0, 1 or 4): not for another car followed.)
        const bool own = shown_car == 0;
        h.nitrous = own && !h.replay ? world_->nitrous_share(shown_car) : std::nullopt;
        // The boost gauge: the shown car's turbocharger (the display's set-up, 0x3F3790: P +0x230 not 0) and its intake pressure
        // (RaceDisplay::vf2 through 0x3446B0: F +0x508).
        h.turbo = false, h.boost = 0;
        if (!replaying_) world_->boost(shown_car, h.turbo, h.boost);
        h.tires_on = !replaying_ && !demo && world_->wears_tires() && own;
        for (int w = 0; w < 4; ++w) h.tire_rgb[w] = h.tires_on ? race::tire_color(world_->tire_level(shown_car, w)) : 0;
        h.pit_command = watched_ && !replaying_ && world_->pit_requested(shown_car);
        h.suggested_gear = replaying_ || watched_ || demo ? -1 : world_->suggested_gear(0);
        h.suggested_blink = h.suggested_gear > 0 && world_->suggested_gear_blinks(0);
        h.shift_lamp = world_->shift_lamp(shown_car);
        h.trip_m = replaying_ ? 0 : distance_;
        h.odometer_m = world_->odometer(shown_car);
        h.lateral_g = replaying_ ? 0 : lateral_g_;
        h.red_line = spec.red_line, h.rev_limit = spec.rev_limit;
        // The speedometer's face by the car's top speed as the program estimates it (P +0xFD8).
        if (const float top = world_->car_top_speed(shown_car); top > 0) h.top_speed = top;
        // The driver's panel in the car's own views (in-car, roof, bumper); the chase views and the TV view show the small panel.
        // A replay's meters: the driver's panel on the car's in-car place alone, the small panel on its other places and on the
        // course's cameras (race_display.md "The meters").
        h.driver_view = car_view() || (viewing() && !gt3_road_ && view_.ride_on() && view_.mount() == race::DriveCamera::kInCar);
        h.mode_text.clear(), h.mode_opacity = 0;
        if (viewing() && mode_time_ >= 0) {
            // The playback mode's plate (0x39F018): in over 0.25 s, 3 s, out over 0.25 s.
            const float t = mode_time_;
            h.mode_opacity = std::clamp(std::min(t / 0.25f, (3.5f - t) / 0.25f), 0.0f, 1.0f);
            h.mode_text = hud.word(mode_word_);
        }
        h.cars.clear();
        for (const race::CarState& c : cars) h.cars.push_back({c.position.x, c.position.z});
        h.letters.clear();
        if (net_) // (each car's entry: its place on the grid)
            for (size_t i = 0; i < cars.size() && i < net_->seats().size(); ++i) h.letters.push_back(int(net_->seats()[i]));
        // The display's car (RaceDisplay +0x2E: each step the camera's target, RaceSinglePlayer::vf74 -> RaceDisplay::vf11): its
        // place, laps, lap times and its dot as the map's own (✔ the original's B-spec Select Car); the race's time stays the race's.
        const size_t target = display_car();
        if (target != 0 && target < h.cars.size()) {
            std::swap(h.cars[0], h.cars[target]);
            if (target < h.letters.size()) std::swap(h.letters[0], h.letters[target]);
        }
        const race::RaceFlow& flow = shown_flow();
        h.place = flow.place(target);
        // The best lap's ghost while its lap runs: counted in Position, and its mark on the map (✔ 25-sound-cars: Position 2 and
        // the ghost's mark beside the player's).
        if (target == 0 && !replaying_ && ghost_car()) h.place = place_with_ghost(h.place), h.cars.push_back({ghost_car()->position.x, ghost_car()->position.z});
        h.lap = flow.lap_shown(target), h.laps = setup_.laps;
        // (no lap count on a road section and on a course without a lap, 0x34C470 and COURSE +0x12, nor in a test that counts cones)
        {
            const float start = setup_.conductor != race::Conductor::Other && world_->simulated() ? world_->start_race().section_start : 0;
            h.no_lap = (start >= 1 && start <= world_->lap_length() - 1) || flow_.setup().no_lap || (setup_.conductor != race::Conductor::Other && setup_.rules.pylons > 0);
        }
        h.lap_ms = flow.lap_ms(target);
        h.best_ms = flow.car(target).best_lap_ms, h.last_ms = flow.car(target).last_lap_ms;
        // "Best Lap" (RaceDisplay::vf52 0x39F160, by the race's class +0xD68, vf95): for classes 3 .. 11 and 15 .. 18 (the free
        // run's 11, the license test's and the time trial's among them) the race's best-lap recorder's time (race +0x968: the
        // recorder at +0x960, the lap the ghost is made of, kept for the sequence's next runs by 0x3C0B30 / 0x3C08C0 and
        // replaced by a loaded best lap), so a test's or a time trial's retry shows the visit's best; for the others (Arcade's
        // 1, the free practice's 12, an event's 13, a championship's 14) the car's own best lap in this run (car +0x71C).
        if (target == 0 && !gt3_road_ && best_ms_ > 0 && !replaying_) {
            const std::string& q = setup_.sequence;
            if (q == "time_trial" || q == "freerun" || is_license(q)) h.best_ms = best_ms_;
        }
        h.time_trial_hud = is_time_trial_mode() && !replaying_ && !demo && !watched_;
        h.show_mirror = show_mirror_;
        h.has_live_delta = false;
        h.live_delta_ms = 0;
        h.sectors.clear();
        h.optimal_ms = -1;
        if (h.time_trial_hud) {
            if (const std::optional<s64> d = live_delta_ms()) h.has_live_delta = true, h.live_delta_ms = *d;
            const size_t total_sec = sector_cur_ms_.size();
            const size_t shown_sec = std::min<size_t>(total_sec, 3);
            for (size_t k = 0; k < shown_sec; ++k) {
                HudState::SectorSplit sp;
                sp.current_ms = sector_cur_ms_[k];
                sp.best_ms = k < sector_best_ms_.size() ? sector_best_ms_[k] : -1;
                sp.state = k < sector_state_.size() ? sector_state_[k] : 0;
                h.sectors.push_back(sp);
            }
            // Sum all sectors for OPT (not just the 3 shown) so tracks with >2 splits report a true optimal lap.
            bool all_best = total_sec > 0 && sector_best_ms_.size() >= total_sec;
            s64 opt_sum = 0;
            for (size_t k = 0; all_best && k < total_sec; ++k) {
                if (sector_best_ms_[k] > 0) opt_sum += sector_best_ms_[k];
                else all_best = false;
            }
            if (all_best) h.optimal_ms = opt_sum;
        }
        h.time = double(flow.time_ms()) / 1000;
        // B-spec: the commands' bar and the race's time (display mode 1).
        h.bspec = watched_ && !replaying_ && !menu_scene_;
        h.pace = bspec_pace_, h.overtake = overtake_steps_ > 0;
        h.total_ms = flow.time_ms();
        h.total_display = setup_.conductor == race::Conductor::Other && race::total_time_display(setup_.laps, flow_.setup().limit_ms);
        h.help = bspec_help_;
        // Select Car's name on the strip (0x39CFD8: the car's name on the strip's timed line for 5 s, fades of 0.2 s, as the
        // display is set up for another car), over the help line.
        h.strip_name.clear(), h.strip_name_opacity = 0;
        if (h.bspec && name_steps_ >= 0) {
            const float t = float(name_steps_) / 60;
            h.strip_name_opacity = std::clamp(std::min(t / 0.2f, (5.2f - t) / 0.2f), 0.0f, 1.0f);
            if (h.strip_name_opacity > 0) h.strip_name = world_->car_name(target);
        }
        // A replay's car name (0x39CFD8 on the text line 0x23DC: 5 s with fades of 0.25 s, as the display is set up for another car),
        // a part of the display of its own (race_display_car_name), in either replay mode (the replay's word, level 0: 0x80).
        h.car_name.clear(), h.car_name_opacity = 0;
        if (viewing() && name_time_ >= 0 && !menu_scene_) {
            h.car_name_opacity = std::clamp(std::min(name_time_ / 0.25f, (5.0f - name_time_) / 0.25f), 0.0f, 1.0f);
            if (h.car_name_opacity > 0) h.car_name = world_->car_name(shown_car);
        }
        // A window of a line or message: full for `hold` seconds, then fading out.
        auto window = [](int steps, float hold, float fade) {
            const float t = float(steps) / 60;
            return t < 0 ? 0.0f : t < hold ? 1.0f : std::max(0.0f, 1 - (t - hold) / fade);
        };
        h.message.clear(), h.message_opacity = 0;
        // A replay's opening card (RaceDisplay::vf30 0x39BEC8): 0.1 s in, over 1 s each way, gone at 6.1 s; its display after it
        // over 0.5 s. The picture under it: black at first (✔ the original's replays: until about 2.1 s, there by 2.9; its
        // fader was not read).
        h.card_opacity = h.replay_cover = 0, h.replay_shown = h.mini_logo = 1;
        if ((replaying_ || demo) && view_time_ < 20) {
            const float t = view_time_;
            h.card_opacity = std::clamp(std::min(t - 0.1f, 6.1f - t), 0.0f, 1.0f);
            h.replay_cover = std::clamp((2.9f - t) / 0.8f, 0.0f, 1.0f);
            h.replay_shown = std::clamp((t - 6.1f) / 0.5f, 0.0f, 1.0f);
            h.mini_logo = replaying_ ? std::clamp(t - 18.0f, 0.0f, 1.0f) : h.replay_shown;
            h.card_title = world_->car_name(0);
            char power[32] = "--";
            const float ps = world_->player_power_ps();
            if (ps > 0) std::snprintf(power, sizeof power, "%d%s", int(ps * (hud.mph() ? 0.98632f : 1.0f)), hud.mph() ? "HP" : "PS");
            char tire[32];
            // (the tires on the car, front and rear)
            auto tire_word = [&](int axle) {
                const int kind = world_->fitted_tire(0, axle);
                std::snprintf(tire, sizeof tire, "TireShort_%02d", std::clamp(kind >= 0 ? kind : tire_index_, 0, 12));
                return hud.word(tire);
            };
            const std::string t1 = tire_word(0), t2 = tire_word(1);
            std::string line = hud.word("RaceInfoFormat");
            // (The race's name: a race word, or "=<text>" written as it is: a license test's title.)
            std::string name = race_word_.rfind('=', 0) == 0 ? race_word_.substr(1) : hud.word(race_word_);
            if (race_number_ > 0) name += std::to_string(race_number_);
            const std::string parts[3] = {power, t1 + "/" + t2, name};
            for (const std::string& part : parts)
                if (const size_t at = line.find("%s"); at != std::string::npos) line.replace(at, 2, part);
            h.card_line = line == "RaceInfoFormat" ? std::string() : line; // (Japan's words have no RaceInfoFormat: ❓ its card's line)
        }
        // The course's logo with the card; the music's caption after it (❓ from 4.5 s to 14 s, judged
        // from the original's replay; the program's times are not read).
        h.logo_opacity = replaying_ || demo ? h.card_opacity : opening_logo();
        h.caption_opacity = 0;
        if (caption_up()) {
            // (✔ the original's replay: from 7.2 s to 17.6, the small logo after it.)
            h.caption_opacity = std::clamp(std::min(view_time_ - kCaptionStart, kCaptionEnd - view_time_) / 0.25f, 0.0f, 1.0f);
        }
        if (replaying_ || demo) {
        } else if (flow_.player_finished() && is_license(setup_.sequence) && !gt3_road_) {
            // (A license test's display has no FINISH: RaceLicenseDisplay's virtual 41 does nothing.)
        } else if (flow_.player_finished()) {
            // FINISH: 3.7 s and a fade of 0.3 s.
            h.message = hud.word("RaceFinish");
            h.message_opacity = window(flow_.steps_since_player_finish(), 3.7f, 0.3f);
        } else if (const int left = flow_.hold_left(); flow_.holding() && left > 1) {
            // The count (0x39D390): each whole second n left of the hold is written when n x 60 + 1
            // steps are left, "%d" in the middle, shown 0.8 s with a fade of 0.15 s; 4 and more only
            // while the display's fader is full (not in a standing start's opening).
            const int n = (left + 58) / 60, at = n * 60 + 1;
            if (n > 0 && at <= flow_.hold_total() && (n < 4 || (opening_display() >= 1 && !start_camera_.active()))) {
                h.message = std::to_string(n);
                h.message_opacity = window(at - left, 0.8f, n < 4 ? 0.15f : 0.0f);
            }
        } else if (const int s = flow_.steps_since_start(); s >= 0 && flow_.setup().start != race::StartType::None) {
            // START at the start signal: 1.0 s and a fade of 0.15 s.
            h.message = hud.word("RaceStart");
            h.message_opacity = window(s, 1.0f, 0.15f);
        }
        // The A-spec points: offered as the race begins (RaceDisplay::vf43: a moving start's 0.2 s in for 2 s; a standing one's
        // 0.5 s in for the hold less 3.5 s, 2 .. 5 s), taken at the finish (vf44: 1 s in for 2.7 s); each length ends with its
        // fade out (0x3A4CF0 → 0x3A4E00).
        h.points_opacity = 0;
        if (aspec_race() && !replaying_ && !demo && !menu_scene_ && !watched_) {
            const bool finished = flow_.player_finished(), moving = flow_.hold_total() <= 0;
            const float since = finished ? float(flow_.steps_since_player_finish()) / 60 - 1 : float(shown_steps_) / 60 - (moving ? 0.2f : 0.5f);
            const float length = finished ? 2.7f : moving ? 2.0f : std::clamp(float(flow_.hold_total()) / 60 - 3.5f, 2.0f, 5.0f);
            const float in = finished || moving ? 0.1f : 0.5f, out = finished || moving ? 0.3f : 1.0f;
            if (since > 0 && since < length) {
                h.points_opacity = display_window(since, 0, length, in, out);
                h.points_title = hud.word(finished ? "AspecPointGet" : "AspecRaceFormat1");
                h.points_line = hud.word(finished ? "AspecPointFormat" : "AspecRaceFormat2");
                if (const size_t at = h.points_line.find("%d"); at != std::string::npos)
                    h.points_line.replace(at, 2, std::to_string(finished ? aspec_taken() : world_->aspec_points(setup_.sequence == "mission")));
            }
        }
        // The rolling start's status line (the race words AutoDriveFullThrottle, AutoDriveReady).
        h.status.clear(), h.status_opacity = 0, h.status_red = false;
        if (handing_over() && !watched_ && !setup_.auto_drive) {
            h.status = hud.word(throttle_held_ ? "AutoDriveReady" : "AutoDriveFullThrottle");
            h.status_opacity = 1;
        }
        // A penalty's seconds left (RaceDisplay::vf27).
        if (const int left = replaying_ || demo ? 0 : world_->penalty_seconds(shown_car); left > 0) {
            h.status = hud.word("Penalty"), h.status_opacity = 1, h.status_red = true;
            if (const size_t at = h.status.find("%d"); at != std::string::npos) h.status.replace(at, 2, std::to_string(left));
        }
        // The pit messages (RaceDisplay::vf28: F +0x5FA's codes 4 .. 12 of the car shown; 4 and 5 as the car driven out of the
        // pit lane nears its end, 0x35B060).
        if (static constexpr const char* kPit[9] = {"AutoDriveFullThrottle", "AutoDriveReady", "AutoDriveGo", "PitTooFast", "PitLastLap", "PitNoTireWear", "PitSpeedLimit", "PitWork", "PitGetOut"};
            !replaying_ && !demo && h.status.empty())
            if (const int code = world_->pit_message(shown_car); code >= 4 && code <= 12) {
                h.status = hud.word(kPit[code - 4]);
                h.status_opacity = 1;
            }
        h.event.clear(), h.event_opacity = 0, h.event_gap.clear(), h.event_gap_opacity = 0, h.event_gap_car = -1, h.event_gap_lead = false, h.event_notice = false;
        if (split_steps_ >= 0 && split_steps_ < 200 && (event_steps_ < 0 || event_steps_ >= 200)) {
            // "T1   0'27.247" for three seconds; the gap to the first car through that split this lap under it.
            h.event = (gt3_road_ ? std::string() : hud.word("WordOfSectionTime") + std::to_string(split_index_ + 1) + "   ") + race::format_lap_time(split_ms_); // (Prologue: the time alone, 0x38CB50)
            h.event_opacity = std::min(1.0f, float(split_steps_) / 9.0f) * window(split_steps_, 3.0f, 0.15f);
            if (!split_timed_) h.event.clear(); // (a mission's: the gap alone, ✔ the original's mission 21, "+ 0'11.549" by the leader's picture)
            if (split_to_best_) { // (to the best lap's time there: a lead in blue)
                h.event_gap = (split_gap_ms_ < 0 ? "-" : "+") + race::format_lap_time(std::llabs(split_gap_ms_));
                h.event_gap_lead = split_gap_ms_ < 0;
                h.event_gap_opacity = h.event_opacity * window(split_steps_, 2.85f, 0.15f);
            } else if (split_gap_ms_ > 0) {
                h.event_gap = "+" + race::format_lap_time(split_gap_ms_);
                h.event_gap_car = split_gap_car_;
                h.event_gap_opacity = h.event_opacity * window(split_steps_, 2.85f, 0.15f);
            }
        }
        // (B-spec's finish shows no lap line: ✔ the original's 03-race B-spec race and 30-championship race 2, the line there on
        // the other laps; ❓ the program's cause not read)
        if (event_steps_ >= 0 && event_steps_ < 200 && !(watched_ && flow.player_finished())) {
            // The lap's time for three seconds (RaceDisplay::vf47 0x3A0A78): named "L1/3   1'23.456" only with the option
            // race_display_config (the display's flags +0x58 bit 10; a new game's off: ✔ the original's chase race shows
            // "1'47.118"); the gap to the first car through the line on that lap under it, 2.85 s.
            h.event = !machine_line_.empty() ? machine_speed_text(hud) : license_line_ms_ >= 0 ? race::format_lap_time(license_line_ms_)
                      : (gt3_road_ || !lap_word_ ? std::string() : hud.word("WordOfLapTime") + std::to_string(event_lap_) + (setup_.laps > 0 ? "/" + std::to_string(setup_.laps) : std::string()) + "   ") +
                            race::format_lap_time(flow.car(target).last_lap_ms);
            h.event_opacity = std::min(1.0f, float(event_steps_) / 9.0f) * window(event_steps_, 3.0f, 0.15f);
            h.event_gap.clear(), h.event_gap_opacity = 0, h.event_gap_lead = false;
            if (event_to_best_ && !gt3_road_) { // (to the best lap's time: a lead in blue)
                h.event_gap = (event_gap_ms_ < 0 ? "-" : "+") + race::format_lap_time(std::llabs(event_gap_ms_));
                h.event_gap_lead = event_gap_ms_ < 0;
                h.event_gap_opacity = h.event_opacity * window(event_steps_, 2.85f, 0.15f);
            } else if (event_gap_ms_ > 0 && !gt3_road_) {
                h.event_gap = "+" + race::format_lap_time(event_gap_ms_);
                h.event_gap_car = event_gap_car_;
                h.event_gap_opacity = h.event_opacity * window(event_steps_, 2.85f, 0.15f);
            }
        }
        // A mission's lap line: the gap to the first car through it alone (✔ the original's mission 21: "+ 0'15.141" by the
        // winner's picture over FINISH, no time).
        if (gap_line_steps_ >= 0 && gap_line_steps_ < 200 && event_gap_ms_ > 0 && !(watched_ && flow.player_finished())) {
            h.event.clear(), h.event_opacity = 0;
            h.event_gap = "+" + race::format_lap_time(event_gap_ms_);
            h.event_gap_car = event_gap_car_, h.event_gap_lead = false;
            h.event_gap_opacity = std::min(1.0f, float(gap_line_steps_) / 9.0f) * window(gap_line_steps_, 2.85f, 0.15f);
        }
        // The display's car's lead over the car behind it, when that car crossed the line (its own display object: shown with
        // the line or after it).
        if (lead_gap_steps_ >= 0 && lead_gap_steps_ < 200 && !(watched_ && flow.player_finished())) {
            h.event_gap = "-" + race::format_lap_time(std::llabs(lead_gap_ms_));
            h.event_gap_lead = true, h.event_gap_car = lead_gap_car_;
            h.event_gap_opacity = std::min(1.0f, float(lead_gap_steps_) / 9.0f) * window(lead_gap_steps_, 2.85f, 0.15f);
        }
        // A notice of the race's (RaceDisplay::vf19 0x3A2198 on the event display: hn_20R, 0x80C8C8C8, its seconds, fades of 0.15 s),
        // in a replay too.
        if (notice_time_ >= 0 && notice_time_ < 3.15) {
            h.event = notice_, h.event_gap.clear(), h.event_gap_opacity = 0, h.event_gap_car = -1, h.event_notice = true;
            h.event_opacity = std::min(1.0f, float(notice_time_) / 0.15f) * window(int(notice_time_ * 60), 3.0f, 0.15f);
        }
    }
    // A line of the race's text shown for three seconds (RaceDisplay::vf19 through 0x38BC98); its time.
    void post_notice(std::string text) { notice_ = std::move(text), notice_time_ = 0; }
    // Race steps since the display's car's last lap line came up (-1: none, or the last line was a test's or a machine test's).
    int lap_line_steps() const { return license_line_ms_ < 0 && machine_line_.empty() ? event_steps_ : -1; }
    void age_notice(double dt) {
        if (notice_time_ >= 0) notice_time_ += dt;
    }
    // Where the followed car is in a pit visit as the step shown has it (0x35BBD8: RaceWorld::pit_stage).
    int shown_pit_stage() const {
        const size_t f = focus() < world_->car_count() ? focus() : 0;
        if (replaying_) return replay_at_ < pit_history_.size() && f < pit_history_[replay_at_].size() ? pit_history_[replay_at_][f] : 0;
        return world_->pit_stage(f);
    }

    // B-spec's commands: the pace (-1 / +1, 1 .. 5), the overtake (on until it is asked off again: the
    // program's command handler 0x3F19E0 has no timer of its own), the display shown or hidden. They go to the computer drivers of the
    // player's car (RaceWorld::command).
    bool watched() const { return watched_; }
    bool bspec_overtaking() const { return overtake_steps_ > 0; }
    void bspec_pace(int step) { mail_.command = {4, u8(std::clamp(bspec_pace_ + step, 1, 5) - 1)}; }
    void bspec_overtake() { mail_.command = {5, u8(overtake_steps_ > 0 ? 0 : 1)}; }
    void pit_choose(u8 front, u8 rear, bool fuel) { mail_.pit = {1, front, rear, u8(fuel)}; }
    void stop_refuel() { mail_.pit = {2, 0xFF, 0xFF, 0}; }
    void bspec_display() { bspec_help_ = !bspec_help_; }

    // The next view: the car's three, or with ours.
    void next_view() {
        // B-spec's Cross: the course's cameras or the car's own, its nose (0x374618).
        if (watched_) {
            mount_ = mount_ == kTvView ? race::DriveCamera::kInCar : kTvView;
            view_cut_ = true, replay_camera_.reset();
            return;
        }
        using race::DriveCamera;
        std::vector<int> views(std::begin(DriveCamera::kViews), std::end(DriveCamera::kViews));
        if (gt3_road_) views.assign(std::begin(DriveCamera::kPrologueViews), std::end(DriveCamera::kPrologueViews));
        if (all_views_) {
            views = {DriveCamera::kInCar, DriveCamera::kInCarNoMirror, DriveCamera::kBumper, DriveCamera::kChase, DriveCamera::kFarChase, gt3_road_ ? DriveCamera::kHighChase : DriveCamera::kRoof};
            if (!replay_script_.records.empty()) views.push_back(kTvView);
        }
        size_t at = views.size() - 1;
        for (size_t i = 0; i < views.size(); ++i)
            if (views[i] == mount_) at = i;
        mount_ = views[(at + 1) % views.size()];
        if (mount_ == kTvView) replay_camera_.reset();
        view_cut_ = true;
    }
    // [cameras] race_views: the game's three views, or ours as well; in_car_shake.
    void set_view_options(bool all, bool shake) { all_views_ = all, camera_.set_shake(shake); }
    // Looking aside: the controller's left and right views, and a free right stick.
    void set_look(bool left, bool right, float x, float y) { camera_.set_sideways(left, right), camera_.set_stick(x, y); }

    // Where the shown frame is between the last two steps (0 .. 1), for the cars and the camera.
    void set_blend(float t) { blend_ = std::clamp(t, 0.0f, 1.0f); }

    // The course's TV cameras (a license test's results page shows the car from the trackside ❓ which
    // of the program's cameras is not read).
    void set_effect_settings(const race::ReplayEffectSettings& s) { effect_settings_ = s; }
    void set_lap_named(bool on) { lap_word_ = on; }
    void tv_view() {
        if (replay_script_.records.empty() || mount_ == kTvView) return;
        before_tv_ = mount_;
        mount_ = kTvView;
    }

    // (`stereo`: the race's own picture, which a VR headset may draw in stereo: race_vr.h.)
    void render(Ui& ui, const SDL_FRect& rect, bool look_back, bool stereo = false) {
        std::span<const race::CarState> cars = shown();
        const bool blend = blend_ < 1 && (!menu_scene_ || preview_) && prev_cars_.size() == cars.size() && !cars.empty();
        if (blend) {
            // A frame between two steps: the cars and the camera between their two places.
            blended_.resize(cars.size());
            for (size_t i = 0; i < cars.size(); ++i) blended_[i] = race::blend_states(prev_cars_[i], cars[i], blend_);
            cars = blended_;
        }
        // The racing views' screen settings; the replays' and the B-spec race's their own.
        const bool dive = diving() && tv_valid_;
        // (0x33F680: the camera manager's own colors, else the course's (Env0 bit 7, at most 235), else the screen settings.
        // Prologue's program has none of these: no screen settings, no reader of Env0 +0x980, no correction tables; its
        // picture is shown as drawn.)
        gt3r::render::DrawOptions::PostGrade grade;
        if (!(db_ && db_->prologue())) {
            grade = picture_settings(replaying_ || watched_).grade();
            if (const gt3r::race::SunParams& env = world_->course().env(); env.has_env && env.grade)
                grade = race::correction_grade(env.grade_g.data(), env.grade_black, env.grade_white, env.saturation, 235), grade.on = true;
        }
        gt3r::render::DrawOptions::PostGrade final_grade = dive ? dive_.grade(grade) : grade;
#if GT3R_XR
        if (const gt3r::xr::Session* x = app_->xr(); x && x->settings().filmic_tone)
            race::apply_filmic_tone(final_grade);
#endif
        world_->set_grade(final_grade);
        world_->set_trail(dive && effect_settings_.trail ? std::min(dive_.trail(), 0.8f) : 0.0f);
        race::ViewPose pose = current_pose(shown(), look_back);
        // (A cut is shown at once: two shots of one trackside camera stand too close together for blend_poses to tell.)
        if (blend && !view_cut_ && start_prev_.active() == start_camera_.active()) pose = race::blend_poses(previous_pose(look_back), pose, blend_);
        // A cut's dissolve: the last picture frozen at the cut, over the new one as it fades.
        world_->set_dissolve(snapshot_, dissolve_total_ > 0 ? float(dissolve_left_) / float(dissolve_total_) : 0.0f, replaying_ || menu_scene_ || mount_ == kTvView || start_camera_.active() || dissolve_total_ > 0);
        snapshot_ = false;
        world_->set_cars_hidden(menu_scene_ && guide_ == 1);
        // The passes of the views the player does not drive in (the race's play mode 1 .. 4).
        race::EffectView fx;
        fx.replay = replaying_ || watched_ || demonstrating() || menu_scene_;
        world_->set_effects(fx, effect_settings_);
        vr::RaceEyes eyes;
        const size_t f = std::min(focus(), cars.size() - 1);
        const race::CarVisual::ModCockpit& cockpit = world_->visual(f).mod_cockpit();
        const render::Mat4 car_body = world_->visual(f).body_matrix(cars[f]);
        const render::Vec3 body_origin{car_body.at(0, 3), car_body.at(1, 3), car_body.at(2, 3)};
        if (stereo && stereo_seat() && vr::race_eyes(*app_, pose, *stereo_seat(), cars[f], look_back || setup_.look_back, driver_x(), eyes,
                                                     cockpit.any() ? &cockpit : nullptr, body_origin)) {
            RaceWorld::VrCockpit vr_cockpit;
#if GT3R_XR
            if (const gt3r::xr::Session* x = app_->xr()) {
                const gt3r::xr::Settings& st = x->settings();
                vr_cockpit.inside_own_car = eyes.own_car;
                vr_cockpit.clear_windows = st.clear_windows;
                vr_cockpit.draw_default = (*stereo_seat() == race::VrSeat::InCar) && st.default_cockpit && !world_->is_open_top(f) && !cockpit.has_interior;
                if (vr_cockpit.draw_default) {
                    race::VrSeatOptions place;
                    // DefaultCockpit is part of the car body: always tilt with the car rather than floating level on hills/banking.
                    place.level_horizon = false;
                    if (cockpit.seat) {
                        const bool use_car_x = (st.seat_side == gt3r::xr::SeatSide::Car) ||
                                               (st.seat_side == gt3r::xr::SeatSide::Center && cockpit.has_interior);
                        const float seat_x = use_car_x ? (*cockpit.seat)[0] : st.seat(0).x;
                        place.seat = gt3r::render::Vec3{seat_x, (*cockpit.seat)[1] + st.seat_height, (*cockpit.seat)[2] - st.seat_forward};
                        if (cockpit.seat_in_body_frame) place.seat_origin = body_origin;
                    } else {
                        place.seat = st.seat(0);
                        if (st.seat_side == gt3r::xr::SeatSide::Car && driver_x()) place.seat.x = *driver_x();
                    }
                    vr_cockpit.seat_world = race::vr_seat_place(pose, *stereo_seat(), cars[f], false, place);
                }
            }
#endif
            vr_head_pose_ = eyes.head;
            vr_stereo_active_ = true;
            world_->render_eyes(ui, cars, eyes.head, eyes.reflection_view, eyes.eyes, f, pose.body_hidden && !eyes.own_car ? int(f) : -1,
                                eyes.hide_driver ? int(f) : -1, &vr_cockpit);
            vr::race_panel(*app_, ui); // (the display and the mirror below go on the panel in front)
        } else {
            vr_head_pose_.reset();
            vr_stereo_active_ = false;
            world_->render(ui, rect, cars, pose, focus(), pose.body_hidden ? int(focus()) : -1);
        }
        vr_race_2d_drawn_ = false;
        // A license test's end: the picture fades out and in round its staff coming out (race +0xCF54).
        if (const float b = replaying_ || menu_scene_ ? 1.0f : world_->license_brightness(); b < 1) {
            ui.fill(rect.x, rect.y, rect.w, rect.h, Color{0, 0, 0, u8(std::lround((1 - b) * 255))});
            vr_race_2d_drawn_ = true;
        }
        if (net_) label_cars(cars, pose, rect);
        // The in-car view's rear-view mirror at the top (❓ its place, (190, 18) 259 x 63 of the
        // 640 x 480 picture, measured on the original's in-car view): not in replays, demonstrations, under the results pages, the opening
        // shots (a standing start's or a rolling start's TV cameras), B-spec or looking back.
        race::ViewPose pit;
        if (show_mirror_ && mount_ == race::DriveCamera::kInCar && !camera_.aside() && !world_->pit_camera(focus(), pit) && !finish_view() && !replaying_ && !demonstrating() && !flow_.player_finished() && !menu_scene_ && !watched_ && !start_camera_.active() && !opening_tv() && !look_back && !setup_.look_back) {
            const SDL_FRect c = RaceHud::canvas(-1); // (at the top of a picture narrower than 4:3)
            const float k = c.h / 480.0f;
            world_->render_mirror(ui, {c.x + 190 * k, c.y + 18 * k, 259 * k, 63 * k}, cars, pose, 0, -1, race::kMirrorZoom);
            vr_race_2d_drawn_ = true;
        }
    }
    bool vr_race_2d_drawn() const { return vr_race_2d_drawn_; }
    bool vr_stereo_active() const { return vr_stereo_active_; }

    // Where the followed car's driver sits across it: its figure's seat (metres right of the centre line); none without a figure.
    std::optional<float> driver_x() const {
        const std::vector<race::posture::Cockpit>& seats = world_->visual(focus()).cockpits();
        if (seats.empty()) return std::nullopt;
        return seats[0].seat.x.host();
    }

    // How a VR headset's eyes sit in the race's view (race_vr.h): only the car's own views while the player drives; none for the
    // opening shots, the trackside and pit cameras, replays, demonstrations, the menus' scene, B-spec and a test's end.
    std::optional<race::VrSeat> stereo_seat() {
        race::ViewPose pit;
        if (replaying_ || demonstrating() || menu_scene_ || watched_ || start_camera_.active() || opening_tv() || finish_view() || mount_ == kTvView || world_->pit_camera(focus(), pit))
            return std::nullopt;
        return race::DriveCamera::in_car(mount_) ? race::VrSeat::InCar : race::DriveCamera::chase(mount_) ? race::VrSeat::Chase : race::VrSeat::OnCar;
    }

    // Where each car is in the picture (an online race's names): a point over its roof.
    void label_cars(std::span<const race::CarState> cars, const race::ViewPose& pose, const SDL_FRect& rect) {
        labels_.clear();
        const float ty = std::tan(pose.fovy(rect.w / std::max(rect.h, 1.0f)) * 0.5f), tx = ty * rect.w / std::max(rect.h, 1.0f);
        for (size_t i = 0; i < cars.size(); ++i) {
            OnlineRaceUi::Label l;
            l.car = i;
            const RVec v = pose.view.transform_point({cars[i].position.x, cars[i].position.y + 1.6f, cars[i].position.z});
            l.distance = -v.z;
            if (v.z < -1.0f && std::fabs(v.x) < -v.z * tx * 1.05f && std::fabs(v.y) < -v.z * ty) {
                l.x = rect.x + rect.w * 0.5f * (1 + v.x / (-v.z * tx)), l.y = rect.y + rect.h * 0.5f * (1 - v.y / (-v.z * ty));
                l.seen = true;
            }
            labels_.push_back(l);
        }
    }
    const std::vector<OnlineRaceUi::Label>& labels() const { return labels_; }

    // A license test's or mission's end by its rules (DynamicsConductorLicense::vf15 -> the judge 0x3F8D70,
    // docs/formats/race_flow.md "The license tests' rules"), each step from the start signal until the
    // player's car's run ends:
    // - a test of kind 1 ends when all four wheels are in the stopping box (triangles flagged bit 2, the
    //   wheel ground record's +0x33 bit 2 that 0x3F91F0 reads) and the car is slower than 0.2778 m/s (1 km/h), timed that
    //   share of a step in;
    // - it fails (no time) when every wheel on the ground is on a material off the course (but on the
    //   loose courses) or on the pit lane, on a wall hit or car hit over the test's limits, on a cone
    //   touched where the test counts none, or (kind 6) when the car leads the race;
    // - a test that counts cones ends, timed, when that many are knocked down.
    void judge_license() {
        if (flow_.hold_left() > 0 || flow_.player_finished()) return;
        if (setup_.conductor == race::Conductor::Mission) return; // (its virtuals 46 and 47 answer 0 and its hits are a race's, 0x35FCC8: nothing fails it)
        const race::CarState& c = world_->cars()[0];
        const race::LicenseRules& r = judge_.rules();
        if (gt3_road_ && flow_.steps_since_start() < 0) return;
        if (const std::optional<float> share = (r.kind == 1 || !r.any()) && stop_area_ ? race::stopped_in_box(c, release_) : std::nullopt) {
            flow_.finish_now(0, *share);
            license_failed_ = false;
            return;
        }
        // Prologue's courses (Gran Turismo 3's roads): the judge's own rules (its DynamicsConductorLicense is Gran Turismo 4's,
        // 0x3C1318 = 0x3F8D70, with its own rows: LicenseRules from them), its own surfaces and pit zone (license_prologue.h).
        if (gt3_road_) {
            // (the judge runs within the race's step: the cones it counts and the car's place are the last step's)
            const race::LicenseStep s = race::prologue::license_step(c, pit_zone_, setup_.course_kind, world_->car_mass(0), cones_met_);
            cones_met_ = world_->gadget_contacts(0);
            if (judge_.step(s) != race::LicenseFail::None) {
                LOG_INFO("Drive: the test failed (%s) at %.3f s",
                         judge_.fail() == race::LicenseFail::OffCourse ? "off the course" : judge_.fail() == race::LicenseFail::Hit ? "hit" : "judge",
                         double(flow_.time_ms()) / 1000);
                flow_.finish_now(0);
                license_failed_ = true, fail_orbit_deg_ = fail_orbit_prev_ = 0;
                return;
            }
            if (judge_.cones_done()) flow_.finish_now(0, 1); // (the clock + 50)
            // (0x3C1318's end: a lead held for the rules' seconds ends the run)
            judge_.count_time(graded_place_ == 1);
            if (judge_.seconds_left() == 0) flow_.finish_now(0, 1);
            return;
        }
        const race::LicenseStep s = race::license_step(c, [this](u8 m) { return world_->soft_material(m); }, setup_.course_kind, world_->car_mass(0), cones_met_);
        cones_met_ = world_->gadget_contacts(0); // (the cones move after the race's step: what they met is judged in the next)
        // A cone's contact is heard (kind 2, clash4) only while the test counts cones knocked down (the
        // rule block's +0x46 not 0: 0x350328 asks 0x35DF00).
        if (r.pylons > 0 && s.cones > 0)
            if (audio::RaceSound* sound = world_->sound()) sound->contact(0, 2, world_->gadget_impulse(0));
        if (judge_.step(s) != race::LicenseFail::None) {
            LOG_INFO("Drive: the test failed (kind %d: wall %.2f, car %.2f, cones %d, wheels off %d, pit %d) at %.3f s", int(judge_.fail()), double(s.wall_hit),
                     double(s.car_hit), s.cones, s.wheels_off, s.wheels_pit, double(flow_.time_ms()) / 1000);
            flow_.finish_now(0);
            license_failed_ = true, fail_orbit_deg_ = fail_orbit_prev_ = 0;
            return;
        }
        // Kind 6: the car may not lead (its place byte +0x5B3 at 1 fails, 0x3F8F00).
        if (r.kind == 6 && world_->car_count() > 1 && flow_.place(0) == 1) {
            LOG_INFO("Drive: the test failed (kind 6, leading) at %.3f s", double(flow_.time_ms()) / 1000);
            flow_.finish_now(0);
            license_failed_ = true, fail_orbit_deg_ = fail_orbit_prev_ = 0;
            return;
        }
        if (judge_.cones_done()) flow_.finish_now(0, 1); // (at the step's end: the clock + 50)
    }
    // A Gran Turismo 4 test over, by the judge (the stop in the box, a failure, the cones counted), its goal or the line
    // (0x3F8AB0 / 0x3F8980): the car's driver takes the player's car as the test asks (it stops, coasts down or drives on),
    // the computer's cars drive on (0x3F88E8). Prologue's: license_prologue.h.
    void end_test() {
        if (gt3_road_ || !is_license(setup_.sequence) || !flow_.player_finished() || run_ended_) return;
        run_ended_ = true;
        const int mode = license_end_mode();
        LOG_INFO("Drive: the test's end: the car %s (mode %d)", mode == 1 ? "coasts down" : mode == 2 ? "brakes to a stop" : "drives on", mode);
        world_->finish_car(0, true, mode);
        // A run ended with a time posts it to the display's lap line, the time alone for 3 s (0x3F8AB0 → RaceDisplayGeneralTimeEvent
        // 0x35E550, only when it has a time; ✔ the original's B-1 pass: "0'11.166" under the clock from the stop).
        if (!license_failed_) event_steps_ = 0, license_line_ms_ = flow_.run_ms(0), split_steps_ = -1;
    }
    s64 license_line_ms_ = -1; // the time a license test's end posted to the lap line (-1: a lap's)
    // A machine test at its goal (DynamicsConductorMachineTest::vf23 0x3F6C30): the car's top speed (car +0x6CC, the most of it
    // and the speed now), the car's driver takes it (0x343D78 with 1: it coasts down and stops); the 400 m and 1000 m tests post
    // the run's time to the lap line (0x35E550), the top speed test its top speed (0x35E7C0: the race entry's +0x3464, a
    // RaceDisplaySpeedEvent of the speed in the display's unit x 10, 0x472940, truncated, at most 9,999).
    void end_machine_test() {
        machine_speed_ = world_->car_max_speed(0);
        LOG_INFO("Drive: the machine test's goal: %lld ms, top speed %.2f km/h", (long long)flow_.run_ms(0), double(machine_speed_.host() * 3.6f));
        world_->finish_car(0, false, 1);
        event_steps_ = 0, split_steps_ = -1, license_line_ms_ = -1, machine_line_.clear();
        if (setup_.machine_test != 3) license_line_ms_ = flow_.run_ms(0);
        else machine_line_ = "speed";
    }
    std::string machine_line_; // the top speed test's line ("speed": made by the display's unit)
    gt3r::ee::F machine_speed_;
    gt3r::ee::F machine_speed() const { return machine_speed_; }
    // How the player's car's run ends as the test is over (race::license_end_mode, race::license_fail_mode).
    int license_end_mode() const {
        const race::LicenseRules& r = judge_.rules();
        const bool japan = release_ == sim::Release::Japan;
        if (!license_failed_) return race::license_end_mode(r, false, japan);
        return race::license_fail_mode(r, judge_.fail() != race::LicenseFail::None ? judge_.fail() : race::LicenseFail::Kind6, japan);
    }
    const race::LicenseJudge& license_judge() const { return judge_; }
    // A series' last race has its own jingles.
    void set_last_race(bool last) { last_race_ = last; }
    // A license test's result, once: its jingle.
    void license_sound(int grade) {
        if (std::exchange(license_sounded_, true)) return;
        if (audio::RaceSound* sound = world_->sound()) sound->license_result(grade);
    }
    bool license_failed() const { return license_failed_; }
    int graded_place() const { return graded_place_; }

    // A license test on a road whose goal distance (Gran Turismo 3's road header +0x1C, Prologue's courses) lies inside the
    // lap and that has no stopping box: the test ends where the lap's progress crosses it after the line (the line counter
    // at least 1), the time taken that share of the step (Gran Turismo 3's section test; ❓ Prologue's own judge not read:
    // its test 2 on L_fisco6, 203 m from the line, has the gold time 0'12.180).
    void judge_goal() {
        if (goal_v_ <= 0 || stop_area_ || flow_.steps_since_start() < 0 || flow_.player_finished()) return;
        const float v = world_->cars()[0].course_v;
        // (on the test's last lap: lesson 1 runs two, RACE +0x29)
        const int last = std::max(1, setup_.laps);
        if (flow_.car(0).counter >= last && goal_prev_ >= 0 && goal_prev_ < goal_v_ && goal_v_ <= v && v - goal_prev_ < 100)
        {
            flow_.finish_now(0, (goal_v_ - goal_prev_) / std::max(v - goal_prev_, 1e-4f));
            LOG_INFO("Drive: the license test's goal at %.1f m: %.3f s", double(goal_v_), double(flow_.car(0).finish_units) / 3000.0);
        }
        goal_prev_ = flow_.car(0).counter >= 1 ? v : -1;
    }

    // The wrong-way sign (0x3C0878, 0x3C0038): up while the player's car goes back along the course over 5 km/h, touching nothing;
    // down when it goes on, or under 3 km/h.
    void step_wrong_way(bool driven) {
        const race::CarState& c = world_->cars()[0];
        const float half = world_->lap_length() * 0.5f, was = wrong_prev_, now = c.course_v;
        wrong_prev_ = now;
        if (was < 0 || flow_.holding()) return;
        const bool back = was <= now ? now - was > half : was - now < half;
        const float v = std::sqrt(c.velocity.x * c.velocity.x + c.velocity.y * c.velocity.y + c.velocity.z * c.velocity.z);
        if (!back || v < 0.8333333f) wrong_way_ = false;
        else if (v > 1.3888888f && c.contact_kind == 0 && !driven && !flow_.player_finished() && !handing_over()) wrong_way_ = true;
    }
    bool wrong_way() const { return wrong_way_; }

    // Before a step: the cars and the cameras as they are, for the frames shown before the next.
    void keep_previous() {
        const std::span<const race::CarState> now = shown();
        prev_cars_.assign(now.begin(), now.end());
        camera_prev_ = camera_, start_prev_ = start_camera_;
        tv_prev_ = tv_pose_, tv_prev_valid_ = tv_valid_;
        fail_orbit_prev_ = fail_orbit_deg_;
        view_cut_ = false;
    }
    // The camera at the last step but one (its cameras as they were then, on the cars as they were).
    race::ViewPose previous_pose(bool look_back) {
        std::swap(camera_, camera_prev_), std::swap(start_camera_, start_prev_), std::swap(tv_pose_, tv_prev_), std::swap(tv_valid_, tv_prev_valid_);
        std::swap(fail_orbit_deg_, fail_orbit_prev_);
        before_ = true;
        const race::ViewPose p = current_pose(prev_cars_, look_back);
        before_ = false;
        std::swap(camera_, camera_prev_), std::swap(start_camera_, start_prev_), std::swap(tv_pose_, tv_prev_), std::swap(tv_valid_, tv_prev_valid_);
        std::swap(fail_orbit_deg_, fail_orbit_prev_);
        return p;
    }

    // The player's car's metres to the line before its first crossing (for the log).
    float to_line_raw() const {
        const race::CarState& c = world_->cars()[0];
        const float len = world_->lap_length();
        return len > 0 && c.course_v > len * 0.5f ? len - c.course_v : 0.0f;
    }
    bool opening_was_ = false;
    // A rolling start: the player's car's metres to the line before it takes it (-1: none, or past it).
    float to_line() const {
        if (!handing_over() || setup_.skip > 0) return -1;
        const race::CarState& c = world_->cars()[0];
        const float len = world_->lap_length();
        if (!(len > 0)) return -1;
        return c.course_v > len * 0.5f ? len - c.course_v : (c.lap < 0 ? len - c.course_v : 0.0f);
    }
    // A rolling start's opening: the course's TV cameras show the field while the followed car is held to the
    // start's pace, more than 3 s at the start's speed short of the line (the camera manager's state 4 from
    // 0x3FD620, which asks the car's pace 0x3F7880); then the race's own view. ✔ The original's Tsukuba start:
    // the player's view about 1.5 s after the clock starts and 4.2 s before he takes the line.
    bool opening_tv() const {
        if (handing_over() && setup_.skip <= 0)
            if (const std::optional<bool> held = world_->held_to_pace(0)) return *held;
        return setup_.start_speed > 0 && setup_.start_kind != 3 && to_line() > 3 * setup_.start_speed;
    }
    // A race of A-spec points (0x39C4C8: the single race, the missions, Gran Turismo mode's events, with other cars), and the
    // points taken in it (0x3C1220): the race's when the player leads at its end and the B-spec driver drove none of it
    // (SCPS-17001 v1.05's 0x3BA528: whoever drove; its cars keep no B-spec distance).
    bool aspec_race() const {
        // (the race's mode, vf42: 1, 10, 13 and 14; a championship's Free Qualify is a free practice, mode 12)
        return world_->car_count() > 1 && !setup_.qualify && (setup_.sequence == "single_race" || setup_.sequence == "mission" || setup_.sequence == "solo_event" || setup_.sequence == "championship");
    }
    int aspec_taken() const {
        return aspec_race() && flow_.player_finished() && flow_.place(0) == 1 && (bspec_distance_ <= 0 || release_ == sim::Release::Japan) ? world_->aspec_points(setup_.sequence == "mission") : 0;
    }

    // A rolling start before the player's car takes the line: it is driven for him.
    bool handing_over() const {
        if (replaying_ || menu_scene_ || flow_.steps_since_start() >= 0) return false;
        if (world_->simulated() && world_->computer_drivers() && !world_->course().road().gtrw) return world_->rolling(0);
        return flow_.setup().start == race::StartType::Rolling;
    }

    // The replay cameras' shot this step (once a step: their dampers and springs move a step at a
    // time); a cut with a dissolve starts it. They run on under the car's own cameras in a replay, whose
    // view their cuts leave alone: the camera still moves between steps with the cars, and no dissolve.
    void step_tv(const race::CarState& car, size_t index = 0) {
        const render::Mat4 body = world_->visual(index).body_matrix(car);
        tv_valid_ = replay_camera_.pose(replay_script_, car, body, tv_pose_, [&](const render::Mat4& view) { return world_->nearest_depth(index, car, view); });
        const bool shown = !(viewing() && view_.ride_on());
        view_cut_ = view_cut_ || (shown && (replay_camera_.cut() || tv_valid_ != tv_prev_valid_));
        if (const float d = replay_camera_.cut_dissolve(); d > 0 && shown) begin_dissolve(int(std::lround(d * 60)));
        step_dissolve();
        // GT4R_LENS_LOG=<n>: the replay camera's place and lens every n steps.
        if (const char* every = SDL_getenv("GT4R_LENS_LOG"); every && std::atoi(every) > 0 && tv_valid_ && ++lens_steps_ % size_t(std::atoi(every)) == 0)
            LOG_INFO("Drive: lens at d %.1f: %.2f degrees, eye (%.1f, %.1f, %.1f), car (%.1f, %.1f), focus %.2f f/%.1f%s%s, record %.1f", double(car.course_v), double(tv_pose_.fov) * 57.29578, double(tv_pose_.eye.x),
                     double(tv_pose_.eye.y), double(tv_pose_.eye.z), double(car.position.x), double(car.position.z), double(tv_pose_.focus), double(tv_pose_.f_number),
                     tv_pose_.depth_of_field ? " dof" : "", tv_pose_.haze ? " haze" : "", replay_camera_.record() ? double(replay_camera_.record()->start) : -1.0);
    }
    void begin_dissolve(int steps) {
        if (steps <= 0) return;
        snapshot_ = true;
        dissolve_total_ = dissolve_left_ = steps;
    }
    void step_dissolve() {
        if (dissolve_left_ > 0 && !snapshot_) --dissolve_left_;
        if (dissolve_left_ == 0) dissolve_total_ = 0;
    }

    // A Gran Turismo 4 test failed by its rules: CameraFinishType1 (0x37CC58 starts it at 0 degrees, 0x37CCA8 steps it): 4 m from
    // the car's drawn point, 30 degrees above it, turning about it half a degree a step from the course's +z, a lens of 65 degrees.
    // The results page puts it on (0x3E1E10 → 0x3E1FB0 → 0x3720A0, mode 6) on event 10 with the result word not 0: the rule
    // failure's end (0x3F8980 sets it to -1), not a slow finish's.
    bool license_fail_view() const { return !gt3_road_ && is_license(setup_.sequence) && license_failed_ && flow_.player_finished() && !replaying_ && !menu_scene_; }
    race::ViewPose fail_orbit_pose(const race::CarState& me) const {
        race::ViewPose p;
        const RVec c{me.position.x, me.position.y, me.position.z};
        constexpr float kDeg = 3.14159265f / 180;
        p.view = render::translate({0, 0, -4}) * render::rotate_x(30 * kDeg) * render::rotate_y(fail_orbit_deg_ * kDeg) * render::translate(c * -1.0f);
        p.eye = c + render::rotate_y(-fail_orbit_deg_ * kDeg).transform_point(render::rotate_x(-30 * kDeg).transform_point({0, 0, 4}));
        p.fov = 65 * kDeg;
        return p;
    }
    float fail_orbit_deg_ = 0, fail_orbit_prev_ = 0;

    // Prologue's license test ended: the camera circles the car (race/start_camera_prologue.h).
    bool finish_view() const { return gt3_road_ && finish_camera_.distance > 0 && is_license(setup_.sequence) && flow_.player_finished() && !replaying_ && !menu_scene_; }

    // The camera now: the opening shots, the replay cameras, or the car's view.
    race::ViewPose current_pose(std::span<const race::CarState> cars, bool look_back) {
        const size_t f = focus() < cars.size() ? focus() : 0;
        const race::CarState& me = cars[f];
        const render::Mat4 body = world_->visual(f).body_matrix(me);
        race::ViewPose pose;
        const int view = viewing() && view_.ride_on() ? view_.mount()
                         : replaying_ || demonstrating() || (menu_scene_ && preview_ && guide_ != 1) || (!menu_scene_ && opening_tv()) ? kTvView
                                                                                                                                : mount_;
        bool posed = menu_scene_ && (!preview_ || guide_ == 1) && scenic_.pose(pose);
        // (A scenic shot too is focused on the screen's car, behind it or not: 0x37C800.)
        if (posed && pose.depth_of_field) pose.focus = std::max(std::clamp(world_->nearest_depth(f, me, pose.view) + 0.7f, 0.001f, 100000.0f), race::least_focus(pose.fov * 57.29578f));
        // (Cross leaves a replay's start shots for the car's own cameras: 0x374630.)
        posed = posed || (start_camera_.active() && !(viewing() && view_.ride_on()) && start_camera_.pose(pose, &body, grid_place(f)));
        // A license test's staff at the stopping place: their own cameras (RaceLicense virtual 139, 0x4096F8); a test failed by
        // its rules: the camera circling the car.
        if (!posed && !replaying_ && !menu_scene_) posed = world_->license_camera(pose, before_);
        if (!posed && license_fail_view()) pose = fail_orbit_pose(me), posed = true;
        // The replay cameras' shot for the car; the chase view where the script has none.
        if (!posed && finish_view()) posed = finish_camera_.pose(RVec{me.position.x, me.position.y, me.position.z}, pose);
        if (!posed && view == kTvView && tv_valid_) pose = tv_pose_, posed = true;
        // The pit's own camera from the car's nearing its box until it has left it.
        if (!posed && !replaying_ && !menu_scene_) posed = world_->pit_camera(f, pose, before_);
        // Prologue's shots: a lens of A degrees shows 10 / 7 of the width ours does (✔ against the original's start, grid page and
        // trackside shots at Tsukuba: 1.43; 4/3 x 480/448, the angle up its 448 lines).
        if (posed && gt3_road_) pose.fov = 2 * std::atan(std::tan(pose.fov * 0.5f) * 10 / 7);
        // Gran Turismo 4's lenses are the program's angles; a camera other than a car's places moves its near plane by its angle.
        if (posed && !gt3_road_) {
            if (!pose.on_board) pose.near = race::lens_near(pose.fov);
            pose.fov = race::shown_angle(pose.fov);
        }
        if (!posed) {
            int mount = view == kTvView ? race::DriveCamera::kChase : view;
            const std::vector<race::CameraMount>& mounts = world_->visual(f).mounts();
            const bool own = viewing() && view_.ride_on();
            const bool high = mount == race::DriveCamera::kHighChase; // (at no place of the car's)
            if (own && mount != race::DriveCamera::kChase && !high && (size_t(mount) >= mounts.size() || mounts[size_t(mount)].flags == 0)) mount = race::DriveCamera::kInCar; // (a place the car does not have)
            pose = camera_.pose(me, body, mounts, mount, own ? view_.look_back() : look_back || setup_.look_back);
            if (!gt3_road_ && !race::DriveCamera::chase(mount) && !race::DriveCamera::in_car(mount)) pose.fov = race::shown_angle(pose.fov);
        }
        if (setup_.eye) {
            const std::array<float, 9>& e = *setup_.eye;
            pose.eye = {e[0], e[1], e[2]};
            pose.view = render::look_at(pose.eye, {e[3], e[4], e[5]}, {e[6], e[7], e[8]});
        }
        return pose;
    }

    // ---- The free photo mode (app/race_free_photo.h): what it asks of the race. Its past: the cars of the last steps shown
    // (shown_past_, a second's, the newest the step shown now), live or in a replay.
    void note_shown_step() {
        const std::span<const race::CarState> now = shown();
        std::vector<race::CarState> cars;
        if (shown_past_.size() > 60) cars = std::move(shown_past_.front()), shown_past_.pop_front(); // (no allocation once full)
        cars.assign(now.begin(), now.end());
        shown_past_.push_back(std::move(cars));
    }
    // The past's last step when it is the step shown (none: no past, or another step shown since).
    std::optional<size_t> free_photo_step() const {
        const std::span<const race::CarState> now = shown();
        if (shown_past_.empty() || shown_past_.back().size() != now.size() || now.empty()) return std::nullopt;
        const race::CarState& a = shown_past_.back()[0];
        if (a.position.x != now[0].position.x || a.position.y != now[0].position.y || a.position.z != now[0].position.z) return std::nullopt;
        return shown_past_.size() - 1;
    }
    // How far back the past reaches, steps.
    float free_photo_earliest() const {
        const std::optional<size_t> s = free_photo_step();
        return s ? -float(*s) : 0.0f;
    }
    // Car `car` `t` steps from the step shown (the steps' states between them).
    race::CarState free_photo_car(size_t car, float t) const {
        const std::span<const race::CarState> now = shown();
        const std::optional<size_t> s = free_photo_step();
        if (!s || t >= 0) return now[car];
        const float at = float(*s) + std::max(t, -float(*s));
        const size_t i0 = size_t(std::floor(at)), i1 = std::min(i0 + 1, *s);
        if (car >= shown_past_[i0].size() || car >= shown_past_[i1].size()) return now[car];
        return race::blend_states(shown_past_[i0][car], shown_past_[i1][car], at - float(i0));
    }
    std::span<const race::CarState> free_photo_cars(float t) {
        const std::span<const race::CarState> now = shown();
        if (t >= 0 || !free_photo_step()) return now;
        free_blend_.resize(now.size());
        for (size_t i = 0; i < now.size(); ++i) free_blend_[i] = free_photo_car(i, t);
        return free_blend_;
    }
    // Where the ray from `o` along unit `d` first meets car `f`'s body (its opaque triangles), within `max`.
    std::optional<float> car_body_hit(size_t f, const race::CarState& st, const RVec& o, const RVec& d, float max) const {
        const race::CarVisual& v = world_->visual(f);
        if (v.occluder().empty()) return std::nullopt;
        const render::Mat4 body = v.body_matrix(st);
        const RVec at = body.transform_point({0, 0, 0}), rel = at - o;
        const float along = render::dot(rel, d);
        const float reach = render::length(v.bounds_max() - v.bounds_min()) + 1; // (a car well off the ray: not tested)
        if (along < -reach || along > max + reach || render::length(rel - d * along) > reach) return std::nullopt;
        const render::Mat4 to_body = render::inverse(body);
        const RVec a = to_body.transform_point(o), b = to_body.transform_point(o + d * max);
        const float len = render::length(b - a);
        if (len < 1e-6f) return std::nullopt;
        const float t = v.occluder().nearest(a, (b - a) * (1.0f / len), len);
        if (t >= len) return std::nullopt;
        return max * t / len;
    }
    RaceFreePhoto::Race free_photo_race() {
        RaceFreePhoto::Race r;
        r.world = world_.get();
        r.followed = int(focus() < shown().size() ? focus() : 0);
        r.earliest = free_photo_earliest();
        r.draw = [this, moment = world_->animations()](Ui& ui, const SDL_FRect& rect, const race::ViewPose& pose, const RaceWorld::Lens& lens, float t, int opened) {
            auto grade = picture_settings(true).grade();
            if (const gt3r::race::SunParams& env = world_->course().env(); env.has_env && env.grade)
                grade = race::correction_grade(env.grade_g.data(), env.grade_black, env.grade_white, env.saturation, 235), grade.on = true;
#if GT3R_XR
            if (const gt3r::xr::Session* x = app_->xr(); x && x->settings().filmic_tone)
                race::apply_filmic_tone(grade);
#endif
            world_->set_grade(grade);
            world_->set_trail(0);
            world_->set_dissolve(false, 0, false);
            race::EffectView fx;
            fx.replay = true;
            world_->set_effects(fx, effect_settings_);
            world_->set_lens(lens);
            world_->set_animations(moment);
            world_->animate_on(opened, free_photo_cars(0));
            world_->render(ui, rect, free_photo_cars(t), pose, focus(), -1);
            world_->set_animations(moment); // (the moment's again: the race goes on from there)
            world_->set_lens(std::nullopt);
        };
        r.car_matrix = [this](int car, float t) {
            const size_t c = size_t(std::max(car, 0)) < shown().size() ? size_t(std::max(car, 0)) : 0;
            return world_->visual(c).body_matrix(free_photo_car(c, t));
        };
        r.hit = [this](const RVec& o, const RVec& d, float max) -> std::optional<std::pair<float, int>> {
            const gt3r::race::Occluder& occ = world_->course().occluder();
            float best = occ.empty() ? max : occ.nearest(o, d, max);
            int car = -1;
            const std::span<const race::CarState> cars = shown();
            for (size_t i = 0; i < cars.size() && i < world_->car_count(); ++i)
                if (const std::optional<float> t = car_body_hit(i, cars[i], o, d, best); t && *t < best) best = *t, car = int(i);
            if (best >= max) return std::nullopt;
            return std::pair<float, int>{best, car};
        };
        const course::Runway* road = &world_->course().road();
        r.ground = [road](float x, float z, float from) -> std::optional<float> {
            float y = 0;
            return road->height_at(x, z, from, y) ? std::optional<float>(y) : std::nullopt;
        };
        return r;
    }
    race::ViewPose free_photo_from() { return current_pose(shown(), false); }

    // ---- The photo pause (app/race_photo.h): what it asks of the race.

    // The followed car's box corner `i` (0 .. 7) in course space, its height and length grown by `up`, `low` and `ahead`.
    RVec photo_corner(size_t f, const race::CarState& me, int i, float up = 1, float low = 0, float ahead = 1) const {
        const race::CarVisual& v = world_->visual(f);
        const render::Mat4 body = v.body_matrix(me);
        const float x = i & 1 ? v.bounds_max().x : v.bounds_min().x, y = i & 2 ? v.bounds_max().y * up : -v.bounds_max().y * low;
        const float z = i & 4 ? v.bounds_min().z * ahead : v.bounds_max().z;
        return body.transform_point({x, y, z});
    }
    // The camera list's makings as the pause opens (0x375C08 -> 0x3FFD10): the followed car, the camera shown, the roadside points
    // that serve the car's stretch of the lap (0x3FDC50: their stretch covers its distance, at most 63).
    race::photo::ShotScene photo_scene(u32 seed) {
        race::photo::ShotScene s;
        const std::span<const race::CarState> cars = shown();
        const size_t f = focus() < cars.size() ? focus() : 0;
        const race::CarState& me = cars[f];
        const race::CarVisual& v = world_->visual(f);
        const render::Mat4 body = v.body_matrix(me);
        s.car = {me.position.x, me.position.y, me.position.z};
        const RVec o = body.transform_point({0, 0, 0});
        RVec right = body.transform_point({1, 0, 0}) - o, back = body.transform_point({0, 0, 1}) - o;
        right.y = back.y = 0;
        if (render::length(right) > 1e-4f) s.right = right * (1 / render::length(right));
        if (render::length(back) > 1e-4f) s.back = back * (1 / render::length(back));
        s.half_width = (v.bounds_max().x - v.bounds_min().x) * 0.5f, s.front = -v.bounds_min().z, s.rear = v.bounds_max().z;
        const race::ViewPose pose = current_pose(cars, false);
        s.eye = pose.eye, s.view = pose.view;
        // (the program's angle of the shot: shown_angle's inverse)
        s.lens = 2 * std::atan(std::tan(pose.fov * 0.5f) * (293.1175f / 426.6667f));
        if (!replay_script_.points.empty()) {
            const float d = replay_script_.distance(me.lap + 1, me.course_v), period = replay_script_.period();
            for (const race::ReplayPoint& p : replay_script_.points) {
                bool covers = p.start <= d && d < p.end;
                for (int k = -1; !covers && period > 0 && k <= 1; k += 2) covers = p.start <= d + float(k) * period && d + float(k) * period < p.end;
                if (covers && s.points.size() < 63) s.points.push_back({p.kind, p.at});
            }
        }
        const course::Runway* road = &world_->course().road();
        s.ground = [road](float x, float z, float from, float& y) { return road->height_at(x, z, from, y); };
        const gt3r::race::Occluder* occ = &world_->course().occluder();
        s.clear = [occ](const RVec& from, const RVec& to) {
            if (occ->empty() || !occ->segment_blocked(from, to)) return to;
            float lo = 0, hi = 1;
            for (int i = 0; i < 20; ++i) {
                const float mid = (lo + hi) * 0.5f;
                (occ->segment_blocked(from, from + (to - from) * mid) ? hi : lo) = mid;
            }
            const float len = render::length(to - from);
            return from + (to - from) * std::max(0.0f, lo - (len > 0 ? 0.15f / len : 0.0f));
        };
        s.seed = seed;
        return s;
    }
    // The race through the photo camera: `ahead` of a step on, the cars between this step's states and the next's (a replay).
    void draw_photo(Ui& ui, const SDL_FRect& rect, const race::ViewPose& pose, const RaceWorld::Lens* lens, const render::DrawOptions::PostGrade& grade, float ahead) {
        std::span<const race::CarState> cars = shown();
        if (ahead > 0 && replaying_ && replay_at_ + 1 < history_.size() && history_[replay_at_ + 1].size() == cars.size()) {
            blended_.resize(cars.size());
            for (size_t i = 0; i < cars.size(); ++i) blended_[i] = race::blend_states(history_[replay_at_][i], history_[replay_at_ + 1][i], std::min(ahead, 1.0f));
            cars = blended_;
        }
        world_->set_grade(grade);
        world_->set_trail(0);
        world_->set_dissolve(false, 0, false);
        world_->set_lens(lens ? std::optional<RaceWorld::Lens>(*lens) : std::nullopt);
        world_->render(ui, rect, cars, pose, focus(), -1);
        world_->set_lens(std::nullopt);
    }
    // What the finder's middle shows (the manual focus): the scenery along the view, or the followed car's box before it.
    float photo_middle_depth(const RVec& eye, const render::Mat4& view) const {
        const RVec ahead{-view.at(2, 0), -view.at(2, 1), -view.at(2, 2)};
        float near = 0, far = 500;
        const gt3r::race::Occluder& o = world_->course().occluder();
        if (!o.empty() && o.segment_blocked(eye, eye + ahead * far))
            for (int i = 0; i < 24; ++i) {
                const float mid = (near + far) * 0.5f;
                (o.segment_blocked(eye, eye + ahead * mid) ? far : near) = mid;
            }
        const std::span<const race::CarState> cars = shown();
        const size_t f = focus() < cars.size() ? focus() : 0;
        const race::CarVisual& v = world_->visual(f);
        const render::Mat4 body = v.body_matrix(cars[f]);
        const RVec at = body.transform_point({0, 0, 0});
        const RVec ax[3] = {body.transform_point({1, 0, 0}) - at, body.transform_point({0, 1, 0}) - at, body.transform_point({0, 0, 1}) - at};
        const float lo[3] = {v.bounds_min().x, 0, v.bounds_min().z}, hi[3] = {v.bounds_max().x, v.bounds_max().y, v.bounds_max().z};
        float t0 = 0, t1 = far;
        const RVec d = eye - at;
        for (int k = 0; k < 3; ++k) {
            const float p = render::dot(d, ax[k]), q = render::dot(ahead, ax[k]);
            if (std::fabs(q) < 1e-5f) {
                if (p < lo[k] || p > hi[k]) t1 = -1;
                continue;
            }
            float a = (lo[k] - p) / q, e = (hi[k] - p) / q;
            if (a > e) std::swap(a, e);
            t0 = std::max(t0, a), t1 = std::min(t1, e);
        }
        return t0 <= t1 && t1 > 0 ? std::max(t0, 0.1f) : far;
    }
    // Where course space is carried by the followed car from the step shown to the next (a replay's): L1 + Cross's recomposing.
    std::optional<render::Mat4> photo_car_motion() const {
        if (!replaying_ || replay_at_ + 1 >= history_.size()) return std::nullopt;
        const size_t f = focus() < history_[replay_at_].size() ? focus() : 0;
        if (f >= history_[replay_at_ + 1].size()) return std::nullopt;
        const race::CarVisual& v = world_->visual(f);
        return v.body_matrix(history_[replay_at_ + 1][f]) * render::inverse(v.body_matrix(history_[replay_at_][f]));
    }
    // Whether a point is in the followed car's box grown by `margin` (0x3FDD60: across and along, and up from its floor).
    bool photo_in_car(const RVec& point, float margin) const {
        const std::span<const race::CarState> cars = shown();
        const size_t f = focus() < cars.size() ? focus() : 0;
        const race::CarVisual& v = world_->visual(f);
        const render::Mat4 body = v.body_matrix(cars[f]);
        const RVec o = body.transform_point({0, 0, 0});
        const RVec d = point - o;
        const RVec ax[3] = {body.transform_point({1, 0, 0}) - o, body.transform_point({0, 1, 0}) - o, body.transform_point({0, 0, 1}) - o};
        const float lo[3] = {v.bounds_min().x - margin, std::min(0.0f, v.bounds_min().y), v.bounds_min().z - margin};
        const float hi[3] = {v.bounds_max().x + margin, v.bounds_max().y + margin, v.bounds_max().z + margin};
        for (int k = 0; k < 3; ++k) {
            const float len = render::length(ax[k]), p = len > 0 ? render::dot(d, ax[k]) / (len * len) : 0;
            if (p < lo[k] || p > hi[k]) return false;
        }
        return true;
    }
    // The focus on the followed car by itself (0x3FD3D8): where its nearest point blurs by 1/960 of the picture (photo::auto_focus).
    std::optional<float> photo_car_focus(const render::Mat4& view, float f_number, float fov_degrees) const {
        const std::span<const race::CarState> cars = shown();
        const size_t f = focus() < cars.size() ? focus() : 0;
        const float nearest = world_->nearest_depth(f, cars[f], view);
        if (!(nearest > 0)) return std::nullopt;
        return std::max(photo::auto_focus(std::max(nearest, 0.1f), f_number, 1.0f / std::tan(fov_degrees * 0.5f * 3.14159274f / 180.0f)), 0.1f);
    }
    // Where the followed car is in the photo (0x3785D0): its box a little longer and taller, in -1 .. 1; none out of the picture.
    std::optional<menu::JpegPicture::Focus> photo_car_frame(const render::Mat4& view, float px, float py) const {
        const std::span<const race::CarState> cars = shown();
        const size_t f = focus() < cars.size() ? focus() : 0;
        float x0 = 10, x1 = -10, y0 = 10, y1 = -10;
        for (int i = 0; i < 8; ++i) {
            const RVec e = view.transform_point(photo_corner(f, cars[f], i, 1.4f, 0.15f, 1.6f));
            const float w = -e.z;
            float x = e.x * px, y = e.y * py;
            if (w < 0.001f) x = x < 0 ? -1.0f : x > 0 ? 1.0f : x, y = y < 0 ? -1.0f : y > 0 ? 1.0f : y;
            else x /= w, y /= w;
            x = std::clamp(x, -10.0f, 10.0f), y = std::clamp(y, -10.0f, 10.0f);
            x0 = std::min(x0, x), x1 = std::max(x1, x), y0 = std::min(y0, y), y1 = std::max(y1, y);
        }
        auto outside = [](float lo, float hi) { return hi <= -1 || 1 <= lo; };
        if (outside(x0, x1) || outside(y0, y1)) return std::nullopt;
        menu::JpegPicture::Focus r;
        r.x0 = std::max(x0, -1.0f), r.x1 = std::min(x1, 1.0f), r.y0 = std::max(y0, -1.0f), r.y1 = std::min(y1, 1.0f);
        r.x = (r.x0 + r.x1) * 0.5f, r.y = (r.y0 + r.y1) * 0.5f;
        return r;
    }
    // The race's part of a film (0x33A2A0, 0x33A018): the course, the race's kind, its cars (label, paint set and number), each
    // frame's cars as the car models' sponsors give them (the step shown's, the next's). `paint_set`: a car's paints' label.
    void photo_film(photo::film::Film& f, const std::string& kind, const std::function<std::string(const std::string&)>& paint_set) const {
        f.course = world_->setup().course, f.kind = kind;
        f.cars.clear();
        for (size_t i = 0; i < world_->car_count() && i < world_->setup().entries.size(); ++i) {
            const auto& e = world_->setup().entries[i];
            photo::film::Car c;
            c.label = e.label, c.paint = paint_set(e.label), c.b = u8(e.paint);
            f.cars.push_back(std::move(c));
        }
        const std::span<const race::CarState> now = shown();
        const std::span<const race::CarState> next =
            replaying_ && replay_at_ + 1 < history_.size() && history_[replay_at_ + 1].size() == now.size() ? std::span<const race::CarState>(history_[replay_at_ + 1]) : now;
        for (size_t k = 0; k < f.frames.size() && k < 2; ++k) {
            photo::film::Frame& fr = f.frames[k];
            fr.cars.clear();
            for (size_t i = 0; i < f.cars.size() && i < now.size(); ++i) {
                photo::film::CarFrame c;
                c.params = k == 0 ? photo::film::params_of(now[i]) : photo::film::params_of(next[i], &now[i]);
                // The driver's and the co-driver's figures in course space, about the figure's place (DRVR / NAVI).
                const race::CarState& st = k == 0 ? now[i] : next[i];
                for (size_t seat = 0; seat < 2; ++seat)
                    if (const std::optional<race::posture::Skeleton> sk = world_->driver_skeleton(i, seat))
                        (seat ? c.navigator : c.driver) = photo::film::figure_payload(*sk, c.params.ground_at, st.right, st.up, st.forward);
                if (k == 1) c.skids = Bytes{0, 0, 0}; // (SMOK: none kept here)
                fr.cars.push_back(std::move(c));
            }
        }
        // The last frame's cones and boards (GDGT) and particle emitters (PTCL), as the original writes them after the cars.
        if (!f.frames.empty()) {
            std::vector<photo::film::GadgetSlot> slots(photo::film::kGadgetSlots);
            const std::vector<race::GadgetBodies::Body>& bodies = world_->gadget_bodies().bodies();
            for (size_t i = 0; i < bodies.size() && i < slots.size(); ++i) {
                const race::GadgetBodies::Body& b = bodies[i];
                photo::film::GadgetSlot& g = slots[i];
                g.used = !b.removed;
                g.moving = std::count(b.contact.begin(), b.contact.end(), u8(2)) < 3;
                g.kind = u8(b.kind), g.angles = b.angles, g.pos = {b.pos.x, b.pos.y, b.pos.z};
            }
            f.frames.back().gadgets = photo::film::gadgets_payload(slots);
            // (no emitter written: the race's smoke is drawn by the shared engine, not by the program's emitters)
            f.frames.back().particles = photo::film::no_particles();
        }
    }
    // The followed car's label and the course's file (the photo's record on the card).
    std::string photo_car_label() const {
        const size_t f = focus() < world_->car_count() ? focus() : 0;
        return world_->setup().entries.size() > f ? world_->setup().entries[f].label : std::string();
    }

    // A car's gap behind the leader now (ms): the time since the leader was where it is (❓ the program's
    // gap is not read); 0 for the leader, -1 before the start.
    s64 gap_ms(size_t car) const {
        const std::vector<size_t>& order = flow_.order();
        if (order.empty() || car >= run_dist_.size() || run_dist_[car].empty()) return -1;
        const std::vector<float>& lead = run_dist_[order[0]];
        const float d = run_dist_[car].back();
        const auto it = std::lower_bound(lead.begin(), lead.end(), d);
        const s64 steps = s64(lead.size()) - s64(it - lead.begin());
        return std::max<s64>(0, steps) * 1000 / 60;
    }
    int bspec_pace() const { return bspec_pace_; }
    int grid_place(size_t car) const { return car < world_->car_count() ? world_->setup().entries[car].grid_place : 0; }
    size_t focused() const { return focus(); }
    // The car the race display shows: the one the views follow in B-spec (Select Car) and in a replay (the camera's target,
    // RaceDisplay +0x2E), else the player's.
    size_t display_car() const { return (watched_ || replaying_) && !menu_scene_ ? std::min(focus(), world_->car_count() - 1) : 0; }
    // The count the display shows: a replay's own, else the race's.
    const race::RaceFlow& shown_flow() const { return replaying_ ? replay_flow_ : flow_; }

    // B-spec's pit command (Circle: 0x3F19E0's command 6) for the player's car.
    void bspec_pit() {
        // Not before the car's first crossing (F +0x4AC) nor on its last lap (0x343C20).
        if (!watched_ || flow_.car(0).counter <= 0 || (setup_.laps > 0 && flow_.car(0).counter >= setup_.laps)) return;
        mail_.command = {6, u8(!world_->pit_requested(0))};
        LOG_INFO("Drive: B-spec pit command at %.1f s", double(flow_.time_ms()) / 1000);
    }
    int pit_message() const { return world_->pit_message(0); }
    // The PIT STOP menu's driving mode: the player's car from here on by the pad or by the B-spec driver. The display's
    // mode follows; the pace stays as it was (0x3F19E0's command 10).
    void set_driving_mode(bool bspec) {
        if (bspec == watched_ || setup_.auto_drive) return;
        watched_ = bspec;
        if (bspec) own_view_ = mount_, mount_ = kTvView;
        else if (own_view_) mount_ = *own_view_, own_view_.reset();
        view_cut_ = true, replay_camera_.reset();
        follow(0);
        recording_ = false; // (❓ the recording of a run whose driver changed, the record's command 10, is not made)
        world_->set_driving_mode(bspec);
        LOG_INFO("Drive: the driving mode at %.1f s: %s", double(flow_.time_ms()) / 1000, bspec ? "B-spec" : "A-spec");
    }
    RaceWorld& world() { return *world_; }
    std::array<sim::ai::PitStops::StopRecord, 4> pit_record(size_t car) const { return world_->pit_record(car); }
    int pit_stops(size_t car) const { return world_->pit_stops(car); }
    std::optional<std::array<u8, 0x40>> bspec_record() const { return world_->bspec_record(0); }
    int bspec_class() const { return world_->bspec_class(0); }

    // B-spec's Select Car (Up / Down): the car the views follow, by race order (the player's car first:
    // 0). ❓ The program's choice by the order is not read: here the next or last car in race order.
    size_t focus() const { return viewing() ? (replay_focus_ < world_->car_count() ? replay_focus_ : 0) : watched_ && !replaying_ && !menu_scene_ && focus_ < world_->car_count() ? focus_ : 0; }
    void select_car(int dir) {
        const std::vector<size_t>& order = flow_.order();
        if (order.empty()) return;
        size_t at = 0;
        for (size_t k = 0; k < order.size(); ++k)
            if (order[k] == focus_) at = k;
        at = (at + order.size() + size_t(dir > 0 ? 1 : order.size() - 1)) % order.size();
        follow(order[at]);
    }
    // The views follow another car: they start on it, with nothing of the last car's motion. The display is set up for it
    // (RaceDisplay::vf11 with a new car, then 0x39EC40): its lines cleared (vf54) and its name on the strip (0x39CFD8).
    void follow(size_t car) {
        if (car == focus_) return;
        focus_ = car;
        event_steps_ = split_steps_ = gap_line_steps_ = -1, license_line_ms_ = -1, machine_line_.clear();
        name_steps_ = watched_ && !replaying_ && !menu_scene_ ? 0 : -1;
        camera_.reset(world_->cars()[car]);
        replay_camera_.reset();
        prev_cars_.clear(); // (no frame between the two cars' views)
    }

    void quiet() { world_->quiet(); }
    void draw_icons(Ui& ui, const SDL_FRect& canvas, std::span<const RaceWorld::Icon> icons) { world_->draw_icons(ui, canvas, icons); }
    void draw_model(Ui& ui, const SDL_FRect& rect, const render::GpuModel& m, const render::Mat4& place, const render::Mat4& proj, float alpha, bool own_reflection = false,
                    const render::ItemLights* lights = nullptr) {
        world_->draw_model(ui, rect, m, place, proj, alpha, own_reflection, lights);
    }
    audio::RaceSound* sound() { return world_->sound(); }

    const race::CarState& player() const { return shown()[0]; }
    const std::string& car_name(size_t i) const { return world_->car_name(i); }
    // (the results' rows: an online race's the players')
    const std::string& car_short_name(size_t i) const { return i < player_names_.size() ? player_names_[i] : world_->car_short_name(i); }
    void set_player_names(std::vector<std::string> names) { player_names_ = std::move(names); }
    const WorldEntry& entry(size_t i) const { return world_->setup().entries[i]; }
    size_t car_count() const { return world_->car_count(); }
    const race::CourseScene& course() const { return world_->course(); }
    int mount() const { return mount_; }
    // The view the player drives with: not the course's cameras of a results page or a B-spec run (the view before them).
    std::optional<int> player_view() const {
        if (own_view_) return *own_view_;
        if (mount_ == kTvView) return before_tv_;
        return mount_;
    }
    bool opening() const { return start_camera_.active(); }
    // A part of the display on its fader (0x3A98E8, stepped by 0x3A9780): nothing until `delay`, then up over `in` seconds and
    // down over `out` from `delay + length - out` (a message's length counts its fade out: 0x3A4E00); a length shorter than its
    // fade out keeps it up.
    static float display_window(float t, float delay, float length, float in, float out) {
        const float u = t - delay, hold = length - out;
        if (u < 0) return 0;
        const float up = std::min(in > 0 ? u / in : 1.0f, 1.0f);
        if (hold < 0 || u < hold) return up;
        const float top = std::min(in > 0 ? hold / in : 1.0f, 1.0f);
        return std::max(0.0f, top - (out > 0 ? (u - hold) / out : 1.0f));
    }
    // A standing start's opening (RaceDisplay::vf29 0x39BE08: 0x39C188 when the conductor's vf10 answers 1, no start speed; a
    // rolling start has none, its display full from the first frame), H the hold's seconds (the organization's +0xB8): the
    // course's logo (member 0x11B0) from 0.5 s for clamp(H - 5, 0, 5) s, in over 0.5 s and out over 1; the rest of the display
    // (its fader +0xBC, set to 0) in over 0.5 s from H - 4.5 s; the A-spec points (vf43) in `fill`. (❓ The license tests'
    // display and B-spec's are not read for it.)
    bool standing_opening() const {
        return flow_.hold_total() > 0 && !replaying_ && !demonstrating() && !menu_scene_ && !watched_ && !is_license(setup_.sequence);
    }
    float opening_display() const {
        if (!standing_opening()) return 1;
        return std::clamp((float(shown_steps_) / 60 - (float(flow_.hold_total()) / 60 - 4.5f)) / 0.5f, 0.0f, 1.0f);
    }
    float opening_logo() const {
        const float length = std::clamp(float(flow_.hold_total()) / 60 - 5, 0.0f, 5.0f);
        return standing_opening() && length > 0 ? display_window(float(shown_steps_) / 60, 0.5f, length, 0.5f, 1.0f) : 0;
    }
    bool menu_scene() const { return menu_scene_; }


private:
    App* app_ = nullptr;
    std::optional<race::ViewPose> vr_head_pose_;
    bool vr_stereo_active_ = false;
    bool vr_race_2d_drawn_ = false;
    bool audio_opts_synced_ = false;
    bool audio_opts_stereo_ = false;
    Setup setup_;
    std::unique_ptr<RaceWorld> world_;
    std::vector<race::CarInput> inputs_;
    Disc* disc_ = nullptr;
    db::SpecDb* db_ = nullptr;
    Bytes saved_recording_; // a saved replay's own (race/race_recording.h)
    std::unique_ptr<race::RecordedRace> behind_;
    sim::rules::PadMail mail_; // what the player asks for the next step (B-spec's commands, the pit menu's choice)
    std::vector<replay::PadRecord> records_; // the run's records, one a step
    std::shared_ptr<const GhostLap> ghost_best_; // the ghost's lap (kept for the sequence's next runs)
    std::vector<sim::Session::Given> ghost_given_; // the open lap's (GhostLap::given)
    u8 ghost_flags_ = 0;                           // the pit flow's flags the coming step reads
    s64 best_ms_ = -1;                           // the best-lap recorder's time (race +0x968): the visit's best, a loaded lap's
    std::vector<s64> ghost_sections_;            // the open lap's time at each split point so far
    std::shared_ptr<const GhostLap> logger_b_;  // the Analyzer's Track B (a lap loaded from the card)
    std::unique_ptr<sim::Session> ghost_seed_;   // the lap being driven: the car at its crossing,
    std::vector<race::PadRecord> ghost_frames_;  // its records since
    replay::RecorderState ghost_moment_{};
    bool ghost_held_ = false;    // the open lap's car held to its start's pace at the lap's moment
    s64 ghost_release_at_ = -1;  // the open lap's record after which it was let go (GhostLap::release_at)
    std::vector<race::CarInput> ghost_held_inputs_; // the open lap's inputs while held (GhostLap::held)
    LapRun ghost_run_;                           // the ghost's car while its lap runs
    bool ghost_option_ = true, ghost_on_ = false, ghost_shown_ = true, ghost_lap_open_ = false, ghost_run_done_ = false, ghost_pads_ = true;
    int ghost_counter_ = 0, ghost_counter_at_start_ = 0;
    float ghost_v0_ = 0;
    size_t ghost_at_ = 0;
    bool show_mirror_ = true;
    std::vector<s64> cur_delta_table_, best_delta_table_;
    std::vector<s64> sector_cur_ms_, sector_best_ms_, sector_ref_ms_;
    std::vector<int> sector_state_;
    s64 sector_prev_split_ms_ = 0;
    int last_delta_lap_counter_ = -1;
    bool recording_ = false;
    std::optional<std::array<u8, 0x40>> bspec_start_; // the B-spec driver's record at the run's start
    race::PadRecord player_frame_; // the player's frame of this step (inputs_[0].pad)
    race::DriveCamera camera_;
    race::ReplayScript replay_script_;
    race::ReplayCamera replay_camera_;
    race::ViewPose tv_pose_;
    race::ReplayEffectSettings effect_settings_;
    race::ReplayView view_; // watching a replay
    race::ReplayStyle replay_style_ = race::ReplayStyle::Plain;
    race::ReplayPad view_pad_;
    race::DiveDirector dive_;
    race::DiveClock dive_clock_;
    race::MusicMarkers markers_; // of the piece `markers_for_`, played for music_time_ seconds
    std::string markers_for_;
    float music_time_ = 0, music_before_ = 0;
    bool dive_tried_ = false, dive_loaded_ = false, dive_asked_ = false;
    size_t replay_focus_ = 0;
    float name_time_ = -1; // a replay: seconds since its display was set up for another car (its name), -1 none
    std::string mode_word_; // the playback mode's plate, and its seconds shown (-1 none); the seconds watched
    float mode_time_ = -1, view_time_ = 0;
    bool music_off_ = false;
    bool tv_valid_ = false, snapshot_ = false;
    // The last step but one, for frames shown between steps.
    std::deque<std::vector<race::CarState>> shown_past_; // the free photo mode's past (note_shown_step)
    std::vector<race::CarState> prev_cars_, blended_, free_blend_; // (free_blend_: the free photo mode's cars at a picture's time)
    race::DriveCamera camera_prev_;
    race::StartCamera start_prev_;
    race::ViewPose tv_prev_;
    bool tv_prev_valid_ = false;
    bool view_cut_ = false; // the last step cut the replay cameras' view
    bool before_ = false; // the pose asked for is the last step but one's
    float blend_ = 1;
    int dissolve_total_ = 0, dissolve_left_ = 0;
    race::CameraMotion start_motion_, replay_motion_;
    std::array<race::ReplayScript, 2> start_paths_; // Prologue's: the race's and the replay's
    race::PrologueFinishCamera finish_camera_;
    race::StartCamera start_camera_;
    race::RaceFlow flow_;
    net::NetRace* net_ = nullptr; // an online race's other machines
    s64 net_step_clock_ = 0;      // (the race's clock at the step's start)
    bool pit_pending_ = false;    // `pit=1` not taken yet
    std::vector<std::string> player_names_;
    std::vector<OnlineRaceUi::Label> labels_; // and where its cars are in the picture
    race::ResultBoard board_;
    float distance_ = 0, bspec_distance_ = 0;
    int shown_steps_ = 0; // since the run began, its hold included
    int hand_over_step_ = -1; // the run's step of a free run's hand-over (its START), for its replay; -1 none
    bool built_ = false, last_race_ = false, license_sounded_ = false; // (the race's music: a series' last race, a test's result heard)
    int tire_index_ = 4;   // the race's tires (the scripts' index: 4 sports medium)
    std::string race_word_ = "ARCADE_SINGLE_RACE"; // the race's name in the race's words
    int race_number_ = -1;                          // and its number after it ("%s%d" when above 0: a mission's)
    bool throttle_held_ = false;
    bool stale_ = false; // the cars were set up before the player's last choice
    int gear_shown_ = 1;
    float gear_flash_ = 0;
    bool stop_area_ = false, license_failed_ = false; // a license test's stopping box
    sim::Release release_ = sim::Release::Us;          // the disc's release (its own license rules)
    bool wrong_way_ = false;
    float wrong_prev_ = -1;
    bool run_ended_ = false, run_driven_ = false;     // Prologue's test is over (the end given to the car's driver)
    float goal_v_ = -1, goal_prev_ = -1;              // a license test's goal distance (judge_goal)
    race::prologue::PitZone pit_zone_;                // (Prologue's license tests: where the pit lane counts)
    bool gt3_road_ = false;                           // the road is Gran Turismo 3's (Prologue's courses)
    race::LicenseJudge judge_;
    std::vector<std::vector<float>> run_dist_; // per car, per step since the start: its distance from the line
    size_t focus_ = 0; // B-spec: the car the views follow
    std::optional<sim::ai::DemoRun> demo_run_; // a demonstration's recording
    bool live_demo_ = false;                   // the time trial's and free run's Demonstration (begin_run's `shown`)
    bool narration_option_ = true, narration_asked_ = false, narrating_ = false; // the car narration: the option (a new game's on without the menus), to turn on, on
    size_t run_steps_ = 0, lens_steps_ = 0;
    bool demo_bspec_ = false;                  // of a B-spec run: its car by its driver
    int cones_met_ = 0;
    int graded_place_ = 0; // (the player's place after the last step of his run: what Prologue's judge and grade read)
    size_t demo_step_ = 0;
    bool demo_logged_ = false;
    int bspec_pace_ = 3, overtake_steps_ = 0;
    bool bspec_help_ = true;
    float lateral_g_ = 0;
    course::Vec3 last_v_;
    race::ResultBoard::Words result_words_;
    race::ReplayScript scenic_script_;
    race::ScenicCamera scenic_;
    // A replay's states and pit stages (RaceWorld::pit_stage) about the step it shows; a film's frames whole.
    StepWindow<std::vector<race::CarState>> history_;
    StepWindow<std::vector<u8>> pit_history_;
    size_t ran_steps_ = 0; // the run's steps (its record's)
    // The run's record (a saved replay's, or the last run's once its replay is asked for) and whether a replay is running its
    // race again from it (a film's frames are states only).
    std::shared_ptr<const WorldRecord> record_;
    bool rerun_ = false, rerun_more_ = false; // (more: the record's log not yet run out)
    std::string notice_;      // a line of the race's text on the event line (the photo pause's refusal)
    double notice_time_ = -1; // seconds it has been up
    bool replaying_ = false, replay_done_ = false, over_ = false, ran_ = false, menu_scene_ = false, watched_ = false;
    bool page_replay_ = false; // the replay runs behind a license test's page (stand)
    bool page_demo_ = false;   // the test's demonstration runs behind a license test's page (stand)
    std::string page_demo_label_;
    bool demo_history_ = false; // the run's history is a demonstration's
    bool preview_ = false; // the scene behind the menus is Prologue's run (stand)
    // Prologue's lesson's recorded run (read once), and the one the page plays at its step.
    struct RecordedRun {
        replay::prologue::Entry entry;
        std::vector<race::PadRecord> pads;
    };
    const RecordedRun& recorded_run() {
        if (recorded_) return *recorded_;
        recorded_.emplace();
        if (!is_license(setup_.sequence) || setup_.race.empty() || !app_->vfs() || !app_->disc()) return *recorded_;
        try {
            const std::optional<Bytes> file = app_->vfs()->read(replay::prologue::run_path(setup_.race));
            if (!file) return *recorded_;
            const std::optional<replay::prologue::Run> run = replay::prologue::Run::parse(*file, replay::prologue::delta_bases(sim::Program::load(*app_->disc())));
            if (!run || run->entries.empty() || run->streams.empty()) return *recorded_;
            recorded_->entry = run->entries[0];
            for (const replay::PadRecord& f : run->streams[0].frames) recorded_->pads.push_back({f.bytes});
        } catch (const std::exception& e) {
            LOG_WARN("Drive: the recorded run of %s: %s", setup_.race.c_str(), e.what());
        }
        return *recorded_;
    }
    // The player's car as the recording has it (its gearbox and aids).
    std::vector<std::optional<WorldEntry>> recorded_entry() {
        std::vector<std::optional<WorldEntry>> over(world_->car_count());
        const replay::prologue::Entry& r = recorded_run().entry;
        WorldEntry e = world_->setup().entries[0];
        e.automatic = r.pedal_style != 1, e.pedal_style = r.pedal_style;
        e.asm_on = r.asm_on != 0, e.tcs_on = r.tcs_on != 0;
        over[0] = e;
        return over;
    }
    std::optional<RecordedRun> recorded_;
    const RecordedRun* lesson_pads_ = nullptr; // (GT4R_LESSON_DRIVE)
    size_t lesson_at_ = 0;
    const RecordedRun* preview_pads_ = nullptr;
    race::RaceFlow preview_flow_;
    race::RaceFlow replay_flow_; // a replay's: the race counted again over its states
    size_t preview_at_ = 0;
    int guide_ = 0, guide_steps_ = 0; // the guide film: 1 its shots, 2 its run
    bool guide_done_ = false;
    int preview_hold_ = 0;
    size_t replay_at_ = 0;
    int event_steps_ = -1, event_lap_ = 0, beeps_ = 0;
    int name_steps_ = -1; // B-spec's Select Car: steps since the display was set up for another car (its name on the strip)
    std::map<int, std::pair<s64, size_t>> lap_first_; // laps done -> the clock (ms) when the first car completed them, and that car
    std::vector<int> laps_seen_;   // each car's laps done as last seen
    std::map<int, int> lap_through_; // laps done -> how many cars have completed them
    s64 lead_gap_ms_ = 0;          // the display's car's lead at the last line it crossed first (under 0)
    int lead_gap_car_ = -1, lead_gap_steps_ = -1; // the car behind it, and steps since its lead came up (-1 none)
    int gap_line_steps_ = -1;      // a mission's lap line: steps since its gap alone came up (-1 none)
    s64 event_gap_ms_ = 0;         // the display's car's gap at its last lap's line
    int event_gap_car_ = -1;       // the car that gap is to (its picture beside it: ✔ the original's chase race, the Beetle's)
    bool lap_word_ = false;        // the option race_display_config: the lap's line names the lap ("L1/3")
    // The lists of the cars through each section's end by round (vf18 0x3578B0: the split points, then the line), for the Race
    // Monitor's pace-up marks (0x3FA508); each car's last place along the lap and crossings.
    race::SplitLists pace_lists_;
    int logged_mark_ = 0, logged_stage_ = 0; // (the log's: the player's pit mark and stage)
    std::vector<std::pair<float, int>> pace_prev_;
    void step_pace_lists() {
        if (setup_.conductor != race::Conductor::Other || flow_.steps_since_start() < 0) return; // (vf18 is the race's and the battles')
        const std::span<const race::CarState> cars = world_->cars();
        pace_prev_.resize(cars.size(), {-1.0f, 0});
        const s64 t = flow_.time_ms();
        const int line = pace_lists_.sections() - 1;
        for (size_t i = 0; i < cars.size(); ++i) {
            const float v = cars[i].course_v;
            const int counter = flow_.car(i).counter;
            const auto [before, was] = pace_prev_[i];
            pace_prev_[i] = {v, counter};
            if (before < 0 || flow_.car(i).finished) continue;
            if (counter > was && was >= 1) pace_lists_.pass(int(i), was, line, t);
            if (counter < 1 || !(v > before)) continue;
            for (size_t k = 0; k < splits_.size(); ++k)
                if (before < splits_[k] && splits_[k] <= v) pace_lists_.pass(int(i), counter, int(k), t);
        }
    }
public:
    // A car's section now (F +0x4AE: the split points it is past on this lap).
    int car_section(size_t car) const {
        if (car >= world_->car_count()) return 0;
        const float v = world_->cars()[car].course_v;
        int section = 0;
        for (const float s : splits_) section += s <= v;
        return section;
    }
    // Car a gaining on car b (0x3FA508).
    bool pace_up(size_t a, size_t b) const {
        if (a >= world_->car_count()) return false;
        return pace_lists_.pace_up(int(a), int(b), car_section(a), flow_.car(a).counter);
    }
    // The Race Monitor's sector bars (0x3DC7B0): the lap's sections, and car `car`'s bar colour in section k, its best there
    // ranked among every car's (race::sector_color).
    int sections() const { return pace_lists_.sections(); }
    u32 sector_color(size_t car, int k) const {
        const s64 mine = pace_lists_.best(int(car), k);
        int faster = 0;
        const int cars = int(world_->car_count());
        if (mine >= 0)
            for (int c = 0; c < cars; ++c) {
                const s64 b = pace_lists_.best(c, k);
                faster += b >= 0 && u32(b) < u32(mine);
            }
        return race::sector_color(k, mine >= 0, faster, cars);
    }
private:
    std::vector<float> splits_, split_prev_;          // the split points (m along the lap); each car's last place
    std::map<std::pair<int, int>, std::pair<s64, size_t>> split_first_; // (crossings, split) -> the race clock when the first car passed, and that car
    std::map<std::pair<int, int>, int> split_through_;                  // (crossings, split) -> how many cars have passed
    int split_steps_ = -1, split_index_ = 0;
    s64 split_ms_ = 0, split_gap_ms_ = 0;
    bool split_to_best_ = false; // the split's gap is to the best lap's time there
    bool split_timed_ = true;    // the split's line shows its time (a mission's: the gap alone)
    bool event_to_best_ = false; // the lap line's gap is to the best lap's time
    int split_gap_car_ = -1; // the car the gap is to (its picture beside it)
    int mount_ = race::DriveCamera::kChase;
    bool all_views_ = false;
    std::optional<int> own_view_; // the player's view before a B-spec run
    std::optional<int> before_tv_; // the view before tv_view
};

class RaceScreen : public Screen {
public:
    explicit RaceScreen(App& app, const RaceStart* chosen = nullptr) : setup_(chosen ? Setup{} : setup_from_env()), app_(app) {
        wheel_ = input::WheelSettings::load(app.config());
        load_hud_preset(app);
        if (chosen) {
            setup_.course = chosen->course, setup_.car = chosen->car;
            setup_.paint = u32(std::max(0, chosen->paint));
            setup_.cars = std::clamp(chosen->cars, 1, 16), setup_.laps = db::event_laps(chosen->laps);
            setup_.scripted = true;
            from_menus_ = true;
            // GT4R_AUTODRIVE=1: the computer drives the player's car in every race the menus start (scripted
            // play through Gran Turismo mode, license tests included).
            if (const char* e = SDL_getenv("GT4R_AUTODRIVE"); e && *e == '1') setup_.auto_drive = true;
            menus_ = chosen->menus, sequence_ = chosen->sequence, attract_ = chosen->attract;
            setup_.sequence = chosen->sequence;
            if (chosen->online) {
                const Setup env = setup_from_env(); // (a scripted run: `drive`, `view`, `skip`, `hud`, `pit`)
                setup_.auto_drive = setup_.auto_drive || env.auto_drive, setup_.view = env.view, setup_.hud = env.hud, setup_.pit = env.pit;
                online_set_up(setup_, chosen->online);
                setup_.options = chosen->options;
                if (!setup_.options.empty()) pictures_from_options(setup_.options);
            }
            if (menus_) setup_.race = menus_->game().race.race;
            if (menus_) {
                const menu::RaceRequest& q = menus_->game().race;
                setup_.options = menus_->game().options;
                pictures_from_options(setup_.options);
                // The garage car's own parts and settings (the sheet in use).
                if (q.garage_slot >= 0) {
                    setup_.player_equipment = menu::race_equipment(menus_->game(), q.garage_slot);
                    setup_.player_condition = menu::race_condition(menus_->game(), q.garage_slot);
                }
                // Prologue's arcade: the tire grip chosen.
                if (sequence_ == "single_race" && app.db()) {
                    const sim::Program program = sim::Program::load(*app.disc());
                    sim::Equipment eq;
                    if (setup_.player_equipment) eq = *setup_.player_equipment;
                    else sim::stock_equipment(*app.db(), q.car, eq);
                    if (!program.known() && sim::prologue::fit_grip_tires(*app.db(), program, q.tire_type, eq)) setup_.player_equipment = eq;
                }
                setup_.bspec_book = q.bspec_book, setup_.bspec_course_marks = q.bspec_course_marks, setup_.bspec_course_known = q.bspec_course_known;
                setup_.playlist = playlist_from(menus_->game().bgm_playlist);
                setup_.playlist_bytes = save::playlist_block(menus_->game().bgm_playlist);
                // The Replay Theater's Play: the saved replay, then the menus again.
                if (sequence_ == "replay") setup_.replay_file = q.replay_file.empty() ? menus_->game().replay_file : q.replay_file;
                // An event's Preview (the sequence "race_view"): the event's field raced by the computer, every car
                // its, seen by the course's cameras; no race menus, the event's page again when the player presses
                // a button (❓ the program's race_view sequence is not read: judged from the event pages' Preview).
                if (sequence_ == "race_view") setup_.auto_drive = true;
                setup_.opponents.clear();
                test_car(app, setup_, q);
                entry_row_car(app, setup_, q);
                draw_grid(app, setup_, q);
                if (!chosen->grid_slots.empty() && chosen->grid_slots.size() == setup_.opponents.size() + 1) setup_.grid_slots = chosen->grid_slots;
                arcade_tires(app, setup_, q);
                if (sequence_ == "single_race") apply_arcade_options(setup_);
                if (sequence_ == "photo_develop") develop_setup();
                // A request without laps (menu::laps_without_request): Arcade's single race the Options' Race laps, not
                // its row's; any other race its event's row's (a test one run).
                if (q.laps <= 0) {
                    int row_laps = 0;
                    if (db::SpecDb* sdb = app.db(); sdb && !q.race.empty()) {
                        gt3r::Vfs* vfs = app.vfs();
                        try {
                            const db::RaceEvents events(*sdb, [vfs](const std::string& path) { return vfs->read(path); });
                            if (const std::optional<db::RaceEvent> e = db::find_event(events, q.race, region_of(app))) row_laps = e->laps;
                        } catch (const std::exception& e) {
                            LOG_WARN("Drive: the event's laps: %s", e.what());
                        }
                    }
                    const int laps = menu::laps_without_request(menus_->game(), sequence_, app.db() && app.db()->prologue(), row_laps);
                    if (laps > 0) setup_.laps = db::event_laps(laps);
                }
            }
            setup_.course_start = !setup_.online;
            if (setup_.online) {
                // The LAN race: a standing start from the grid with the 10 s hold whatever the course's start code (RACE row
                // sample_entry_1, its start type +0x40 = 2: docs/specs/net.md "Race"), that row its event.
                setup_.start = race::StartType::Ten, setup_.start_given = true;
                if (db::SpecDb* sdb = app.db()) {
                    gt3r::Vfs* vfs = app.vfs();
                    try {
                        if (const std::optional<db::RaceEvent> e = db::RaceEvents(*sdb, [vfs](const std::string& path) { return vfs->read(path); }).event("sample_entry_1")) setup_.event_row = e->bytes;
                    } catch (const std::exception& e) {
                        LOG_WARN("Drive: the LAN race's row: %s", e.what());
                    }
                }
            }
            // A reversed layout is its own course file (crs/r_<name>); check registered mod courses
            // under the exact label before falling back to driving a missing disc reverse layout forward.
            const bool is_mod_course = app.db() && app.db()->mod_course(setup_.course) != nullptr;
            if (!is_mod_course && !app.vfs()->exists("crs/" + setup_.course) && setup_.course.rfind("r_", 0) == 0) {
                LOG_WARN("Drive: the disc has no reversed layout crs/%s: the course is driven forward", setup_.course.c_str());
                setup_.course = setup_.course.substr(2);
            }
        }
        // The sequences that run the player's car alone (RaceFreeRun, the tests); the free run's race
        // code is "freerun" (0x116E20).
        int test_grid = 0;
        const bool test_cars = test_with_cars(app, setup_, test_grid);
        if (test_grid > 1) setup_.cars = test_grid;
        if (setup_.sequence == "time_trial" || setup_.sequence == "freerun" || (is_license(setup_.sequence) && !test_cars) || setup_.sequence == "machinetest" ||
            setup_.sequence == "photo_drive")
            setup_.cars = 1, setup_.opponents.clear();
        if (setup_.sequence == "freerun" && setup_.race.empty()) setup_.race = "freerun";
        // A race of the menus (or `start=course`): the start the course's start code gives, rolling
        // at the program's speed, else a standing start whose hold the event's row gives (start).
        if (!setup_.start_given && !setup_.sequence.empty()) setup_.course_start = true;
        apply_course_start(app, setup_, setup_.course_start);
        // The photo drive's race has no number of laps: its display shows the lap alone (✔ the original's GT mode photo drive at
        // Tsukuba: "Lap 1", the position, the lap clock, the best and last lap), and no count ends it.
        if (setup_.sequence == "photo_drive") setup_.laps = 0;
        // The photo drive's start (RaceGTmode on the single player's conductor, the race's label "photo_drive" its RACE row): the
        // row gives car 0 a distance (+0x14, -30 m) and a speed (+0x42, 30 km/h), so the car starts there on the move, kind 2,
        // driven by its computer driver to the line (vf30 0x347618); no hold (vf10 0x3475B8 answers 0 with a speed for car 0); the
        // course's rolling speed cleared (vf28 0x34D490, a car with a place of its own), so the clock is not held for the line
        // (vf27 0x3477C8) and runs from the first step, the first lap timed from it. ✔ The original's: "0'13.1" at about 14 s.
        if (setup_.sequence == "photo_drive" && !setup_.start_given)
            if (db::SpecDb* sdb = app.db(); sdb && !sdb->prologue()) {
                gt3r::Vfs* vfs = app.vfs();
                const db::RaceEvents events(*sdb, [vfs](const std::string& path) { return vfs->read(path); });
                if (const std::optional<db::RaceEvent> e = db::find_event(events, "photo_drive", region_of(app))) {
                    const race::RowStart rs = race::RowStart::from_row(e->bytes);
                    if (rs.distance[0] != 0 && rs.speed[0] > 0) {
                        setup_.start = race::StartType::Moving;
                        setup_.row_start_kmh = rs.speed[0], setup_.row_start_m = rs.distance[0];
                        setup_.start_speed = float(rs.speed[0]) / 3.6f;
                    }
                }
            }
        if (db::SpecDb* sdb = app.db()) {
            cars_ = sdb->cars();
            for (db::CourseEntry& c : sdb->courses())
                if (sdb->mod_course(c.label) != nullptr || app.vfs()->exists("crs/" + c.label)) courses_.push_back(std::move(c));
        }
        if (cars_.empty() || courses_.empty()) throw FormatError("This disc's cars and courses are not read yet.");
        for (size_t i = 0; i < courses_.size(); ++i)
            if (courses_[i].label == setup_.course) course_sel_ = int(i);
        for (size_t i = 0; i < cars_.size(); ++i)
            if (!setup_.car.empty() && (cars_[i].label == setup_.car || cars_[i].model == setup_.car)) car_sel_ = int(i);
        // A scripted run with the race's menus: menus of its own, booted as the game's.
        if (!chosen && !setup_.sequence.empty() && !menu::quick_project(setup_.sequence).empty()) {
            menu::Runtime::Config config;
            gt3r::Vfs* vfs = app.vfs();
            config.list = [vfs](const std::string& folder) { return vfs->list_dir(folder); };
            if (Disc* disc = app.disc()) config.program_image = [disc] { return disc->program_image(); };
            if (Disc* disc = app.disc()) config.region = disc->info().region, config.language = disc->info().language, config.product = disc->info().product;
            config.data_dir = app.save_dir();
            own_menus_ = std::make_unique<menu::Runtime>([vfs](const std::string& path) { return vfs->read(path); }, config);
            own_menus_->boot();
            menus_ = own_menus_.get(), sequence_ = setup_.sequence;
            setup_.options = menus_->game().options;
            setup_.playlist = playlist_from(menus_->game().bgm_playlist);
            setup_.playlist_bytes = save::playlist_block(menus_->game().bgm_playlist);
            menu::RaceRequest& q = menus_->game().race;
            q.course = setup_.course, q.car = setup_.car, q.paint = int(setup_.paint), q.laps = setup_.laps, q.max_entry = setup_.cars;
            q.race = setup_.race, q.sequence = setup_.sequence;
            q.assist_tcs = 1, q.assist_asm = 1, q.tire = 4;
            test_car(app, setup_, q);
            menu::start_quick_work(*menus_, q); // (the sequence's work as its start fills it: the B-spec button and the rest)
            // An event's grid from its pool (`race=<label>`, no `opponents`).
            if (!setup_.race.empty() && setup_.opponents.empty() && setup_.cars > 1) draw_grid(app, setup_, q);
            if (sequence_ == "single_race" && !setup_.event_row.empty()) apply_arcade_options(setup_);
            if (!setup_.race.empty() && setup_.event_row.empty()) // (a race of one car: its event's rules)
                if (db::SpecDb* sdb = app.db())
                    if (const std::optional<db::RaceEvent> e = db::RaceEvents(*sdb, [vfs](const std::string& path) { return vfs->read(path); }).event(setup_.race))
                        setup_.event_row = e->bytes;
        }
        // A saved replay: its course and cars, then its steps played.
        std::optional<race::ReplayFile> saved;
        if (!setup_.entries_file.empty()) load_entries(app, setup_);
        if (setup_.replay_file.rfind("replay/", 0) == 0) {
            try {
                saved_replay_ = load_recorded_race(app, setup_, app.vfs()->read(setup_.replay_file));
            } catch (const std::exception& e) {
                LOG_WARN("Drive: the recorded race: %s", e.what());
            }
        } else if (!setup_.replay_file.empty()) {
            try {
                std::FILE* fp = std::fopen(setup_.replay_file.c_str(), "rb");
                if (!fp) throw FormatError("cannot open " + setup_.replay_file);
                Bytes b;
                u8 buf[65536];
                for (size_t n; (n = std::fread(buf, 1, sizeof buf, fp)) > 0;) b.insert(b.end(), buf, buf + n);
                std::fclose(fp);
                // (a replay of the original's, from its memory card: run again from its records)
                if (!race::ReplayFile::is_replay(b)) saved_replay_ = load_recorded_race(app, setup_, b);
                else {
                    saved = race::ReplayFile::decode(b);
                    const Bytes* record = saved->world_record();
                    if (!record) throw FormatError("the saved replay has no race record");
                    setup_.world_record = std::make_shared<const WorldRecord>(WorldRecord::decode(*record));
                    setup_.course = saved->course, setup_.laps = std::max(1, saved->laps);
                    setup_.cars = int(saved->cars.size());
                    setup_.opponents.clear(), setup_.paints.clear();
                    for (size_t i = 0; i < saved->cars.size(); ++i) {
                        if (i == 0) setup_.car = saved->cars[i].label;
                        else setup_.opponents.push_back(saved->cars[i].label);
                        setup_.paints.push_back(saved->cars[i].paint);
                    }
                    setup_.skip = 0, setup_.replay = 0, setup_.start = race::StartType::None, setup_.sequence.clear();
                    saved_replay_ = true;
                }
            } catch (const std::exception& e) {
                LOG_WARN("Drive: the saved replay: %s", e.what());
            }
        }
        settings_ = menu::settings_from(setup_.options);
        controllers_ = settings_.controllers;
        if (menus_) setup_.player = player_choice(true);
        if (setup_.online) { // (the wheel's forces are this machine's)
            const input::DeviceConfig& wheel = controllers_.port[0].of(input::Device::Cheetah);
            setup_.player.wheel_strength = gt3r::s16(std::clamp(input::get_feedback(wheel, input::Device::Cheetah, "POWER"), 0, 2));
            setup_.player.wheel_assist = gt3r::s16(input::get_feedback(wheel, input::Device::Cheetah, "POWER_ASSIST"));
        }
        // The first view of a race of the menus: the options' (view_type: SUBJECTIVE the nose,
        // BONNET the higher one, OVERLOOK the chase view), which the last race left as its player's view. With all
        // the views on ([cameras] race_views), ours: the last race's own view ([cameras] last_view) while view_type
        // is still the one it left.
        if (from_menus_ && (!setup_.online || !setup_.options.empty())) {
            setup_.view = race::DriveCamera::of_option(settings_.view);
            const auto camera = [&](const char* key) { return gt3r::to_lower(app.config().get("cameras", key).value_or("")); };
            const std::string last = camera("last_view");
            const int own = last.empty() ? -1 : std::atoi(last.c_str());
            const bool known = own == race::DriveCamera::kInCarNoMirror || own == race::DriveCamera::kBumper || own == race::DriveCamera::kFarChase;
            if (camera("race_views") == "all" && known && settings_.view == race::DriveCamera::option(own)) setup_.view = own;
        }
        if (sequence_ == "race_view") setup_.view = kTvView;
        // A race without the menus: the races' music by the play list a new game has (the
        // configuration script's, run by menus booted for it).
        if (!setup_.playlist) setup_.playlist = new_game_playlist(app);
        if (setup_.scripted) start(app);
        if (saved && race_) race_->play_saved(std::move(*saved));
        if (setup_.demo_run && race_) race_->play_demo(*setup_.demo_run, setup_.demo_skip), demo_ = true;
        if (setup_.save_replay && race_ && race_->has_run()) save_replay(app);
        if (menus_ && sequence_ == "photo_develop") {
            // A film's development: its photo at once, its page, then Photo Lab again (0x1C7BF8).
            if (race_ && film_) open_develop(app);
            if (!photo_) leave_to_menus(app);
        } else if (menus_ && sequence_ == "replay") {
            // A saved replay: no race menus; the menus again at its end (or at once without it).
            if (!saved_replay_ || !race_) leave_to_menus(app);
        } else if (menus_ && sequence_ == "race_view") {
            if (!race_) leave_to_menus(app);
        } else if (menus_ && race_) {
            painter_ = make_menu_painter(app);
            // The Analyzer's course map (RaceCourseMapFace): the course's map at the face's place, the tracks' marks at the
            // middle once the analysis is done (display_main_point); ❓ the face's own drawing (its size, the span shown) is
            // not read: the map at its picture's size from the face's top left.
            painter_->course_map = [this](const menu::LiveWidget& face, const SDL_FRect& dst, float k, float opacity) {
                if (!hud_ || !hud_->ready()) return;
                std::vector<RaceHud::Mark> marks;
                if (menu::face_value(face, "display_main_point").truthy())
                    for (int t = 0; t < 2; ++t) {
                        const std::string n = t ? "logger_b" : "logger_a";
                        if (face.get(n).truthy()) marks.push_back({face.get(n + "x").as_float(), face.get(n + "z").as_float(), t == 1});
                    }
                hud_->draw_map_on_screen(dst.x, dst.y, k, marks, opacity);
            };
            enter_quick(0, true, prologue_hud_ && is_license(sequence_)); // (Prologue's lesson: its guide film first)
        } else if (menus_) {
            leave_to_menus(app);
        }
    }
    ~RaceScreen() override {
        stop_feedback(app_);
        report();
    }

    bool follows_aspect() const override { return race_ != nullptr; } // (Drive's lists are the app's own page)
    bool view_fills_narrow() const override { return race_ != nullptr && !quick_; } // (the race's menus: at 4:3 at least)
    // The driving controls while the player drives, the pad over the race's menus and pauses, none over Drive's lists (tapped).
    gt3r::TouchLayout touch_layout() const override {
        if (race_ && free_photo_) return gt3r::TouchLayout::Photo;
        return !race_ ? gt3r::TouchLayout::None : playing() ? gt3r::TouchLayout::Driving : gt3r::TouchLayout::Menu;
    }
    bool touch_nitrous() const override { return playing() && race_->world().nitrous_share(0).has_value(); } // (its meter shown)
    // The pit stop menu's items, tapped over the driving controls (its look-round's open screen, the steering zone).
    bool takes_touch(float x, float y) const override { return pit_open_ && pit_ && !race_->replaying() && RaceHud::movie_button_at(*pit_, x, y); }
    bool touch_top_row() const override { return race_ != nullptr; } // (its display's top corners under the menu layout's buttons)
    // A replay, a demonstration or a Prologue lesson's guide film watched: not a pause, a quick menu, the results or a replay
    // held still, which are used.
    bool touch_fades() const override {
        if (quick_) return race_ && guide_page_ && !guide_told_;
        if (free_photo_) return true; // (the photo mode's controls fade off the picture; SAVE stays)
        return race_ && race_->viewing() && !paused_ && !replay_paused_ && !results_shown();
    }
    bool back_is_start() const override { return playing(); } // (Android's back while driving: the pause, never the reverse gear)
    // The Discord status (app/presence.h): the kind of run and the course, the car, the lap and the place.
    bool presence(App& app, net::PresenceText& t) override {
        if (!race_) return false;
        net::RacePresence r;
        r.sequence = sequence_.empty() ? setup_.sequence : sequence_;
        r.online = online_ != nullptr, r.replay = race_->replaying() || saved_replay_, r.demonstration = demo_ || race_->demonstrating();
        r.course = course_title(app, setup_.course);
        r.car = race_->car_name(0);
        const race::RaceFlow& f = race_->flow();
        r.cars = int(f.car_count()), r.place = r.cars > 0 ? f.place(0) : 0, r.lap = r.cars > 0 ? f.lap_shown(0) : 0;
        r.laps = setup_.laps, r.finished = f.player_finished();
        if (r.online) r.players = r.cars;
        t = net::race_presence(r);
        return true;
    }

    void update(App& app, double dt) override {
        // (The time from the last frame's drawing to this update: its present and the events.)
        if (render_end_ns_) outside_ns_ = SDL_GetTicksNS() - render_end_ns_;
        const MenuInput& m = app.menu();
        if (race_) {
            const auto word = [&](const char* key, const char* otherwise) { return gt3r::to_lower(app.config().get("cameras", key).value_or(otherwise)); };
            race_->set_view_options(word("race_views", "original") == "all", word("in_car_shake", "on") != "off");
        }
        if (race_) race_->set_lap_named(settings_.display.config), race_->age_notice(dt);
        if (race_) race_->set_effect_settings(race::ReplayEffectSettings::load(app.config())), race_->set_replay_style(settings_.replay_mode == "DIVE" ? race::ReplayStyle::Dive : settings_.replay_display ? race::ReplayStyle::Display : race::ReplayStyle::Plain);
        sync_hud_preset(app);
        if (!playing()) stop_feedback(app);
        if (online_) {
            online_->frame(dt);
            online_ui_.frame(*online_, dt);
            if (online_->over()) return app.pop(); // (the host is back in its lobby)
            if (online_left_) { // (the race left, its others still on: until the host goes back)
                player_input_ = {}, run_steps(app, dt);
                if (leave_online_asked(m)) app.pop();
                return;
            }
        }
        if (quick_ && race_) return update_quick(app, m, dt);
        if (menus_ && sequence_ == "race_view" && race_ &&
            (m.pressed(PadButton::Cross) || m.pressed(PadButton::Circle) || m.pressed(PadButton::Triangle) || m.pressed(PadButton::Start) || race_->flow().everyone_finished()))
            return leave_to_menus(app);
        if (!race_) {
            if (m.pressed(PadButton::Triangle)) {
                app.pop();
                return;
            }
            if (m.horizontal()) column_ = std::clamp(column_ + m.horizontal(), 0, 1);
            int& sel = column_ == 0 ? course_sel_ : car_sel_;
            const int n = column_ == 0 ? int(courses_.size()) : int(cars_.size());
            sel = std::clamp(sel + m.vertical(), 0, n - 1);
            if (m.pressed(PadButton::L1)) sel = std::max(0, sel - 12);
            if (m.pressed(PadButton::R1)) sel = std::min(n - 1, sel + 12);
            // (the mouse: a click selects, a click on a list's selected row drives)
            bool clicked = false;
            for (const RowPointer::Hit& h : mouse_.read(app))
                if (h.click) column_ = h.list;
            for (int c = 0; c < 2; ++c) clicked = mouse_.pick(app, c, c == 0 ? course_sel_ : car_sel_, int(c == 0 ? courses_.size() : cars_.size())) || clicked;
            if (m.pressed(PadButton::Cross) || clicked) {
                setup_.course = courses_[size_t(course_sel_)].label;
                setup_.car = cars_[size_t(car_sel_)].label;
                start(app);
            }
            return;
        }
        if (free_photo_) {
            free_photo_->update(app, m, dt);
            if (free_photo_->closed()) free_photo_.reset();
            return;
        }
        if (photo_) return update_photo(app, m, dt);
        // A replay's and a demonstration's keys; Select holds it still (SimplePause: Select again goes on), or opens the photo pause
        // in the Replay Theater and the photo drive (PhotoPause, RaceBasic::vf149 0x38B0E0 with the race's +0xE404).
        if (race_->viewing() && !paused_ && !results_shown()) {
            if (m.pressed(PadButton::Select) && !race_->replay_done() && photo_pause_here() && !replay_paused_) return open_photo(app);
            // (SimplePause::vf4 0x3C3A90: Select or cancel ends it)
            if ((m.pressed(PadButton::Select) || (replay_paused_ && m.pressed(PadButton::Triangle))) && !race_->replay_done()) {
                replay_paused_ = !replay_paused_;
                race_->pause_sound(replay_paused_);
            }
            if (replay_paused_ && (m.pressed(PadButton::R3) || free_photo_hint_tapped(app)) && free_photo_allowed()) return open_free_photo(app);
            if (replay_paused_) return;
            race::ReplayPad pad;
            const int v = m.pressed(PadButton::Up) ? -1 : m.pressed(PadButton::Down) ? 1 : 0;
            pad.up = v < 0, pad.down = v > 0;
            pad.cross = m.pressed(PadButton::Cross), pad.square = m.pressed(PadButton::Square), pad.circle = m.pressed(PadButton::Circle);
            pad.l1 = m.pressed(PadButton::L1), pad.r1 = m.pressed(PadButton::R1), pad.l2 = m.pressed(PadButton::L2), pad.r2 = m.pressed(PadButton::R2);
            pad.l3 = m.pressed(PadButton::L3);
            pad.left_held = m.held(PadButton::Left), pad.right_held = m.held(PadButton::Right), pad.triangle_held = m.held(PadButton::Triangle);
            race_->view_input(pad);
        } else {
            replay_paused_ = false;
        }
        // A demonstration ends when its recording runs out, or on Start; the title's time-out's on any button, and the time-out with
        // it (0x10BBB0's end code 2).
        const bool attract_left = attract_ && menus_ && race_->demonstrating() && any_button_pressed(m);
        if (attract_left) menus_->game().menu_result = "terminate";
        if (race_->demonstrating() && (race_->demo_over() || m.pressed(PadButton::Start) || attract_left)) {
            race_->end_demo();
            race_->end_run(false);
            return finish_run(app);
        }
        // A license test's run ended with a time: its staff come out, passed or not (0x3BC6E0 → 0x409138; a run failed by the rules
        // has no result and brings no one out).
        if (is_license(sequence_) && !prologue_hud_ && !race_->replaying() && race_->flow().player_finished() && !race_->license_failed())
            race_->world().license_result(prize_level() < 3);
        // A replay: Start ends it; the title's time-out's any button, and the time-out with it (0x10BBB0's end code 2).
        if (race_->replaying()) {
            if (attract_ && menus_ && any_button_pressed(m)) menus_->game().menu_result = "terminate", race_->stop_replay();
            if (m.pressed(PadButton::Start)) race_->stop_replay(), replay_quit_ = true;
            if (race_->replay_done()) return finish_run(app);
        } else if (results_shown()) {
            if (is_license(sequence_)) race_->license_sound(prize_level());
            // The results page (the game's results movie, else a plain page): leaving it ends the run.
            if (!result_ && !result_tried_) open_results(app);
            bool leave = false;
            if (result_) {
                race_->board().follow(race_->flow());
                if (m.vertical()) result_->key(m.vertical() < 0 ? 0x26 : 0x28);
                if (prologue_license_ && license_page()) { // (its RETRY and EXIT side by side; a letter of the name taken back)
                    if (m.horizontal()) result_->key(m.horizontal() < 0 ? 0x25 : 0x27);
                    if (m.pressed(PadButton::Triangle)) result_->key(0x1B);
                }
                if (m.pressed(PadButton::Cross) && !online_) result_->key(0x20);
                if (!online_) {
                    const bool hit_btn = RaceHud::point_movie(app, *result_);
                    if (!hit_btn && !license_page()) {
                        for (const gt3r::PointerInput::Action& a : app.pointer())
                            if (a.kind == gt3r::PointerInput::Action::Kind::Click) {
                                result_->key(0x20);
                                break;
                            }
                    }
                }
                result_->advance(float(dt));
                // (an online race's page stays until the players leave it: the movie's own end starts it again)
                if (online_ && result_exit_) result_exit_ = false, result_->restart(), race_->board().touch();
                leave = result_exit_;
            } else {
                bool clicked = false;
                for (const gt3r::PointerInput::Action& a : app.pointer())
                    if (a.kind == gt3r::PointerInput::Action::Kind::Click) clicked = true;
                leave = (m.pressed(PadButton::Cross) || clicked) && !online_;
            }
            if (online_ && leave_online_asked(m)) {
                result_.reset();
                return app.pop();
            }
            if (leave && is_license(sequence_) && license_retry_) {
                // RETRY: the result given, the test again at once (end code 4).
                license_retry_ = false;
                result_.reset(), result_tried_ = false;
                report_result();
                race_->set_player(player_choice());
                race_->begin_run(false);
                reported_ = false;
                clock_ = 0;
                return;
            }
            if (leave) {
                result_.reset();
                report_result();
                race_->end_run(!demo_ && (sequence_.empty() || sequence_ == "single_race" || sequence_ == "solo_event" || sequence_ == "championship"));
                if (!race_->replaying()) return finish_run(app);
            }
        } else if (m.pressed(PadButton::Start) && !paused_) {
            LOG_INFO("Drive: paused by Start%s", app.touch_held("drive.pause") ? " (the on-screen pause)" : "");
            open_pause(app);
            return;
        }
        if (paused_) {
            read_controls(app, false); // (what is held as the pause ends is not pressed anew)
            if (online_) player_input_ = {}, run_steps(app, dt); // (an online race waits for nobody)
            return update_pause(app, m, dt);
        }
        if (setup_.save_replay > 1 && race_->run_steps() >= size_t(setup_.save_replay)) setup_.save_replay = 0, save_replay(app);
        const bool pit_menu = update_pit_menu(app, m, dt);
        if (race_->watched() && pit_menu) {
            if (monitor_) monitor_->advance(float(dt)), fill_monitor();
        } else if (race_->watched() && photo_pause_here() && m.pressed(PadButton::Select)) {
            return open_photo(app); // (the photo drive's B-spec run: its play mode 1 opens the pause too)
        } else if (race_->watched()) {
            // B-spec's keys (the help strip's): Left / Right the pace, Triangle overtake, Cross the view,
            // R2 the display, Up / Down the car the views follow, Circle the pit (the player's car in at the
            // next pit entry), R1 the Race Monitor.
            // The Race Monitor's view speed (0x3D95F0): L1 held, Left one slower, Right one faster, x1 .. x3 (0x3DA008, 0x3D9FB8);
            // the pace is not changed then.
            // While L1 is held the speed's "x N" blinks: the monitor's count +0x90 (60ths of a second, mod 32, from L1's press or the
            // last change: 0x3D8EA8, 0x3D9668) shows it while its bit 4 is clear (0x3DBC14).
            monitor_l1_ = monitor_ && m.held(PadButton::L1);
            monitor_blink_ = std::fmod(monitor_blink_ + dt * 60.0, 32.0);
            if (monitor_ && m.pressed(PadButton::L1)) monitor_blink_ = 0;
            if (monitor_l1_) {
                if (m.pressed(PadButton::Left) && monitor_speed_ >= 2) --monitor_speed_, monitor_blink_ = 0;
                if (m.pressed(PadButton::Right) && monitor_speed_ < 3) ++monitor_speed_, monitor_blink_ = 0;
            } else if (m.horizontal()) race_->bspec_pace(m.horizontal());
            if (m.pressed(PadButton::Triangle)) race_->bspec_overtake();
            // (Cross with the Race Monitor up: Show Map, 0x3D95F0 bits 0xC00 turning the monitor's +0x70 over)
            if (m.pressed(PadButton::Cross)) monitor_ ? void(monitor_map_ = !monitor_map_) : race_->next_view();
            if (m.pressed(PadButton::R2)) race_->bspec_display();
            if (m.vertical()) race_->select_car(m.vertical());
            if (m.pressed(PadButton::Circle)) race_->bspec_pit();
            if (m.pressed(PadButton::R1)) toggle_monitor(app);
            if (monitor_) monitor_->advance(float(dt)), fill_monitor();
        }
        // The player's controls: the views and the pause by the controller's own buttons, as they go down.
        const auto [views, menu_buttons] = read_controls(app, pit_menu);
        const bool mine = !race_->watched() && !race_->replaying();
        if (mine ? (views & input::RaceInput::kPlayView) != 0 && !race_->viewing() : !race_->watched() && !race_->viewing() && (m.pressed(PadButton::R1) || m.pressed(PadButton::Select))) {
            race_->next_view();
            // (shown once the opening shots end, when the view changes during them)
            LOG_INFO("Drive: the view now %d%s%s", race_->mount(), app.touch_camera() ? " (the on-screen CAM)" : "", race_->opening_tv() ? ", the opening shots on" : "");
        }
        if (playing()) {
            hud_toast_time_ = std::max(0.0, hud_toast_time_ - dt);
            // Right Grip (R1) while driving: live-cycle HUD presets (Full -> Time Trial -> Minimal -> Clean VR).
            // Guard against keyboard E (which is both menu R1 and race R2 Shift Up), while still allowing GT3 layout
            // where race_pad == menu_pad (race_uses_menu_pad == true).
            const gt3r::PadState& rp = app.input().race_pad(0);
            if (m.pressed(PadButton::R1) && !rp.down(PadButton::R2) && (!rp.down(PadButton::R1) || app.input().race_uses_menu_pad(0))) {
                apply_hud_preset(app, (hud_preset_ + 1) % 4, true, true);
            }
            // Hold Select (or L3+R3 on Quest Touch Plus) 0.6s in Time Trial / Free Run: instant lap restart preserving best lap & ghost.
            if ((sequence_ == "time_trial" || sequence_ == "freerun") &&
                (m.held(PadButton::Select) || (m.held(PadButton::L3) && m.held(PadButton::R3)))) {
                quick_restart_hold_ += dt;
                if (quick_restart_hold_ >= 0.6) {
                    quick_restart_hold_ = 0;
                    race_->set_player(player_choice());
                    race_->begin_run(spectator_);
                    result_tried_ = false, result_.reset(), reported_ = false;
                    clock_ = 0;
                    hud_toast_ = tr(ui_pt(app.config()), "Volta reiniciada", "Lap restarted"), hud_toast_time_ = 1.2;
                    return;
                }
            } else {
                quick_restart_hold_ = 0;
            }
            // (the player's pad or wheel unplugged: the race waits)
            const std::string device = app.input().kind(0) == gt3r::DeviceKind::Keyboard ? std::string() : app.input().device_name(0);
            const bool lost = !device_.empty() && device != device_ && !online_;
            device_ = device;
            if (lost) LOG_INFO("Drive: the player's controller is gone: paused");
            if (lost || (menu_buttons & input::RaceInput::kPause)) {
                if (!lost) LOG_INFO("Drive: paused by the race's pause button");
                open_pause(app);
                return;
            }
        }
        // The refuelling stopped (0x3BAC80: the bar's accept, the help strip's "%Be").
        if (!pit_menu && race_->world().refuelling(0) && m.pressed(PadButton::Circle) && !race_->replaying()) race_->stop_refuel();
        update_panel(app, dt);
        // Into the pits, or at the player's finish, the live view again: FINISH and the results page are seen over the race
        // (✔ the original's championship race watched in the monitor at x3: its last lap, then FINISH on the live view).
        if (monitor_ && (race_->world().pit_stage(0) != 0 || race_->flow().player_finished())) monitor_.reset();
        if (mine && !race_->viewing()) {
            const bool free_stick = !app.input().wheel_steering(0) && !input::console_layout(app.input(), 0) && !vr::head_looks(app); // (a headset's head looks round)
            race_->set_look((player_input_.views & input::RaceInput::kLeftView) != 0, (player_input_.views & input::RaceInput::kRightView) != 0, free_stick ? player_input_.stick[2] : 0,
                            free_stick ? player_input_.stick[3] : 0);
        } else {
            race_->set_look(false, false, 0, 0);
        }
        look_back_ = mine ? (player_input_.views & (input::RaceInput::kBackView | input::RaceInput::kRearView)) != 0 : gt3r::race::look_back_held(app.input().race_pad(0), false);
        song_controls(app, dt);
        run_steps(app, dt);
    }

    void run_steps(App& app, double dt) {
        // Whole simulation steps for the time that has passed (at most four a frame).
        const Uint64 t0 = SDL_GetTicksNS();
        // Whole simulation steps for the time the shown frames advance (paced by the display's
        // refresh: the shared engine's pacer), the frame drawn between the last two.
        // (An online race steps by the clock its machines share.)
        const double paced = pacer_.step(dt);
        clock_ += paced;
        int due = online_ ? online_->steps(paced) : std::min(4, int(clock_ / kStep));
        if (due > 0 && !online_) clock_ = due == 4 ? 0 : clock_ - due * double(kStep);
        // (A video of an online race: one step a frame, the frames held to the clock by the recording; video_recorder.h.)
        const bool filmed = online_ && app.recording() && online_->phase() == net::NetRace::Phase::Racing;
        if (filmed) due = 1;
        for (int n = 0; n < due; ++n) {
            // (the Race Monitor up: its speed's steps a frame, RaceBase::vf74 0x389A48 with vf30's scale from 0x3D8B00)
            const int steps = race_->viewing() ? race_->view().speed() : monitor_ && race_->watched() && !race_->replaying() ? monitor_speed_ : 1;
            for (int k = steps; k-- > 0;) race_->step(player_input_, setup_.auto_drive || spectator_ || (setup_.auto_after > 0 && race_->run_steps() >= size_t(setup_.auto_after)));
            if (const sim::Session* session = race_->world().session(); session && playing()) feedback_.step(input::car_feel(*session, 0), float(kStep));
        }
        if (playing()) {
            feedback_.frame(app.input(), 0, input::FeedbackOptions::from(controllers_.port[0], wheel_.wheel), dt);
#if GT3R_XR
            if (gt3r::xr::Session* xr = app.xr()) {
                const input::VrHaptics h = feedback_.vr_haptics();
                xr->set_vr_haptics(h.left_amp, h.left_hz, h.right_amp, h.right_hz);
                const input::VrHapticTelemetry t = feedback_.vr_haptic_telemetry();
                gt3r::xr::HapticTelemetry xt;
                xt.speed_ms = t.speed_ms;
                xt.rpm = t.rpm;
                xt.throttle = t.throttle;
                xt.abs_level = t.abs_level;
                xt.traction = t.traction;
                xt.left_kerb = t.left_kerb;
                xt.right_kerb = t.right_kerb;
                xt.shift_pulse = t.shift_pulse;
                xt.impact = t.impact;
                xt.active = t.active;
                xr->set_vr_haptic_telemetry(xt);
            }
#endif
        } else {
            stop_feedback(app);
        }
        race_->set_blend(filmed ? 1.0f : online_ ? online_->alpha() : float(clock_ / kStep));
        step_ns_ += SDL_GetTicksNS() - t0;
    }

    // Another window in front: the player's input stops coming, so the race he drives waits (with the motors and the wheel
    // still), unless his controllers are read in the background.
    void on_event(App& app, const SDL_Event& e) override {
#if GT3R_XR
        if (e.type == SDL_EVENT_DID_ENTER_BACKGROUND && app.xr() && playing() && !online_) { // (a headset's system menu came up: app_xr.cpp)
            stop_feedback(app);
            open_pause(app);
            return;
        }
#endif
        if (e.type != SDL_EVENT_WINDOW_FOCUS_LOST || !playing() || online_) return;
        SDL_Window* window = SDL_GetWindowFromID(e.window.windowID);
        if (window && (SDL_GetWindowFlags(window) & SDL_WINDOW_NOT_FOCUSABLE)) return; // (a scripted run's)
        if (gt3r::race::focus_loss(true, app.input().reads_background(), false) != gt3r::race::FocusLoss::Pause) return;
        LOG_INFO("Drive: paused, the window lost the focus");
        stop_feedback(app);
        open_pause(app);
    }

    void stop_feedback(App& app) {
        feedback_.stop(app.input(), 0);
#if GT3R_XR
        if (gt3r::xr::Session* xr = app.xr()) {
            xr->set_vr_haptics(0.0f, 0.0f, 0.0f, 0.0f);
            xr->set_vr_haptic_telemetry({});
        }
#endif
    }

    // The player drives now: not a menu, a pause, a replay or demonstration, B-spec or a scripted run, nor a run that is over.
    bool playing() const {
        return race_ && !quick_ && !paused_ && !demo_ && !setup_.auto_drive && !race_->watched() && !race_->replaying() && !race_->demonstrating() && !race_->over() &&
               !race_->flow().player_finished();
    }

    // The player's controller this frame (player_input_), and its views and menu buttons that went down.
    std::pair<u32, u32> read_controls(App& app, bool directions_taken) {
        const bool mine = !race_->watched() && !race_->replaying();
        player_input_ = input::read_player(app.input(), 0, wheel_, !mine ? input::Mode::Watch : directions_taken ? input::Mode::DriveNoDirections : input::Mode::Drive);
        if (mine && app.touch_camera()) player_input_.views |= input::RaceInput::kPlayView; // (the on-screen CAM, on every layout)
        const std::pair<u32, u32> down{player_input_.views & ~last_views_, player_input_.menu & ~last_menu_};
        // Up (BUTTON_GHOST): the best lap's ghost shown or hidden.
        if (mine && (player_input_.special & ~last_special_ & input::RaceInput::kGhost)) race_->toggle_ghost();
        last_views_ = player_input_.views, last_menu_ = player_input_.menu, last_special_ = player_input_.special;
        return down;
    }

    void render(App& app, Ui& ui) override {
        free_photo_hint_ = {}; // (drawn again below where it is shown)
        if (!race_) {
            draw_lists(ui);
            return;
        }
        const Uint64 t0 = SDL_GetTicksNS();
        if (free_photo_) {
            free_photo_->render(app, ui, {0, 0, ui.width(), float(Ui::kHeight)});
            last_frame_ns_ = 0;
            return;
        }
        if (photo_) {
            // The photo pause: its finder and movie; the photo's page over them.
            photo_->render(ui);
            if (!photo_saving_ && !photo_->developing() && free_photo_allowed()) draw_free_photo_hint(app, ui);
            if (photo_saving_ && menus_) {
                const float scale = float(Ui::kHeight) / 480.0f, x = (ui.width() - 640 * scale) / 2;
                if (!painter_) painter_ = make_menu_painter(app);
                painter_->draw(*menus_, x, scale);
                if (const float cover = menus_->fade_cover(); cover > 0) ui.fill(0, 0, ui.width(), Ui::kHeight, Color{0, 0, 0, u8(std::clamp(cover, 0.0f, 1.0f) * 255.0f)});
            }
            last_frame_ns_ = 0;
            return;
        }
        if (license_page() && !prologue_hud_) {
            // The test's results page: the race in its live inset (the movie's picture, 300 x 225 at
            // its scale; it starts over the whole picture and shrinks into place) on black.
            // A passed test's page has no inset (no "screen" picture in the movie's PASSED part): the
            // race fills the picture, the trophy turns in front (0x3E0E38).
            ui.fill(0, 0, ui.width(), Ui::kHeight, Color{0, 0, 0, 255});
            const SDL_FRect c = RaceHud::canvas();
            if (inset_shown_) {
                const float k = c.h / 480.0f, w = 300 * inset_.scale * k, h = 225 * inset_.scale * k;
                race_->render(ui, {c.x + inset_.x * k - w / 2, c.y + inset_.y * k - h / 2, w, h}, false);
            } else {
                race_->render(ui, {0, 0, ui.width(), float(Ui::kHeight)}, false);
            }
            // The race display's three target times stay over a passed test's page.
            if (hud_ && hud_->ready() && prize_level() < 3) {
                HudState t;
                t.license = true;
                for (int q = 0; q < 3; ++q) t.targets[q] = test_time(q);
                hud_->draw_license_targets(ui, t);
            }
        } else if (quick_ && is_license(sequence_) && !race_->players_run() && !race_->page_demo() && !prologue_hud_) {
            // (A license test's page with no run and no demonstration to play has no scene behind it; Prologue's shows the
            // recorded run.)
            ui.fill(0, 0, ui.width(), Ui::kHeight, Color{0, 0, 0, 255});
        } else {
            race_->set_show_mirror(hud_mirror_);
            race_->render(ui, {0, 0, ui.width(), float(Ui::kHeight)}, look_back_, !quick_);
            // (As the menus come up after a run, before they are drawn: the picture a saved replay shows.)
            if (menus_ && replay_picture_.empty() && quick_ && race_->has_run() && !race_->replaying())
                replay_picture_ = replay_picture(app.renderer());
        }
        if (quick_) {
            if (guide_page_ && race_->guide_run() && prologue_hud_ && hud_) { // (the recorded run's monitors)
                race_->fill(hud_state_, *hud_);
                hud_state_.lap_ms = s64(race_->guide_time() * 1000);
                PrologueHud::Extra e = prologue_extra();
                e.live = false, e.guide = e.pedals = true, e.onboard = false, e.over_t = -1, e.penalty = 0, e.wrong_way = false;
                hud_state_.replay_display = true;
                prologue_hud_->draw(ui, hud_state_, e);
            }
            // The race's menus over the scene.
            const float scale = float(Ui::kHeight) / 480.0f, x = (ui.width() - 640 * scale) / 2;
            if (painter_) painter_->draw(*menus_, x, scale);
            if (const float cover = menus_->fade_cover(); cover > 0) ui.fill(0, 0, ui.width(), Ui::kHeight, Color{0, 0, 0, u8(std::clamp(cover, 0.0f, 1.0f) * 255.0f)});
            last_frame_ns_ = 0; // (the race's frame times count the race's frames only)
            return;
        }
        // The results page goes up at the player's finish over the race display, which goes on under it: its
        // movie's first 3.3 s show nothing (result.strb's root waits on its sprite 1), so FINISH and the A-spec
        // points are seen first (✔ the original's: the page up at the FINISH state, the rows ~3.5 s after the line).
        // A license test's display goes out over 0.25 s from the test's end under its page (RaceLicenseDisplay 0x3BCFF0 and
        // virtual 36: its fader +0xBC), its words on their own times. (Nor is it drawn under the Race Monitor.)
        const bool monitor_up = monitor_ && race_->watched() && !race_->replaying();
        const bool license_fading = is_license(sequence_) && !prologue_hud_ && results_shown();
        bool hud_2d_drawn = race_->vr_race_2d_drawn();
        if (setup_.hud && !monitor_up && (!results_shown() || !is_license(sequence_) || (prologue_hud_ && license_page()) || license_fading)) {
            if (hud_ && hud_->ready()) {
                race_->fill(hud_state_, *hud_);
                // At the player's finish the display stays full 1 s, then fades out over 0.25 s (RaceDisplay::vf41 0x3A1568,
                // its fader +0xBC); its words stay on their own times (RaceHud: draw_words). A standing start's opening holds it
                // back at first (Race::opening_display).
                hud_state_.opacity = race_->opening_display();
                if (const race::RaceFlow& f = race_->flow(); !race_->viewing() && f.player_finished()) {
                    const float t = float(f.steps_since_player_finish()) / 60;
                    hud_state_.opacity = license_fading ? std::max(0.0f, 1 - t / 0.25f) : t < 1 ? 1.0f : std::max(0.0f, 1 - (t - 1) / 0.25f);
                }
                // The display's parts the options switch off; a replay's display as they say.
                const menu::GameSettings::Display& d = settings_.display;
                hud_state_.show_map = d.map && hud_map_, hud_state_.show_time = d.time && hud_time_, hud_state_.show_lap = d.lap && hud_lap_;
                hud_state_.show_position = d.position && hud_position_, hud_state_.show_meter = d.meter && hud_meter_, hud_state_.show_car_name = d.car_name;
                hud_state_.show_telemetry = hud_telemetry_;
                // In stereo VR cockpit view, use the bottom-right compact meter so the 2D dials never
                // cover the 3D F1/GT steering wheel with conflicting stereo vergence.
                hud_state_.compact_meter = hud_compact_ || (race_->vr_stereo_active() && hud_state_.driver_view);
                hud_state_.show_alerts = hud_alerts_;
                hud_state_.show_mirror = hud_mirror_;
                hud_state_.replay_display = race_->viewing() && race_->view().style() == race::ReplayStyle::Display;
                hud_state_.replay_paused = replay_paused_;
                hud_state_.touch_controls = app.touch_control_bounds(); // (the meters clear of them)
                // A license test: the targets (the page's gold, silver and bronze times).
                hud_state_.license = is_license(sequence_);
                hud_state_.cones = race_->license_judge().cones(), hud_state_.cones_total = is_license(sequence_) ? race_->license_judge().rules().pylons : 0;
                for (int k = 0; k < 3; ++k) hud_state_.targets[k] = test_time(k);
                hud_state_.refuel = !race_->replaying() && race_->world().refuelling(0);
                hud_state_.refuel_fuel = race_->world().fuel(0), hud_state_.refuel_tank = race_->world().tank(0);
                hud_state_.tooltip = race_->replaying() ? std::string() : pit_open_ ? hud_->word("TOOLTIP|PitMenu") : hud_state_.refuel ? hud_->word("TOOLTIP|Refuel") : race_->watched() && race_->world().pit_stage(0) != 0 ? " " : std::string();
                if (race_->replaying()) {
                    if (caption_for_.empty()) music_caption(app);
                    hud_state_.caption_title = caption_title_, hud_state_.caption_artist = caption_artist_;
                } else {
                    caption_for_.clear();
                }
                const bool hud_has_content =
                    hud_state_.show_map || hud_state_.show_time || hud_state_.show_lap || hud_state_.show_position ||
                    hud_state_.show_meter || hud_state_.show_alerts || hud_state_.replay || hud_state_.bspec ||
                    hud_state_.replay_paused || (hud_state_.logo_opacity > 0.0f) ||
                    (!hud_state_.message.empty() && hud_state_.message_opacity > 0.0f) ||
                    (!hud_state_.status.empty() && hud_state_.status_opacity > 0.0f && hud_state_.status_red) ||
                    (hud_state_.refuel && hud_state_.refuel_tank > 0.0f) || !hud_state_.tooltip.empty() ||
                    (hud_state_.license && hud_state_.cones_total > 0) ||
                    (hud_state_.event_gap_car >= 0 && hud_state_.event_gap_opacity > 0.0f);
                if (hud_has_content) {
                    hud_->draw(ui, hud_state_);
                    hud_2d_drawn = true;
                }
                // The gap's car picture beside a section time (RaceCarIconDisplay 0x2D14, set by 0x3A1098): the other car's
                // picture from the front at an angle (the maker's kind 0, its left 96 x 64 texels in 64 x 32 units), its left 89 units left of the event line and its middle 22 below it, for 2.85 s with fades of
                // 0.15 s (here with the gap's own fades). Like the line's words, not under the display's fade (✔ the original's
                // chase race: the leader's picture by the gap over FINISH, the map gone).
                if (float ex = 0, ey = 0; hud_state_.event_gap_car >= 0 && hud_state_.event_gap_opacity > 0 && hud_->event_line_at(hud_state_, ex, ey)) {
                    RaceWorld::Icon icon{size_t(hud_state_.event_gap_car), ex - 89 + 32, ey + 22, hud_state_.event_gap_opacity};
                    icon.gap = true;
                    race_->draw_icons(ui, RaceHud::canvas(), std::span<const RaceWorld::Icon>(&icon, 1));
                    hud_2d_drawn = true;
                }
            } else if (prologue_hud_ && hud_) {
                race_->fill(hud_state_, *hud_);
                hud_state_.replay_display = race_->viewing() && race_->view().display();
                prologue_hud_->draw(ui, hud_state_, prologue_extra()); // (Prologue's own display)
                hud_2d_drawn = true;
            } else {
                draw_overlay(ui);
                hud_2d_drawn = true;
            }
        }
        if (results_shown()) {
            hud_2d_drawn = true;
            if (result_ && hud_) {
                // The rows' car icons (_EXT_CARICON<row + 1>) over the page.
                std::vector<RaceHud::MovieExternal> ext;
                hud_->draw_movie(license_page() && license_movie_ ? *license_movie_ : *result_movie_, *result_, &ext);
                std::vector<RaceWorld::Icon> icons;
                const auto& rows = race_->board().rows();
                if (license_page()) inset_shown_ = false;
                for (const RaceHud::MovieExternal& e : ext) {
                    if (e.name == "screen" || e.name == "_EXT") inset_ = e, inset_shown_ = true; // the license page's live inset
                    if (e.name == "TropyPanel" && license_page()) draw_trophy(app, ui, e);
                    if (e.name == "BRONZ" && license_page() && prologue_license_) draw_trophy(app, ui, e);
                    if (e.name.rfind("_EXT_CARICON", 0) == 0) {
                        int row = std::atoi(e.name.c_str() + 12) - 1;
                        // (a points page's row: the car whose name it shows)
                        if (points_phase_ >= 2 && row >= 0 && size_t(row) < ranking_shown_.size()) row = int(ranking_shown_[size_t(row)]);
                        if (row >= 0 && size_t(row) < rows.size() && rows[size_t(row)].car >= 0) icons.push_back({size_t(rows[size_t(row)].car), e.x, e.y, e.opacity});
                    }
                }
                race_->draw_icons(ui, RaceHud::canvas(), icons);
            }
            // The plain page only where the disc has no results movie: the frame the car finishes in, its movie is not open
            // yet (the next update opens it), and nothing is drawn in its place.
            else if (result_tried_) draw_results(ui);
        }
        if (panel_ && hud_ && !results_shown()) {
            hud_->draw_movie(*monitor_movie_, *panel_);
            hud_2d_drawn = true;
        }
        if (monitor_ && hud_ && race_ && race_->watched() && !race_->replaying()) {
            hud_2d_drawn = true;
            ui.fill(0, 0, ui.width(), Ui::kHeight, Color{0, 0, 0, 255}); // (the monitor is the whole picture)
            // The followed car's picture at the movie's CURRENTCAR_ICON, the course map at MAP_PANEL (❓ the rows'
            // two externals each are not drawn).
            std::vector<RaceHud::MovieExternal> ext;
            hud_->draw_movie(*monitor_movie_, *monitor_, &ext);
            std::vector<RaceWorld::Icon> icons;
            for (const RaceHud::MovieExternal& e : ext) {
                if (e.name == "CURRENTCAR_ICON") icons.push_back({race_->focused(), e.x, e.y, e.opacity, true});
                // The gap strip's cars, the rows' paint chips.
                if (e.name.rfind("CARPOS_", 0) == 0) {
                    const size_t at = size_t(e.name.back() - 'A');
                    if (at < race_->flow().order().size()) icons.push_back({race_->flow().order()[at], e.x, e.y, e.opacity});
                }
                // A row's sector bars (0x3D7930 "sector": the external's box cut in the lap's sections, each in its colour, a
                // 0x80C8C8C8 strip over the box's lowest fifth under the car's section now). Under the map's panel while it
                // is shown (the panel's black covers that column in the original's).
                if (e.name == "sector" && !monitor_map_) {
                    const size_t row = size_t(std::clamp(int(std::lround((e.y - 200) / 32)), 0, 5));
                    const int n = race_->sections();
                    if (row < race_->flow().order().size() && n > 0)
                        for (const race::StrobeMovie::External& x : monitor_movie_->externals)
                            if (x.name == "sector") {
                                using gt3r::ee::F;
                                const size_t car = race_->flow().order()[row];
                                const float x0 = e.x + x.x0 * e.scale, y0 = e.y + x.y0 * e.scale, y1 = e.y + x.y1 * e.scale;
                                const F w = F(x.x1 * e.scale) - F(x.x0 * e.scale), nf = gt3r::ee::int_to_f(n), step = w / nf;
                                const int now = race_->car_section(car);
                                for (int k = 0; k < n; ++k) {
                                    const float left = x0 + (w * gt3r::ee::int_to_f(k) / nf).host();
                                    hud_->draw_box(left, y0, step.host(), y1 - y0, race_->sector_color(car, k), e.opacity);
                                    if (k == now) {
                                        const float top = y0 + (y1 - y0) * F::raw(0x3F4CCCCC).host();
                                        hud_->draw_box(left, top, step.host(), y1 - top, 0x80C8C8C8u, e.opacity);
                                    }
                                }
                                break;
                            }
                }
                if (e.name == "chip") {
                    const size_t row = size_t(std::clamp(int(std::lround((e.y - 189) / 32)), 0, 5));
                    if (row < race_->flow().order().size()) hud_->draw_chip(e.x - 5, e.y - 16, 10, 32, race_->world().paint_chip(race_->flow().order()[row]));
                }
                if (e.name == "TIRE_PANEL") { // (the pit panel's cover, its 80 frames: the external "tire", the diagram and the gauge on it)
                    for (const race::StrobeMovie::External& x : monitor_movie_->externals)
                        if (x.name == "tire") {
                            race_->fill(hud_state_, *hud_);
                            hud_->draw_monitor_tires(e.x + x.x0 * e.scale, e.y + x.y0 * e.scale, e.opacity, hud_state_);
                            break;
                        }
                }
                if (e.name == "MAP_PANEL") {
                    // The course map in the panel with each car's grid letter, the followed car's lit.
                    std::vector<RaceHud::Letter> letters;
                    const std::span<const race::CarState> cars = race_->shown();
                    for (size_t i = 0; i < cars.size(); ++i)
                        letters.push_back({cars[i].position.x, cars[i].position.z, char('A' + std::clamp(race_->grid_place(i), 0, 25))});
                    hud_->draw_map_box(e.x, e.y, 170, letters, race_->focused());
                }
            }
            if (!icons.empty()) race_->draw_icons(ui, RaceHud::canvas(), icons);
            hud_->draw_strip(hud_->word("RaceMonitorToolTip1"));
        }
        if (pit_open_ && pit_ && hud_ && !results_shown() && !race_->replaying()) {
            hud_->draw_movie(*pit_movie_, *pit_);
            hud_2d_drawn = true;
        }
        if (online_) {
            hud_2d_drawn = true;
            const bool host = gt3r::net::online().is_host();
            if (online_left_) online_ui_.draw_left(ui, *online_, host);
            else if (results_shown()) online_ui_.draw_results_hint(ui, *online_, host);
            else if (setup_.hud) {
                std::vector<int> places;
                for (size_t i = 0; i < race_->world().car_count(); ++i) places.push_back(race_->flow().place(i));
                online_ui_.draw_race(ui, *online_, race_->labels(), places);
                online_ui_.draw_waiting(ui, *online_);
            }
        }
        if (paused_) {
            hud_2d_drawn = true;
            if (online_) {
                online_ui_.draw_pause(ui, gt3r::net::online().is_host(), pause_leaving_);
            } else if (pause_ && hud_) {
                hud_->draw_movie(*pause_movie_, *pause_);
            } else {
                ui.fill(0, 0, ui.width(), Ui::kHeight, Color{0, 0, 0, 120});
                ui.text_center(Ui::kHeight / 2 - 10, "PAUSED", colors::kText);
                ui.text_center(Ui::kHeight / 2 + 6, Ui::expand_prompts("{Start}: go on   {Triangle}: leave the race"), colors::kDim);
            }
            if (!online_) {
                draw_song(app, ui, true);
                draw_pause_hud_panel(app, ui);
            }
            if (free_photo_allowed()) draw_free_photo_hint(app, ui);
        } else {
            if (song_shown_ > 0) draw_song(app, ui, false), hud_2d_drawn = true;
            if (hud_toast_time_ > 0 || quick_restart_hold_ > 0.12) draw_hud_toast(app, ui), hud_2d_drawn = true;
        }
        if (!paused_ && replay_paused_ && free_photo_allowed()) draw_free_photo_hint(app, ui), hud_2d_drawn = true; // (a replay held still)
#if GT3R_XR
        if (gt3r::xr::Session* xr = app.xr(); xr && xr->stereo_submitted())
            xr->set_skip_hud_layer(!hud_2d_drawn);
#endif
        // Frame times: the work of this frame, and the time from the last frame to this one.
        const Uint64 now = SDL_GetTicksNS();
        const double work = double(now - t0 + step_ns_) / 1e6;
        step_ns_ = 0;
        if (last_frame_ns_ && !paused_) {
            const double interval = double(now - last_frame_ns_) / 1e6;
            work_ms_.push_back(float(work));
            interval_ms_.push_back(float(interval));
            // GT4R_HITCH=<ms>: every frame longer than that in the log, with this screen's work in it.
            static const double hitch = [] { const char* e = SDL_getenv("GT4R_HITCH"); return e ? std::atof(e) : 0.0; }();
            if (hitch > 0 && interval > hitch)
                LOG_INFO("Drive: frame %zu took %.1f ms (the race's work %.1f ms, the last present and events %.1f ms)", interval_ms_.size(), interval, work,
                         double(outside_ns_) / 1e6);
        }
        last_frame_ns_ = now;
        render_end_ns_ = SDL_GetTicksNS();
        (void)app;
    }

private:
    // ---- B-spec's Race Monitor (menu/common/racemonitor.strb, R1): the program fills the movie's named
    // instances (0x3D8DB8 each frame: 0x3DAF60 the current car, the lap and the total; 0x3DBF90 the rows and
    // the map's letters; 0x3DC5D8). Here: the followed car's name and pace, the total time, the lap, a row
    // per car in race order (its name fitted to its field with "...", grid letter, best lap, gap to the leader; the
    // followed car's row lit); ❓ the map's letters, the gap strip, the pit panel and the replay speed are not filled
    // (hidden).

    void toggle_monitor(App& app) {
        if (monitor_) {
            monitor_.reset();
            return;
        }
        if (race_->flow().player_finished() || !load_monitor_movie(app)) return; // (none after the finish)
        monitor_speed_ = 1, monitor_map_ = true; // (each opening at x1 with the map: 0x3D91C0, 0x3D8614)
        monitor_ = std::make_unique<race::StrobePlayer>(monitor_movie_, [](const std::string&, const std::vector<race::StrobePlayer::Value>&) {
            return race::StrobePlayer::Value{};
        });
        monitor_->restart();
        // The rows' car names are fitted to their field (0x3DA668): the field the tree names BARn.NAME.
        if (hud_)
            for (const std::string& line : monitor_->tree())
                if (line.rfind("BAR", 0) == 0 && line.find(".NAME ") != std::string::npos)
                    if (const size_t at = line.find("text "); at != std::string::npos) {
                        const size_t field = size_t(std::atoi(line.c_str() + at + 5));
                        if (field < monitor_movie_->texts.size()) hud_->fit_field(&monitor_movie_->texts[field]);
                    }
        fill_monitor();
    }

    // The B-spec commands' panel (the movie's PACEPANEL, 0x3DB520): the pace's, the overtake's and the pit's keys lit, the word of
    // what is asked.
    void fill_pace(race::StrobePlayer& m) {
        using V = race::StrobePlayer::Value;
        const int pace = std::clamp(race_->bspec_pace(), 1, 5);
        const bool overtake = race_->bspec_overtaking(), pit = race_->world().pit_requested(0);
        m.set("PACEPANEL.PACETEXT", "text", V::string(hud_->word(pit ? "key_pitin" : overtake ? "key_overtake" : "key_pace" + std::to_string(pace))));
        for (int k = 1; k <= 7; ++k) m.call("PACEPANEL.PACE" + std::to_string(k), "gotoAndStop", {V::number((k <= 5 ? k == pace : k == 6 ? overtake : pit) ? 2 : 1)});
    }
    // The panel over the live race: the monitor's movie at its second frame (0x3D92B0), down while the car is in the pits
    // (0x3D9998).
    void update_panel(App& app, double dt) {
        // (0x3D8C18: the commands' panel only while the player's car is followed and out of the pits)
        const bool up = race_ && hud_ && race_->watched() && !race_->replaying() && !monitor_ && !quick_ && race_->world().pit_stage(0) == 0 && race_->display_car() == 0;
        if (!up) return panel_.reset();
        if (!panel_ && load_monitor_movie(app)) {
            panel_ = std::make_unique<race::StrobePlayer>(monitor_movie_, [](const std::string&, const std::vector<race::StrobePlayer::Value>&) {
                return race::StrobePlayer::Value{};
            });
            panel_->go_to(1);
        }
        if (panel_) panel_->advance(float(dt)), fill_pace(*panel_);
    }
    bool load_monitor_movie(App& app) {
        if (!monitor_movie_) {
            try {
                if (const std::optional<Bytes> file = app.vfs()->read("menu/common/racemonitor.strb"); file && race::StrobeMovie::is_movie(*file))
                    monitor_movie_ = std::make_shared<const race::StrobeMovie>(race::StrobeMovie::parse(*file));
            } catch (const std::exception& e) {
                LOG_WARN("Race monitor: %s", e.what());
            }
        }
        return monitor_movie_ != nullptr;
    }
    void fill_monitor() {
        if (!monitor_ || !race_ || !hud_) return;
        using V = race::StrobePlayer::Value;
        race::StrobePlayer& m = *monitor_;
        const race::RaceFlow& f = race_->flow();
        const size_t me = race_->focused();
        auto text = [&](const std::string& path, const std::string& t) { m.set(path, "text", V::string(t)); };
        auto show = [&](const std::string& path, bool on) { m.set(path, "_visible", V::boolean(on)); };
        // A car's letter: its place on the grid (A the front; GRID sprites' frames 1 .. 6).
        auto letter = [&](size_t car) { return std::clamp(race_->grid_place(car), 0, 5) + 1; };
        text("CURRENTCAR", race_->car_short_name(me));
        m.call("CURRENTCARGRID", "gotoAndStop", {V::number(letter(me))});
        {
            const s64 t = std::max<s64>(0, f.time_ms()) / 1000;
            char b[32];
            std::snprintf(b, sizeof b, "%d:%02d'%02d", int(t / 3600), int(t / 60 % 60), int(t % 60));
            text("TOTAL", b);
        }
        {
            const int lap = f.lap_shown(me), laps = setup_.laps;
            std::string line = hud_->word(laps > 0 ? "RaceMonitorLapFormat1" : "RaceMonitorLapFormat2");
            char b[64];
            if (line.empty()) std::snprintf(b, sizeof b, "Lap %d/%d", lap, laps);
            else std::snprintf(b, sizeof b, line.c_str(), lap, laps);
            text("LAP", b);
        }
        {
            char b[16];
            std::snprintf(b, sizeof b, "x %d", monitor_speed_); // (0x3DBBD0: the monitor's +0x74)
            text("SPEED", monitor_l1_ && (int(monitor_blink_) >> 4 & 1) ? std::string() : std::string(b));
        }
        fill_pace(m);
        const std::vector<size_t>& order = f.order();
        for (int r = 1; r <= 6; ++r) {
            const std::string bar = "BAR" + std::to_string(r);
            const bool has = size_t(r - 1) < order.size();
            show(bar, true); // (a row without a car stays, blank: the original's one-car Practice)
            if (!has) {
                for (const char* part : {".NAME", ".TIME", ".DIFF"}) text(bar + part, "");
                for (const char* part : {".GRID", ".ICON", ".LAP", ".PIT", ".BEST", ".BESTMARK"}) show(bar + part, false);
                m.call(bar, "gotoAndStop", {V::number(1)});
                continue;
            }
            show(bar + ".GRID", true);
            const size_t car = order[size_t(r - 1)];
            text(bar + ".NAME", race_->car_short_name(car));
            const s64 best = f.car(car).best_lap_ms;
            text(bar + ".TIME", best > 0 ? race::format_lap_time(best) : "--'--.---");
            const s64 gap = race_->gap_ms(car);
            text(bar + ".DIFF", r == 1 || gap < 0 ? "" : race::format_lap_time(gap));
            m.call(bar + ".GRID", "gotoAndStop", {V::number(letter(car))});
            m.call(bar, "gotoAndStop", {V::number(car == me ? 2 : 1)}); // (the followed car's row lit: 0x3DAF60, the monitor's +0x64)
            // L, P, Best (0x3DA7C8; under the map's panel, seen with Show Map): the lap (0x343B50: the crossings, at least 1, one less once
            // finished), the pit stops (0x3FA498), the best lap; the best's mark when the lap last completed made a new best (when
            // the lap changes: the best below the one kept then, unsigned, and kept).
            if (monitor_race_ != &f) monitor_race_ = &f, monitor_lap_.clear(), monitor_best_.clear(), monitor_mark_.clear(); // (the race's own)
            if (monitor_lap_.size() < f.car_count()) monitor_lap_.resize(f.car_count(), 0), monitor_best_.resize(f.car_count(), 0), monitor_mark_.resize(f.car_count(), 0);
            const int counter = f.car(car).counter, lap = f.car(car).finished ? counter - 1 : std::max(1, counter);
            if (monitor_lap_[car] != lap) {
                monitor_lap_[car] = lap;
                const u64 have = u64(best > 0 ? best : 0x157529FF);
                monitor_mark_[car] = have < u64(monitor_best_[car]);
                monitor_best_[car] = s64(have);
            }
            text(bar + ".LAP", std::to_string(lap));
            text(bar + ".PIT", std::to_string(race_->pit_stops(car)));
            text(bar + ".BEST", best > 0 ? race::format_lap_time(best) : "--'--.---");
            // (0x3DA7C8 fills and shows them whatever Show Map says: the map's panel covers that column while it is up)
            for (const char* part : {".LAP", ".PIT", ".BEST"}) show(bar + part, true);
            show(bar + ".BESTMARK", monitor_mark_[car] != 0);
        }
        show("MAP_PANEL", monitor_map_);
        fill_gap_strip(order, me);
        // The pit panel (0x3DB7B8): the followed car's stops, up to three, the oldest first: the lap ("-" none) and the
        // tires fitted front and rear (TireShort_nn, "-" none). ❓ The tire wear diagram (TIRE_PANEL) it alternates with
        // is not shown.
        {
            const std::array<sim::ai::PitStops::StopRecord, 4> rec = race_->pit_record(me);
            int count = 0;
            for (int k = 0; k < 3; ++k) count += rec[size_t(k)].lap > 0;
            auto tire = [&](int code) {
                if (code < 0 || code > 12) return std::string("-");
                char b[32];
                std::snprintf(b, sizeof b, "TireShort_%02d", code);
                const std::string w = hud_->word(b);
                return w.empty() ? std::string("-") : w;
            };
            for (int row = 1; row <= 3; ++row) {
                const std::string p = "PITPANEL.PIT" + std::to_string(row);
                const sim::ai::PitStops::StopRecord* r = row - 1 < count ? &rec[size_t(count - row)] : nullptr;
                text(p + "LAP", r && r->lap > 0 ? std::to_string(r->lap) : "-");
                text(p + "F", r ? tire(r->front) : "-");
                text(p + "R", r ? tire(r->rear) : "-");
            }
            show("PITPANEL", true);
            // (TIRE_PANEL plays on its own, 80 frames at 12 a second: a cover over the stops with the external "tire" on it)
        }
    }

    // The Race Monitor's gap strip (0x3DBF90): the cars' letters in race order along the bottom, each further right by
    // the gap to the car ahead (0x3DBE98: 20 canvas units + 38 x clamp((d - 20 m) x 0.0125, 0, 1)), the row centred at
    // (640 - the sum) / 2 + 20; between two letters the gap (0x3DBDF0: laps x the lap + the distance along, ahead less
    // behind) in the options' unit (0x3DBEE8: feet x 3.28084, else metres; a lap or more: "N LAP"), the followed car's
    // letter lit (GRID frame 2 g + 2, else 2 g + 1); the pace-up mark on a car gaining on the one ahead (0x3FA508). ❓ The
    // cars' pictures the program draws under the letters are not drawn.
    void fill_gap_strip(const std::vector<size_t>& order, size_t me) {
        using V = race::StrobePlayer::Value;
        race::StrobePlayer& m = *monitor_;
        const race::RaceFlow& f = race_->flow();
        const float len = race_->lap_length();
        const bool feet = hud_->mph();
        const std::span<const race::CarState> cars = race_->shown();
        auto progress = [&](size_t car) { return float(f.car(car).counter) * len + (car < cars.size() ? cars[car].course_v : 0.0f); };
        auto spacing = [](float d) { return std::clamp((d - 20.0f) * 0.0125f, 0.0f, 1.0f) * 38.0f + 20.0f; };
        for (char c = 'A'; c <= 'F'; ++c) m.set(std::string("CARPOS_") + c, "_visible", V::boolean(false));
        for (int g = 1; g <= 5; ++g) m.set("GAP" + std::to_string(g), "_visible", V::boolean(false));
        float sum = 0;
        for (size_t k = 1; k < order.size() && k < 6; ++k) sum += spacing(progress(order[k - 1]) - progress(order[k]));
        float x = (640.0f - sum) * 0.5f + 20.0f, prev_x = x;
        for (size_t k = 0; k < order.size() && k < 6; ++k) {
            const size_t car = order[k];
            float d = 0;
            if (k > 0) d = progress(order[k - 1]) - progress(car), x += spacing(d);
            const int g = std::clamp(race_->grid_place(car), 0, 5);
            const std::string pos = std::string("CARPOS_") + char('A' + k); // (the strip's k-th place; its letter the car's)
            m.set(pos, "_x", V::number(x));
            m.set(pos, "_visible", V::boolean(true));
            m.call(pos + ".GRID", "gotoAndStop", {V::number(car == me ? 2 * g + 2 : 2 * g + 1)});
            // The pace-up mark (0x3DC2AC): the car gaining on the one ahead of it (0x3FA508).
            m.set(pos + ".PACEUP_MARK", "_visible", V::boolean(k > 0 && race_->pace_up(car, order[k - 1])));
            if (k > 0) {
                const std::string gap = "GAP" + std::to_string(k);
                std::string t;
                if (d > 0) {
                    char b[32];
                    if (len > 0 && d >= len) std::snprintf(b, sizeof b, "%d LAP", int(d / len));
                    else std::snprintf(b, sizeof b, "%d", int(d * (feet ? 3.28084f : 1.0f) + 0.5f));
                    t = b;
                }
                m.set(gap + ".TEXT", "text", V::string(t));
                m.set(gap, "_x", V::number((x + prev_x) * 0.5f));
                m.set(gap, "_visible", V::boolean(true));
            }
            prev_x = x;
        }
        std::string unit = hud_->word("DistanceFormat");
        char b[64];
        if (unit.find("%s") != std::string::npos) std::snprintf(b, sizeof b, unit.c_str(), feet ? "ft" : "m");
        else std::snprintf(b, sizeof b, "(%s)", feet ? "ft" : "m");
        m.set("DISTUNIT", "text", V::string(b));
    }

    // ---- The PIT STOP menu (menu/common/pitmenu.strb, 0x3DCC50 .. 0x3DD688): up from the pit lane's start until the choice is
    // made or the car is out again, the race going on. True while it is up.

    struct PitChoice {
        bool tires = false, fuel = false;      // what may be chosen (+0xE8, +0xEC)
        bool mode = true;                      // the driving mode may be (+0x100: the race's +0x970, 0x110498: an event only without its license, which its entry asks for)
        std::array<std::vector<int>, 2> kinds; // the front and rear kinds offered; one past them: no change
        std::array<int, 2> tire{};             // +0xF0 / +0xF4
        int feed = 1, bspec = 0;               // +0xF8, +0xFC
    };

    bool update_pit_menu(App& app, const MenuInput& m, double dt) {
        if (!race_ || race_->replaying() || quick_ || results_shown()) return pit_open_ = false;
        RaceWorld& world = race_->world();
        if (const std::optional<RaceWorld::PitOffer> offer = world.pit_offer(0)) open_pit_menu(app, *offer);
        if (!pit_open_) return false;
        if (world.pit_offer_over(0)) {
            pit_open_ = false;
            return false;
        }
        if (!pit_) return true;
        pit_->advance(float(dt));
        bool touched = false;
        auto key = [&](int code) { pit_->key(code), touched = true; };
        if (m.vertical()) key(m.vertical() < 0 ? 0x26 : 0x28);
        if (m.horizontal()) key(m.horizontal() < 0 ? 0x25 : 0x27);
        if (m.pressed(PadButton::Cross)) key(0x20);
        if (RaceHud::point_movie(app, *pit_)) touched = true;
        if (touched && !pit_touched_) world.pit_wait(0), pit_touched_ = true;
        return pit_open_;
    }

    void open_pit_menu(App& app, const RaceWorld::PitOffer& offer) {
        if (!pit_movie_) {
            try {
                if (const std::optional<Bytes> file = app.vfs()->read("menu/common/pitmenu.strb"); file && race::StrobeMovie::is_movie(*file))
                    pit_movie_ = std::make_shared<const race::StrobeMovie>(race::StrobeMovie::parse(*file));
            } catch (const std::exception& e) {
                LOG_WARN("Pit stop menu: %s", e.what());
            }
        }
        RaceWorld& world = race_->world();
        pit_choice_ = PitChoice{};
        pit_choice_.tires = offer.tires, pit_choice_.fuel = offer.fuel;
        for (int a = 0; a < 2; ++a) {
            std::vector<int>& kinds = pit_choice_.kinds[size_t(a)];
            kinds = world.pit_tire_kinds(0, a);
            const int own = world.fitted_tire(0, a);
            // A Gran Turismo mode race offers the kinds the garage's car has (0x4078D0), and the fitted one.
            if (menus_ && sequence_ != "single_race" && !sequence_.empty())
                if (const int at = menus_->game().race.garage_slot; at >= 0 && size_t(at) < menus_->game().garage.size() && menus_->game().garage[size_t(at)].record) {
                    const menu::CarRecord& car = *menus_->game().garage[size_t(at)].record;
                    // (the tires' owned bits: 0x43F270's for types 0x19 / 0x1A, by the release)
                    const int from = menu::parts_owned_from(a == 0 ? 25 : 26, race_->release() == sim::Release::Japan);
                    std::erase_if(kinds, [&](int k) { return k != own && !car.owned(from + k); });
                }
            const auto at = std::find(kinds.begin(), kinds.end(), own);
            pit_choice_.tire[size_t(a)] = offer.tires && at != kinds.end() ? int(at - kinds.begin()) : int(kinds.size());
        }
        pit_choice_.feed = offer.fuel ? 1 : 0;
        pit_choice_.bspec = offer.bspec ? 1 : 0;
        // (SCPS-17001 v1.05: no driving mode at the pit, its menu has no such item and its program no command to change it)
        if (race_->release() == sim::Release::Japan) pit_choice_.mode = false;
        pit_open_ = true, pit_touched_ = false;
        LOG_INFO("Drive: the pit stop menu at %.1f s (tires %d, fuel %d)", double(race_->flow().time_ms()) / 1000, int(offer.tires), int(offer.fuel));
        if (!pit_movie_) return;
        // A row by its name (DEFAULTVAL, NITEM, ITEM) or its number from the top, 0 .. 3 (RETURNVAL).
        auto kind_of = [](const std::string& n) { return n == "FTIRE" || n == "0" ? 0 : n == "RTIRE" || n == "1" ? 1 : n == "FEED" || n == "2" ? 2 : 3; };
        auto host = [this, &app, kind_of](const std::string& name, const std::vector<race::StrobePlayer::Value>& args) {
            using V = race::StrobePlayer::Value;
            std::string n = name;
            for (char& c : n) c = char(std::toupper(static_cast<unsigned char>(c)));
            auto text = [&](size_t i) { return i < args.size() ? args[i].to_string() : std::string(); };
            auto number = [&](size_t i) { return i < args.size() ? int(args[i].to_number()) : 0; };
            PitChoice& c = pit_choice_;
            const int kind = args.empty() ? 3 : kind_of(text(0));
            const bool allowed = kind < 2 ? c.tires : kind == 2 ? c.fuel : c.mode;
            if (n == "PLAY_SOUND") {
                if (audio::AppSound* sound = app.sound()) sound->menu().play(text(0));
            } else if (n == "NITEM") {
                return V::number(!allowed ? 1 : kind < 2 ? int(c.kinds[size_t(kind)].size()) + 1 : 2);
            } else if (n == "DEFAULTVAL") {
                return V::number(kind < 2 ? c.tire[size_t(kind)] : kind == 2 ? (c.feed ? 1 : 0) : c.mode && c.bspec ? 1 : 0);
            } else if (n == "ITEM") {
                const int at = number(1);
                if (!allowed) return V::string("---");
                if (kind < 2) {
                    const std::vector<int>& kinds = c.kinds[size_t(kind)];
                    if (at < 0 || size_t(at) >= kinds.size()) return V::string(hud_->word("Tire_NoChange"));
                    char b[16];
                    std::snprintf(b, sizeof b, "Tire_%02d", kinds[size_t(at)]);
                    return V::string(hud_->word(b));
                }
                return V::string(hud_->word(kind == 2 ? (at == 1 ? "DoFeed" : "DontFeed") : at == 1 ? "BSpecMode" : "ASpecMode"));
            } else if (n == "RETURNVAL" && args.size() >= 2) {
                const int v = number(1);
                if (kind < 2) c.tire[size_t(kind)] = v;
                else if (kind == 2) c.feed = v != 0;
                else c.bspec = v != 0;
            } else if (n == "EXIT") {
                auto chosen = [&](size_t a) { return u8(size_t(c.tire[a]) < c.kinds[a].size() && c.tires ? c.kinds[a][size_t(c.tire[a])] : 0xFF); };
                LOG_INFO("Drive: the pit stop's choice at %.1f s: tires %d / %d, fuel %d", double(race_->flow().time_ms()) / 1000, chosen(0), chosen(1), c.feed);
                race_->pit_choose(chosen(0), chosen(1), c.feed != 0);
                if (c.mode && !setup_.auto_drive) spectator_ = c.bspec != 0, race_->set_driving_mode(spectator_);
                pit_open_ = false;
            }
            return V{};
        };
        pit_ = std::make_unique<race::StrobePlayer>(pit_movie_, host);
        pit_->navigate(true, false); // (0x3DCC50: the movie's +0x18 set, +0x14 clear)
    }

    // ---- Ours: the free photo mode (app/race_free_photo.h): R3 in a replay held still, in the photo pause and in the race's
    // pause of an offline race; never online, in a demonstration, the race's menus or a film's development.
    bool free_photo_allowed() const {
        if (!race_ || online_ || quick_ || demo_ || attract_ || race_->demonstrating() || !race_->has_run()) return false;
        if (photo_) return !photo_->developing();
        return race_->viewing() ? replay_paused_ : paused_;
    }
    void open_free_photo(App& app) {
        if (vr::head_looks(app)) { // (a headset's view is the wearer's head, not a camera to fly)
            if (audio::AppSound* sound = app.sound()) sound->menu().play("disable");
            race_->post_notice(tr(ui_pt(app.config()), "Modo foto indisponível em VR", "Photo mode is not available in VR"));
            return;
        }
        free_photo_ = std::make_unique<RaceFreePhoto>(app, race_->free_photo_race(), race_->free_photo_from());
    }
    // Where it opens from: localized V4 pill at the top's middle (clear of the race display's corners and its time).
    // It is also clickable/tappable to enter photo mode.
    void draw_free_photo_hint(App& app, Ui& ui) const {
        using namespace ui_v4;
        const bool touch = app.touch_ui();
        const bool pt = ui_pt(app.config());
        const std::string_view label = tr(pt, "Modo foto", "Photo mode");
        const float th = Ui::text_scaled_height(TextScale::Meta);
        const float h = touch ? 26.0f : 19.0f;
        const float pad_x = touch ? 14.0f : 8.0f;
        std::string key_hint;
        float w = 0.0f;
        if (touch) {
            w = std::ceil(Ui::text_scaled_width(label, TextScale::Meta)) + pad_x * 2.0f;
        } else {
            key_hint = Ui::expand_prompts("{R3}");
            const float kw = std::ceil(Ui::text_scaled_width(key_hint, TextScale::Meta));
            const float lw = std::ceil(Ui::text_scaled_width(label, TextScale::Meta));
            w = pad_x * 2.0f + kw + 5.0f + lw;
        }
        const float x = std::floor((ui.width() - w) * 0.5f);
        float y = 6.0f;
        for (bool moved = touch; moved;) {
            moved = false;
            for (const SDL_FRect& c : app.touch_control_bounds())
                if (c.x < x + w && x < c.x + c.w && c.y < y + h && y < c.y + c.h) y = std::ceil(c.y + c.h) + 6.0f, moved = true;
        }
        ui.fill_round(x, y, w, h, kRadius, kDrawerBg);
        ui.frame_round(x, y, w, h, kRadius, 1.0f, kHair2);
        const float ty = std::floor(y + (h - th) * 0.5f);
        if (touch) {
            ui.text_scaled_center_in(x, w, ty, label, TextScale::Meta, kInk1);
        } else {
            const float kw = std::ceil(Ui::text_scaled_width(key_hint, TextScale::Meta));
            ui.text_scaled(x + pad_x, ty, key_hint, TextScale::Meta, kInk1);
            ui.text_scaled(x + pad_x + kw + 5.0f, ty, label, TextScale::Meta, kInk2);
        }
        const float slack = touch ? 4.0f : 0.0f; // (a tap a little off the button still counts)
        free_photo_hint_ = {x - slack, y - slack, w + 2 * slack, h + 2 * slack};
        ui.touch_first(free_photo_hint_); // (before the on-screen controls, should any reach it)
    }
    // The hint tapped or clicked this frame.
    bool free_photo_hint_tapped(const App& app) const {
        for (const gt3r::PointerInput::Action& a : app.pointer())
            if (a.kind == gt3r::PointerInput::Action::Kind::Click && free_photo_hint_.contains(a.x, a.y)) return true;
        return false;
    }

    // ---- The photo pause (app/race_photo.h): the Replay Theater's replays and the photo drive's (0x10CA50, 0x11ABE0 set it as the
    // race's second pause, +0xE404), Select in a replay or in the photo drive's B-spec run.
    // The race's mode on a photo's record (+0xD8: the race's +0xD68; ✔ 13 in the original's photo drive).
    gt3r::s8 photo_race_mode() const {
        if (sequence_ == "photo_drive") return 13;
        static const std::pair<const char*, int> kModes[] = {{"single_race", 1}, {"time_trial", 2}, {"solo_event", 13}, {"championship", 14}, {"freerun", 11}, {"practice", 12}};
        for (const auto& [q, m] : kModes)
            if (sequence_ == q || setup_.sequence == q) return gt3r::s8(m);
        return 0;
    }
    bool photo_pause_here() const { return (sequence_ == "replay" || sequence_ == "photo_drive" || setup_.photo_pause) && !online_ && !prologue_hud_; }
    void open_photo(App& app) {
        // The pause's first step (PhotoPause::vf4 0x3C4A48) refuses, and the pause ends at once: while the race's B-spec panel
        // (race +0xE424) shows the Race Monitor (its state +0x28 at 1, 0x3D8AB0: the state its fade switched to, 0x3DA380; the
        // monitor's opening 0x3D91C0) with the sound `disable`; with the followed car in a pit visit (0x35BBD8; the program's
        // override 0x6201A8 is 0 and never set) with the race's text CantCaptureWhenPitSequence for 3 s.
        if (race_->watched() && monitor_) {
            if (audio::AppSound* sound = app.sound()) sound->menu().play("disable");
            return;
        }
        if (race_->shown_pit_stage() != 0) {
            if (hud_ && hud_->ready()) race_->post_notice(hud_->word("CantCaptureWhenPitSequence"));
            return;
        }
        race_->photo_next_step();
        RacePhotoPause::Race r;
        Race* race = race_.get();
        r.draw = [race](Ui& ui, const SDL_FRect& rect, const race::ViewPose& pose, const RaceWorld::Lens* lens, const render::DrawOptions::PostGrade& grade, float ahead) {
            race->draw_photo(ui, rect, pose, lens, grade, ahead);
        };
        r.world.middle_depth = [race](const RVec& eye, const render::Mat4& view) { return race->photo_middle_depth(eye, view); };
        r.world.car_focus = [race](const render::Mat4& view, float f_number, float fov) { return race->photo_car_focus(view, f_number, fov); };
        r.world.in_car = [race](const RVec& point, float margin) { return race->photo_in_car(point, margin); };
        r.car_motion = [race] { return race->photo_car_motion(); };
        r.car_frame = [race](const render::Mat4& view, float px, float py) { return race->photo_car_frame(view, px, py); };
        race_->pause_sound(true);
        photo_ = std::make_unique<RacePhotoPause>(app, hud_.get(), std::move(r), race_->photo_scene(u32(SDL_GetTicksNS() >> 10) | 1), menus_ ? &menus_->game() : nullptr);
        photo_saving_ = false;
    }
    // A film's development (0x1C7BF8: RacePhotoDevelop reads the film into a race of its course and cars, 0x335248): the film
    // Photo Lab loaded, its course and cars set up (the first the player's).
    void develop_setup() {
        menu::GameState& g = menus_->game();
        film_ = photo::film::Film::decode(g.develop_film);
        g.develop_film.clear(), g.menu_result.clear();
        if (!film_ || film_->cars.empty()) {
            LOG_WARN("Photo: the film does not read");
            film_.reset();
            return;
        }
        setup_.course = film_->course;
        setup_.cars = int(film_->cars.size());
        setup_.opponents.clear(), setup_.paints.clear(), setup_.opponent_equipment.clear();
        for (size_t i = 0; i < film_->cars.size(); ++i) {
            if (i == 0) setup_.car = film_->cars[i].label, setup_.paint = film_->cars[i].b;
            else setup_.opponents.push_back(film_->cars[i].label);
            setup_.paints.push_back(film_->cars[i].b);
        }
        setup_.laps = 0, setup_.start = race::StartType::None, setup_.start_given = true, setup_.course_start = false;
        setup_.player_equipment.reset(), setup_.player_condition.reset();
    }
    void open_develop(App& app) {
        RacePhotoPause::Race r;
        Race* race = race_.get();
        r.draw = [race](Ui& ui, const SDL_FRect& rect, const race::ViewPose& pose, const RaceWorld::Lens* lens, const render::DrawOptions::PostGrade& grade, float ahead) {
            race->draw_photo(ui, rect, pose, lens, grade, ahead);
        };
        race_->play_film(*film_);
        race_->pause_sound(true);
        photo_ = std::make_unique<RacePhotoPause>(app, hud_.get(), std::move(r), *film_, &menus_->game());
        photo_saving_ = false;
    }
    void update_photo(App& app, const MenuInput& m, double dt) {
        // R3: the free photo mode instead (the replay then held still, as Select holds it).
        if (!photo_saving_ && !photo_->developing() && (m.pressed(PadButton::R3) || free_photo_hint_tapped(app)) && free_photo_allowed()) {
            photo_.reset();
            replay_paused_ = true;
            race_->pause_sound(true);
            return open_free_photo(app);
        }
        if (photo_saving_) {
            // The photo's page (photo_save with "filmphoto": START saves it, Square goes back to the camera).
            try {
                send_menu_keys(*menus_, m);
                if (painter_) painter_->pointer(app, *menus_); // (taps on the page)
                menus_->update();
            } catch (const std::exception& e) {
                menus_->note(std::string("stopped: ") + e.what());
                menus_->finish();
            }
            if (!menus_->finished()) return;
            photo_saving_ = false;
            menus_->photo_picture.reset();
            if (photo_->developing()) {
                // Photo Lab again (the photo_labo sequence's next project, 0x1C7A88), on its Film folder as it was left.
                menu::GameState& g = menus_->game();
                g.next_menu_project = "labomode", g.next_menu_arg.clear(), g.menu_result.clear();
                return leave_to_menus(app);
            }
            photo_->back_from_saving();
            return;
        }
        photo_->update(m, app.menu_pad(), dt);
        if (photo_->wants_saving()) {
            if (!menus_) return photo_->back_from_saving();
            // The race's display state kept, the menus' project over the still race (0x3C51A0).
            std::shared_ptr<menu::PhotoPicture> p = photo_->picture();
            p->course = setup_.course, p->car_label = race_->photo_car_label();
            p->mode = photo_race_mode();
            if (photo_->developing() && film_) p->course = film_->course, p->car_label = film_->cars.front().label;
            if (!photo_->developing()) {
                photo::film::Film f = photo_->film();
                db::SpecDb* db = app.db();
                race_->photo_film(f, sequence_.empty() ? setup_.sequence : sequence_, [db](const std::string& car) { return paint_set(db, car); });
                p->film = f.encode();
            }
            menus_->photo_picture = p;
            menus_->game().next_menu_arg = photo_->developing() ? "" : "filmphoto"; // (a development's photo: photo_save without it)
            try {
                menus_->start_project("photo_save");
                photo_saving_ = true;
            } catch (const std::exception& e) {
                menus_->note(std::string("stopped: ") + e.what());
                photo_->back_from_saving();
            }
            return;
        }
        if (photo_->closed()) {
            photo_.reset();
            race_->pause_sound(replay_paused_);
        }
    }

    // ---- Ours: the race songs' controls (Settings > Controls: the songs' own chords; the on-screen song buttons), held to
    // skip again every 0.3 s; the pause's L1 / R1 under the song's title (Settings > Audio: Song on the race's pause).

    void song_controls(App& app, double dt) {
        int pressed = 0, held = 0;
        for (int p = 0; p < gt3r::InputManager::kMaxPlayers; ++p) {
            if (!pressed) pressed = app.input().action_pressed(p, gt3r::PadAction::NextSong) ? 1 : app.input().action_pressed(p, gt3r::PadAction::PreviousSong) ? -1 : 0;
            if (!held) held = app.input().action_held(p, gt3r::PadAction::NextSong) ? 1 : app.input().action_held(p, gt3r::PadAction::PreviousSong) ? -1 : 0;
        }
        const auto [touch_pressed, touch_held] = app.touch_song_buttons();
        if (!pressed) pressed = touch_pressed;
        if (!held) held = touch_held;
        if (pressed) held = pressed; // (the press's own direction is the one that repeats)
        if (const int dir = song_hold_.update(pressed, held, dt)) skip_song(dir);
        song_shown_ = std::max(0.0, song_shown_ - dt);
    }
    void skip_song(int dir) {
        audio::RaceSound* sound = race_ ? race_->world().sound() : nullptr;
        if (!sound || !sound->skip_song(dir)) return;
        song_shown_ = paused_ ? 0.0 : kSongShown;
    }
    // The song playing: on the pause with its keys (under the pause's entries), else for a moment after a skip while driving
    // (at the top, under the mirror's place).
    void draw_song(App& app, Ui& ui, bool controls) {
        if (!app.show_song() || !race_) return;
        audio::RaceSound* sound = race_->world().sound();
        const audio::RaceSong song = sound ? sound->now_playing() : audio::RaceSong{};
        std::string title, artist;
        if (!song.valid() || !sound->song_info(song, title, artist)) return;
        if (title.empty()) title = artist, artist.clear();
        const bool pt = ui_pt(app.config());
        const float W = ui.width();
        const std::string prev = controls ? Ui::expand_prompts(tr(pt, "{L1}  Anterior", "{L1}  Previous")) : "",
                          next = controls ? Ui::expand_prompts(tr(pt, "Próxima  {R1}", "Next  {R1}")) : "";
        const float side = controls ? std::ceil(std::max(Ui::text_width(prev), Ui::text_width(next))) + 14 : 0;
        const float text_w = std::max(Ui::text_width(title), Ui::text_width(artist));
        const float pw = std::min(W - 24, std::max(controls ? 300.0f : 160.0f, std::ceil(text_w) + 2 * side + 32));
        const float ph = artist.empty() ? 22.0f : 32.0f, px = std::floor((W - pw) / 2);
        // Stay clear of the in-car rear-view mirror (y = 13.5..60.75 in 360p UI units) when it is enabled.
        const float pause_y = hud_mirror_ ? 64.0f : (free_photo_allowed() ? 30.0f : 12.0f);
        const float py = std::floor(controls ? pause_y : Ui::kHeight * 0.2f);
        ui.fill_round(px, py, pw, ph, 6, Color{12, 14, 20, 215});
        ui.frame_round(px, py, pw, ph, 6, 1, Color{255, 255, 255, 40});
        const float ty = std::floor(py + ph / 2 - Ui::kChar / 2.0f);
        if (controls) {
            ui.text(px + 10, ty, prev, colors::kDim);
            ui.text_right(px + pw - 10, ty, next, colors::kDim);
        }
        const float cw = pw - 2 * side - 16, cx = px + side + 8;
        if (artist.empty()) {
            ui.text_center_in(cx, cw, ty, Ui::elide(title, cw), colors::kText);
        } else {
            ui.text_center_in(cx, cw, py + 5, Ui::elide(title, cw), colors::kText);
            ui.text_center_in(cx, cw, py + 18, Ui::elide(artist, cw), colors::kDim);
        }
    }

    // ---- The pause: the game's pause movie (menu/common/pause.strb) and its entries.

    void open_pause(App& app) {
        paused_ = true;
        pause_result_.clear();
        pause_song_hold_ = {}; // (L1 / R1 repeat only after a press on this pause)
        if (online_) { // (a window over the race, which goes on and is heard)
            pause_leaving_ = false;
            return;
        }
        race_->pause_sound(true);
        if (!pause_movie_) {
            try {
                for (const std::string& path : race_movie(app, "pause.strb"))
                    if (const std::optional<Bytes> file = app.vfs()->read(path); file && race::StrobeMovie::is_movie(*file)) {
                        pause_movie_ = std::make_shared<const race::StrobeMovie>(race::StrobeMovie::parse(*file));
                        break;
                    }
            } catch (const std::exception& e) {
                LOG_WARN("Pause: %s", e.what());
            }
        }
        if (!pause_movie_) return;
        // The entries by the race's class (docs/formats/strobe.md "Entries per mode"): a retry in the
        // license tests, missions and machine tests; Exit asks first in Gran Turismo mode's races (RaceGTmode: the events' 0x113B48
        // and the photo drive's 0x11ABE0; the championship's).
        const bool retry = is_license(sequence_) || sequence_ == "mission" || sequence_ == "machinetest" || sequence_ == "time_trial" || sequence_ == "freerun";
        const bool confirm = sequence_ == "solo_event" || sequence_ == "championship" || sequence_ == "photo_drive";
        auto host = [this, &app, retry, confirm](const std::string& name, const std::vector<race::StrobePlayer::Value>& args) {
            using V = race::StrobePlayer::Value;
            std::string n = name;
            for (char& c : n) c = char(std::toupper(static_cast<unsigned char>(c)));
            auto text = [&](size_t i) { return i < args.size() ? args[i].to_string() : std::string(); };
            if (n == "RETRYENABLE") return V::number(retry ? 1 : 0);
            if (n == "SCREENSETTINGENABLE") return V::number(1);
            if (n == "CONFIRMEXIT") return V::number(confirm ? 1 : 0);
            if (n == "EXIT_MENU") pause_result_ = text(0);
            else if (n == "PLAY_SOUND") {
                if (audio::AppSound* sound = app.sound()) sound->menu().play(text(0));
            } else if (n == "NAVIGATEVERTICAL" && pause_) pause_->navigate(true, false);
            else if (n == "NAVIGATEALL" && pause_) pause_->navigate(true, true);
            else if (n == "DEFAULTVAL") return V::number(picture_settings(spectator_).v[text(0) == "BRIGHTNESS" ? 0 : 1]);
            else if (n == "SETVAL" && args.size() >= 2) picture_settings(spectator_).v[text(0) == "BRIGHTNESS" ? 0 : 1] = std::clamp(int(args[1].to_number()), -5, 5);
            return V{};
        };
        pause_ = std::make_unique<race::StrobePlayer>(pause_movie_, host);
    }

    // An online race over for us: whether the player leaves its results now. The host takes everyone back to the lobby
    // (asking for it while others still race ends the race for them); a guest goes to the menus, where the others' race is
    // waited for.
    bool leave_online_asked(const MenuInput& m) const {
        const bool host = gt3r::net::online().is_host();
        if (online_->lost() || !host || online_->all_done()) return m.pressed(PadButton::Cross);
        return m.pressed(PadButton::Square);
    }

    void update_pause(App& app, const MenuInput& m, double dt) {
        if (online_) { // (the race goes on under the window)
            if (pause_leaving_) {
                if (m.pressed(PadButton::Cross)) {
                    close_pause("continue");
                    pause_leaving_ = false;
                    online_->retire();
                    online_left_ = gt3r::net::online().is_host() && !online_->lost();
                    if (!online_left_) app.pop();
                } else if (m.pressed(PadButton::Triangle) || m.pressed(PadButton::Circle)) {
                    pause_leaving_ = false;
                }
            } else if (m.pressed(PadButton::Start) || m.pressed(PadButton::Triangle)) {
                close_pause("continue");
            } else if (m.pressed(PadButton::Square)) {
                pause_leaving_ = true;
            }
            return;
        }
        // Ours: R3 (or its hint tapped) the free photo mode over the race held still; it comes back to this pause.
        if ((m.pressed(PadButton::R3) || free_photo_hint_tapped(app)) && free_photo_allowed()) return open_free_photo(app);
        // Ours: L1 / R1 skip the race song shown under the entries (the paused music stays silent until the race goes on).
        if (app.show_song()) {
            const int pressed = m.pressed(PadButton::R1) ? 1 : m.pressed(PadButton::L1) ? -1 : 0;
            const int held = pressed ? pressed : m.held(PadButton::R1) ? 1 : m.held(PadButton::L1) ? -1 : 0;
            if (const int dir = pause_song_hold_.update(pressed, held, dt)) skip_song(dir);
        }
        if (handle_pause_hud_click(app)) return;
        if (!pause_) {
            // No movie: Start goes on, Triangle leaves.
            if (m.pressed(PadButton::Start)) close_pause("continue");
            else if (m.pressed(PadButton::Triangle)) close_pause("exit");
        } else {
            // Cancel goes on at once, whatever page is shown.
            if (m.pressed(PadButton::Triangle)) pause_result_ = "continue";
            else {
                if (m.vertical()) pause_->key(m.vertical() < 0 ? 0x26 : 0x28);
                if (m.horizontal()) pause_->key(m.horizontal() < 0 ? 0x25 : 0x27);
                if (m.pressed(PadButton::Cross)) pause_->key(0x20);
                RaceHud::point_movie(app, *pause_); // (a tap or a click: GT3R's pause takes them too)
                pause_->advance(float(dt));
            }
            if (!pause_result_.empty()) close_pause(pause_result_);
        }
        if (!paused_ && pause_retry_) {
            // Retry (end code 4): the run again at once, without the menus.
            pause_retry_ = false;
            if (menus_ && !sequence_.empty()) race_->set_bspec_book(menus_->game().race.bspec_book, menus_->game().race.bspec_course_marks);
            if (menus_ && !sequence_.empty()) race_->set_player_condition(menu::race_condition(menus_->game(), menus_->game().race.garage_slot));
            race_->set_player(player_choice());
            race_->begin_run(spectator_);
            result_tried_ = false, result_.reset(), reported_ = false;
            clock_ = 0;
            return;
        }
        if (!paused_ && pause_exit_) {
            pause_exit_ = false;
            // Exit: the run ends (end code 2); the sequence's menus again.
            if (menus_) return run_over();
            report();
            prologue_hud_.reset();
            hud_.reset();
            race_.reset();
            if (setup_.scripted) app.pop();
        }
    }
    void close_pause(std::string result) { // (by value: the result given is often pause_result_ itself)
        paused_ = false;
        pause_.reset();
        pause_result_.clear();
        race_->pause_sound(false);
        pause_exit_ = result == "exit";
        pause_retry_ = result == "retry";
    }

    // ---- The race's menus (the sequence's quick-* project) over the standing race.

    // Gran Turismo mode's races whose menus show the run's result (IsSessionFinished).
    bool session_kind() const { return sequence_ == "solo_event" || sequence_ == "championship" || sequence_ == "mission"; }

    // The menus before a run (can_replay 0) or after one (1 driven, 2 watched). `refill`: the
    // page's rows from the grid (else they stay as the run's result left them).
    void enter_quick(int can_replay, bool refill = true, bool guide = false) {
        race_->stand(guide, is_license(sequence_) && !prologue_hud_ ? license_code() : std::string());
        guide_page_ = guide, guide_told_ = false;
        quick_ = true, option_ = false, spectator_ = false, paused_ = false;
        if (refill) fill_quick_work(can_replay);
        else menu::quick_work(menus_->game()).set("canReplay", can_replay);
        menu::quick_work(menus_->game()).set("dispGuidePage", guide ? 1 : 0); // (Prologue's lesson: its guide film's page)
        if (prologue_hud_ && is_license(sequence_)) menu::quick_work(menus_->game()).set("canSaveGhost", can_replay ? 1 : 0); // (✔ lit after a run)
        // Gran Turismo 4's time trial, free run and license test: once a run made a best lap, Save Best Lap Replay and the Analyzer
        // (canSaveGhost +0x474, CanLogger +0x4B0: 0x1128E0, 0x117110, 0x11CE1C; ✔ 18-round4-gt, the B-1 page after a bronze run).
        if (!prologue_hud_ && (sequence_ == "time_trial" || sequence_ == "freerun" || sequence_ == "license") && race_->has_run() && race_->ghost_available()) {
            menu::QuickWork& w = menu::quick_work(menus_->game());
            w.set("canSaveGhost", 1), w.set("CanLogger", 1);
        }
        last_can_replay_ = can_replay;
        menus_->game().during_quick_menu = true;
        try {
            menus_->start_project(menu::quick_project(sequence_));
        } catch (const std::exception& e) {
            menus_->note(std::string("stopped: ") + e.what());
            menus_->finish(); // (the page's command stays COMMAND_NOTHING: the sequence ends)
        }
    }

    // MQuickWork as the sequence fills it before its menu: the single race's (0x111A40, 0x111B50),
    // the others' (the event's 0x114250: rows by grid place, the race's label, its laps and length,
    // no prize, no result yet).
    void fill_quick_work(int can_replay) {
        menu::QuickWork& w = menu::quick_work(menus_->game());
        const menu::RaceRequest& q = menus_->game().race;
        const size_t n = race_->car_count();
        std::vector<int> places(n);
        for (size_t i = 0; i < n; ++i) places[i] = std::clamp(race_->entry(i).grid_place, 0, int(n) - 1);
        w.rows.assign(n, menu::QuickRow{});
        for (size_t i = 0; i < n; ++i) {
            menu::QuickRow& row = w.rows[size_t(places[i])];
            row.car = race_->entry(i).label, row.paint = int(race_->entry(i).paint);
            row.tire = q.tire;
        }
        w.set("numberOfEntries", s32(n));
        w.set("playerGridNumber", places[0]);
        w.set("canReplay", can_replay);
        w.course_label = setup_.course;
        w.race_label = q.race;
        w.player_car = q.car;
        w.set("Laps", setup_.laps);
        menu::fill_player_car(*menus_, w, race_->entry(0).label);
        if (sequence_ == "championship") {
            // The series' session (0x119918): the races run, whether this is its last.
            const menu::GameState& g = menus_->game();
            w.set("SessionNumber", g.series.races_run);
            w.set("IsFinalSession", g.series.race_count > 0 && g.series.races_run + 1 >= g.series.race_count ? 1 : 0);
            // The grid's Pts column (the page reads getPower: the work's +0x364, which holds each entrant's points so
            // far in a championship, 0x11A168; none before the first race).
            for (size_t i = 0; i < n; ++i) {
                const size_t entrant = i; // (the car's number is its entry's, as report_result numbers them)
                w.rows[size_t(places[i])].power = entrant < g.series.entrants.size() ? g.series.entrants[entrant].points : 0;
            }
            w.race_label = championship_race();
        }
        if ((sequence_ == "single_race" || sequence_ == "time_trial") && !quick_tune_filled_) fill_quick_tune(w);
        if (sequence_ != "single_race") {
            w.set("prize", 0);
            w.set("IsSessionFinished", 0);
            w.set("CourseLength", s32(race_->lap_length()));
            return;
        }
        // (IsBSpec and IsDryCourse: the sequence's start sets them, menu::start_quick_work)
    }

    // The Quick Tune's values as Arcade's race and time trial fill them once, before their first menus (0x111B50, 0x112FE8; the
    // sequence's work made anew, menu::start_quick_work, the same): no change of power or weight, the race's tire kind (12 on
    // snow) front and rear, the transmission and the aids as asked, the gearbox's slider of the player's car with its range,
    // whether the course is dry (the page's tire lists offered).
    // They are not filled again after a run: the page shows the choice made (its script reads them back).
    void fill_quick_tune(menu::QuickWork& w) {
        quick_tune_filled_ = true;
        const menu::RaceRequest& q = menus_->game().race;
        const int tire = setup_.course_kind == 3 ? 12 : q.tire;
        w.set("IsDryCourse", setup_.course_kind == 2 || setup_.course_kind == 3 ? 0 : 1); // (0x111B50's +0x48C: the page's tire lists)
        w.set("QuickTunePowerLevel", 0), w.set("QuickTuneWeightLevel", 0);
        w.set("QuickTuneFrontTireType", tire), w.set("QuickTuneRearTireType", tire);
        w.set("QuickTuneTransmission", q.manual ? 1 : 0);
        w.set("QuickTuneDrivingAssist", q.assist_asm ? 2 : q.assist_tcs ? 1 : 0);
        w.set("IsQuickTuned", 0);
        sim::GearSliderRange gears;
        if (db::SpecDb* sdb = app_.db(); sdb && !sdb->prologue() && app_.disc()) {
            try {
                const sim::Program program = sim::Program::load(*app_.disc());
                sim::Equipment eq;
                if (setup_.player_equipment) eq = *setup_.player_equipment;
                else if (!sim::stock_car(*sdb, program, setup_.car, eq)) eq = {};
                gears = sim::quick_tune_gears(*sdb, eq);
            } catch (const std::exception& e) {
                LOG_WARN("Drive: the Quick Tune's gears: %s", e.what());
            }
        }
        w.set("QuickTuneGearMaxSpeed", gears.value), w.set("QuickTuneGearMaxSpeedMin", gears.min), w.set("QuickTuneGearMaxSpeedMax", gears.max);
    }

    // Arcade's race and time trial: the Quick Tune chosen on their menus, onto the player's car as the run starts (0x111DC0,
    // 0x113248, after the aids: player_choice), when the page's OK set IsQuickTuned; then cleared. The car keeps it for the
    // sequence's next runs; the other cars are not touched.
    void apply_quick_tune() {
        if (!menus_ || (sequence_ != "single_race" && sequence_ != "time_trial")) return;
        db::SpecDb* sdb = app_.db();
        menu::QuickWork& w = menu::quick_work(menus_->game());
        if (!sdb || sdb->prologue() || !app_.disc() || w.get("IsQuickTuned") == 0) return;
        w.set("IsQuickTuned", 0);
        try {
            const sim::Program program = sim::Program::load(*app_.disc());
            sim::Equipment eq;
            if (setup_.player_equipment) eq = *setup_.player_equipment;
            else if (!sim::stock_car(*sdb, program, setup_.car, eq)) return;
            sim::QuickTune t;
            t.power_level = w.get("QuickTunePowerLevel"), t.weight_level = w.get("QuickTuneWeightLevel");
            t.front_tire = w.get("QuickTuneFrontTireType"), t.rear_tire = w.get("QuickTuneRearTireType");
            t.gear_top_speed = w.get("QuickTuneGearMaxSpeed");
            gt3r::Vfs* vfs = app_.vfs();
            sim::apply_quick_tune(*sdb, program, [vfs](const std::string& path) { return vfs->read(path); }, eq, t, setup_.course_kind);
            setup_.player_equipment = eq;
            race_->set_player_equipment(eq);
            LOG_INFO("Drive: the Quick Tune: power %d%%, weight %d%%, tire kinds %d / %d, gearbox slider %d", int(eq.b(sim::Equipment::PowerPct)),
                     int(eq.b(sim::Equipment::WeightPct)), int(sim::tire_kind(*sdb, eq, 0)), int(sim::tire_kind(*sdb, eq, 1)), int(eq.b(sim::Equipment::GearSlider)));
        } catch (const std::exception& e) {
            LOG_WARN("Drive: the Quick Tune: %s", e.what());
        }
    }

    // Back from the car's settings on the race's menus: the garage car's sheet in use, as the settings left it, is the
    // player's car from the next run on (its gears, parts and settings). Only here: the runs' own changes to the car
    // (Arcade's Quick Tune, Prologue's grip tires) stay for the sequence's next runs.
    void settings_back() {
        car_settings_ = false;
        const int slot = menus_->game().race.garage_slot;
        const std::optional<sim::Equipment> eq = menu::race_equipment(menus_->game(), slot);
        if (!eq || !race_ || (setup_.player_equipment && eq->bytes == setup_.player_equipment->bytes)) return;
        race_->set_player_equipment(*eq);
        setup_.player_equipment = eq;
        LOG_INFO("Drive: the player's car's settings changed on the race's menus (garage place %d)", slot);
    }

    // A run of the race: driven (mode 0), watched (1, B-spec) or a demonstration (watched, no result).
    // `shown`: the time trial's and free run's Demonstration (Race::begin_demonstration).
    void start_run(bool watched, bool demo = false, bool shown = false) {
        quick_ = false;
        spectator_ = watched;
        demo_ = demo;
        reported_ = false;
        replay_picture_.clear();
        if (menus_ && !sequence_.empty()) race_->set_bspec_book(menus_->game().race.bspec_book, menus_->game().race.bspec_course_marks);
        if (menus_ && !sequence_.empty()) race_->set_player_condition(menu::race_condition(menus_->game(), menus_->game().race.garage_slot));
        if (menus_ && sequence_ == "championship") {
            const auto& series = menus_->game().series;
            race_->set_last_race(series.race_count > 0 && series.races_run + 1 >= series.race_count);
        }
        race_->set_player(player_choice());
        if (menus_) race_->set_ghost_option(menu::settings_of(menus_->game()).ghost);
        if (menus_) race_->set_narration_option(menu::settings_of(menus_->game()).narration);
        if (shown) race_->begin_demonstration();
        else race_->begin_run(watched);
        clock_ = 0;
    }

    // What the player chose for his car, as the race's sequence takes it (0x10F770 for every sequence; 0x111DC0 / 0x113248 the
    // arcade's race and time trial from their menus; 0x10F848, 0x10F880 the others from the options).
    // `asked`: before the race's menus (their work not made yet): as the request has them.
    RaceWorld::PlayerChoice player_choice(bool asked = false) {
        if (!menus_) return setup_.player;
        RaceWorld::PlayerChoice c;
        const menu::GameSettings s = menu::settings_of(menus_->game());
        controllers_ = s.controllers; // (the Key Configuration, the vibration, the wheel's forces: the options' now)
        if (sequence_ == "single_race" && app_.db() && app_.db()->prologue()) {
            // Prologue's arcade, its settings popup's (0x10A360 with 0x402348): the stability control by the driving assist, the
            // traction control by the option word Status + 0x2F560 (the options' +0x50): 1 from their constructor (0x3FFA50)
            // and no other store to it found, so on.
            const menu::RaceRequest& q = menus_->game().race;
            c.automatic = q.manual == 0, c.asm_on = q.assist_type != 0, c.tcs_on = true;
        } else if (asked && (sequence_ == "single_race" || sequence_ == "time_trial")) {
            const menu::RaceRequest& q = menus_->game().race;
            c.automatic = q.manual == 0, c.asm_on = q.assist_asm != 0, c.tcs_on = q.assist_asm != 0 || q.assist_tcs != 0;
        } else if (sequence_ == "single_race" || sequence_ == "time_trial") {
            const menu::QuickWork& w = menu::quick_work(menus_->game());
            c.automatic = w.get("QuickTuneTransmission") == 0;
            const int assist = w.get("QuickTuneDrivingAssist"); // (0x110B90)
            c.asm_on = assist == 2, c.tcs_on = assist == 1 || assist == 2;
        } else {
            c.automatic = app_.db() && app_.db()->prologue() && is_license(sequence_) ? !s.license_manual : s.automatic;
        }
        if (setup_.scripted) c.automatic = c.automatic && setup_.player.automatic, c.asm_on = c.asm_on && setup_.player.asm_on, c.tcs_on = c.tcs_on && setup_.player.tcs_on;
        c.wheel_lock = s.steering_assist_kind(), c.wheel_aid = s.active_steering;
        const input::DeviceConfig& wheel = s.controllers.port[0].of(input::Device::Cheetah);
        c.wheel_strength = gt3r::s16(std::clamp(input::get_feedback(wheel, input::Device::Cheetah, "POWER"), 0, 2));
        c.wheel_assist = gt3r::s16(input::get_feedback(wheel, input::Device::Cheetah, "POWER_ASSIST"));
        return c;
    }

    // A run's end (0x388CC8: a race's or a B-spec race's, not a replay's): the player's view is the next race's first, the next
    // race of the sequence's and, through the options' view_type, the next race the menus start; ours exactly ([cameras] last_view).
    void keep_player_view() {
        if (!race_ || demo_ || sequence_ == "replay" || sequence_ == "race_view") return;
        const std::optional<int> view = race_->player_view();
        if (!view) return;
        setup_.view = *view;
        if (menus_) menus_->game().options["view_type"] = std::string(race::DriveCamera::option(*view));
        if (const std::string own = std::to_string(*view); app_.config().get("cameras", "last_view").value_or("") != own) {
            app_.config().set("cameras", "last_view", own);
            app_.save_config();
        }
        LOG_INFO("Drive: the player's view %d kept for the next race (view_type %s)", *view, race::DriveCamera::option(*view));
    }

    // The run is over (its results page left and its replay played, or the pause's Exit): its
    // result to Gran Turismo mode, then the sequence's menus.
    void run_over() {
        keep_player_view();
        if (setup_.qualify) return end_qualify(app_);
        // The photo drive's driven run (0x11ABE0, its command 1): its replay at once, with the photo pause; then its menus.
        if (sequence_ == "photo_drive" && !spectator_ && !demo_ && !photo_drive_replayed_ && race_->has_run()) {
            report_result();
            photo_drive_replayed_ = true;
            quick_ = false;
            race_->start_replay();
            return;
        }
        photo_drive_replayed_ = false;
        int can = spectator_ ? 2 : 1;
        // A license test's page after a demonstration has no Replay (0x11CED8: canReplay 0; ✔ 34-b3-demo, the Replay icon a
        // run added is gone after the demo), nor after a run that ended before 2 s on the race clock (0x11CE3C: 0x358440,
        // cond + 0xF898 / 3, under 2,001 ms). Both then load the test's settings again (0x1100D0: the test's demonstration file,
        // replay/license/<label>, its entry's transmission and aids, +0x1A0 .. +0x1A4, into the race information and its
        // equipment into the player's entry, the race's virtual 0x4D8), as the sequence did at its start: here the
        // demonstration's entries leave the race (end_demo) and every START takes the test's car (its pool's, the same
        // equipment as the demonstration's entry: replay.md) and the player's choices anew (0x10F880), so a short run leaves
        // nothing to undo.
        if (sequence_ == "license" && (demo_ || race::clock_ms(race_->flow().clock()) < 2001)) {
            can = 0;
            if (demo_) race_->end_demo();
        }
        // (The time trial's and free run's Demonstration: its run is not offered as the page's replay; ❓ not read.)
        if (demo_ && (sequence_ == "time_trial" || sequence_ == "freerun")) can = 0;
        report_result();
        if (session_kind() && !demo_) return enter_quick(can, false);
        enter_quick(can);
    }

    // The run's result as the sequence's result routine gives it (Runtime::race_finished; the
    // event's 0x114498, the license's 0x1105A8, the mission's 0x11C328, a course run's 0x115A90),
    // and the page's rows after the run (0x114390: in finishing order, the times, the player's
    // place).
    void report_result() {
        if (reported_ || demo_ || !menus_ || !race_->has_run()) return;
        reported_ = true;
        const race::RaceFlow& flow = race_->flow();
        const menu::RaceRequest& q = menus_->game().race;
        menu::QuickWork& w = menu::quick_work(menus_->game());
        menu::RaceResult r;
        r.race = q.race;
        r.watched = spectator_;
        r.course = q.course.empty() ? setup_.course : q.course;
        r.garage_slot = q.garage_slot;
        r.finished = flow.player_finished();
        r.place = std::max(0, flow.place(0) - 1);
        r.time_ms = r.finished ? u32(flow.run_ms(0)) : 0;
        r.distance_m = race_->player_distance();
        // The garage car's condition block as the step left it (Gran Turismo 4's step only: it started from the car's).
        if (const sim::Session* ss = race_->world().session(); ss && ss->gt4_rules() && setup_.player_condition && q.garage_slot >= 0) r.condition = ss->condition(0);
        r.bspec_distance_m = race_->bspec_distance();
        if (race_->aspec_race() && !r.watched) r.score = race_->aspec_taken();
        if (is_license(sequence_)) {
            r.kind = menu::RaceResult::Kind::License;
            // ❓ The test's grading: the time against the page's gold, silver and bronze times.
            const int level = prize_level();
            r.result = level == 0 ? "gold" : level == 1 ? "silver" : level == 2 ? "bronze" : "failed";
            r.name = entered_name_;
            if (r.finished && level <= 2) race_->ghost_run_graded(s64(r.time_ms));
        } else if (sequence_ == "mission") {
            r.kind = menu::RaceResult::Kind::Mission;
        } else if (sequence_ == "championship") {
            // A championship's race: the series' label and the race of it run now.
            r.kind = menu::RaceResult::Kind::Championship;
            r.series = q.race, r.race = championship_race();
        } else if (sequence_ == "solo_event") {
            r.kind = menu::RaceResult::Kind::Event;
        } else {
            r.kind = menu::RaceResult::Kind::Course;
            r.course_kind = sequence_ == "freerun" ? 1 : sequence_ == "practice" ? 3 : sequence_ == "photo_drive" ? 4 : sequence_ == "machinetest" ? 6 : 7;
            if (const s64 best = flow.car(0).best_lap_ms; best > 0) r.time_ms = u32(best);
        }
        if (const s64 best = flow.car(0).best_lap_ms; best > 0) r.best_lap_ms = u32(best);
        if (!race_->world().session_entries().empty()) r.equipment = race_->world().session_entries()[0].equipment;
        if (setup_.machine_test == 3 && r.finished) r.max_speed = race_->machine_speed().host(); // (the top speed test's, car +0x6CC)
        // A race the B-spec driver drove in: his record back for the book (0x468860), the car's class.
        if (const std::optional<std::array<u8, 0x40>> rec = race_->bspec_record()) {
            r.bspec_record = rec, r.bspec_class = race_->bspec_class(), r.bspec_course = setup_.bspec_course_known;
            r.bspec_start = race_->world_setup().bspec_book, r.bspec_start_marks = race_->world_setup().bspec_course_marks;
        }
        // Every car in finishing order.
        for (const race::RaceFlow::ResultRow& row : flow.results()) {
            menu::RaceResult::Finisher f;
            f.entry = int(row.car); // the car's number is its entry's (0 the player)
            f.car = race_->entry(row.car).label, f.paint = int(race_->entry(row.car).paint);
            f.finished = row.finished;
            if (row.finished) f.time_ms = u32(row.total_ms);
            r.order.push_back(std::move(f));
        }
        try {
            const s64 prize = menus_->race_finished(r); // (the single race keeps its course's best A-spec score: 0x111E98)
            if (session_kind()) w.set("prize", s32(std::clamp<s64>(prize, 0, 0x7FFFFFFF)));
        } catch (const std::exception& e) {
            LOG_WARN("Race result: %s", e.what());
        }
        // (The time trial's and the free run's BestTime: the result routine's, with the course ranking's insert.)
        // A machine test the car finished (0x115A90, its +0x5B6): the top speed test keeps the most of BestMaxSpeed and its top
        // speed as trunc((v x 60 x 60 + 5) / 10) (car +0x6CC, m/s: km/h x 100), the others the least of BestTime and the run's
        // time (0x35E3F0).
        if (sequence_ == "machinetest" && setup_.machine_test == 3) {
            if (r.finished) {
                using gt3r::ee::F;
                const F sixty = F::raw(0x42700000);
                const s32 v = s32(gt3r::ee::to_int((((race_->machine_speed() * sixty) * sixty + F::raw(0x40A00000)) / F::raw(0x41200000)).bits));
                if (v > w.get("BestMaxSpeed")) w.set("BestMaxSpeed", v);
            }
        } else if (sequence_ == "machinetest" || is_license(sequence_) || (menus_->is_prologue() && (sequence_ == "time_trial" || sequence_ == "freerun"))) {
            // (A license test's best is its run's time when it passed; the others' their best lap.)
            const s64 best = is_license(sequence_) ? (r.finished && r.result != "failed" ? s64(r.time_ms) : -1) : flow.car(0).best_lap_ms;
            s32 have = w.get("BestTime");
            // (A license page's Best: 0'00.000 before any run, then the visit's best passed time, its dashes until there is one:
            // the sequence 0x11CB38 keeps it from 0x157529FF and posts it after each run, 0x1105A8 taking a graded run's time.)
            if (is_license(sequence_) && have == 0) w.set("BestTime", have = menu::QuickWork::kNoTime);
            if (best > 0 && (have <= 0 || have == menu::QuickWork::kNoTime || best < have)) w.set("BestTime", s32(best));
        }
        // A mission's sequence (0x11BB60) counts its session over only when the player's car finished (its +0x5B6): then
        // the result routine 0x11C328 and the rows; a run left by the pause's Exit (end code 2), timed out or not finished
        // records the attempt (0x11C2E0) and goes back to the mission's page with Replay and Save (canReplay).
        // (✔ The original's mission 1 exited: its page again with the two icons added, reference 21-gtmode-deep.)
        if (session_kind() && !(sequence_ == "mission" && !r.finished)) {
            // The rows in finishing order with their times; a run the player did not finish: no times.
            const std::vector<race::RaceFlow::ResultRow> rows = flow.results();
            const std::vector<menu::QuickRow> kept = w.rows; // (the result routine's: a championship's points, 0x11A168)
            w.rows.assign(rows.size(), menu::QuickRow{});
            for (size_t i = 0; i < rows.size(); ++i) {
                menu::QuickRow& row = w.rows[i];
                if (i < kept.size()) row.power = kept[i].power, row.weight = kept[i].weight;
                row.car = race_->entry(rows[i].car).label, row.paint = int(race_->entry(rows[i].car).paint);
                row.time_ms = r.finished && rows[i].finished ? rows[i].total_ms : menu::QuickWork::kNoTime;
                if (rows[i].car == 0) w.set("playerGridNumber", s32(i));
            }
            w.set("IsSessionFinished", 1);
        }
    }

    // The guide page's picture of the buttons is not drawn (✔ the original's; ❓ why its face is not).
    void hide_guide_buttons() {
        const std::function<void(const std::shared_ptr<menu::LiveWidget>&)> hide = [&](const std::shared_ptr<menu::LiveWidget>& w) {
            if (!w) return;
            if (w->is("ImageFace") && w->name == "ButtonTex") w->set_property("visible", script::Value::integer(0));
            for (const std::shared_ptr<menu::LiveWidget>& c : w->children) hide(c);
        };
        for (const std::shared_ptr<menu::LiveWidget>& page : menus_->open_pages()) hide(page);
    }

    // The guide film's page told its scene is over: its script's end (COMMAND_CONTINUE).
    void end_guide() {
        const std::function<bool(const std::shared_ptr<menu::LiveWidget>&)> tell = [&](const std::shared_ptr<menu::LiveWidget>& w) {
            if (!w) return false;
            if (w->is("SceneViewFace")) {
                auto e = std::make_shared<menu::Object>("MScriptEvent");
                e->set("module", menu::widget_value(w->self()));
                e->set("function", script::Value::string("onSceneViewFinish"));
                menus_->push_event(menu::object_value(e));
                return true;
            }
            for (const std::shared_ptr<menu::LiveWidget>& c : w->children)
                if (tell(c)) return true;
            return false;
        };
        for (const std::shared_ptr<menu::LiveWidget>& page : menus_->open_pages())
            if (tell(page)) {
                guide_told_ = true;
                return;
            }
    }

    void update_quick(App& app, const MenuInput& m, double dt) {
        try {
            // The Options (app/options_tiles.h): Screen and Settings ask, OK opens ours over the race.
            options_tiles_.tidy(*menus_);
            send_menu_keys(*menus_, m);
            if (painter_) painter_->pointer(app, *menus_); // (taps and drags on the pages, as on the menus' own screen)
            options_tiles_.take_accept(*menus_);
            menus_->set_pad(menu_runtime_pad(app.menu_pad())); // (the pad as the pages read it: the Analyzer's sticks)
            menus_->update();
            options_tiles_.tidy(*menus_); // (drawn as ours after the page's own changes this picture)
            if (const OptionsTiles::Tile tile = options_tiles_.take_wanted(); tile == OptionsTiles::Tile::Screen) return app.push(make_settings_screen(app, kDisplayPage));
            else if (tile == OptionsTiles::Tile::Controller) return app.push(make_controls_screen(app, 0, true, ControlsSection::Top, running_game_options(menus_->game())));
        } catch (const std::exception& e) {
            menus_->note(std::string("stopped: ") + e.what());
            return leave_to_menus(app);
        }
        clock_ += dt;
        for (int n = 0; clock_ >= kStep && n < 4; ++n) clock_ -= kStep, race_->step({}, true);
        clock_ = std::min(clock_, double(kStep));
        if (guide_page_ && !guide_told_) hide_guide_buttons();
        // The guide film ends with the recording or on Start (✔ "スタートボタンを押すと終了します").
        if (guide_page_ && !guide_told_ && (race_->guide_done() || m.pressed(PadButton::Start))) end_guide();
        if (!menus_->finished()) return;
        menu::QuickWork& w = menu::quick_work(menus_->game());
        if (option_ && loading_ghost_) {
            loading_ghost_ = false;
            if (std::string& path = menus_->game().replay_file; !path.empty()) {
                try {
                    std::ifstream in(path, std::ios::binary);
                    const Bytes b((std::istreambuf_iterator<char>(in)), {});
                    const std::optional<Bytes> body = save::unscramble(b, 0, save::FileKind::Replay);
                    std::string why;
                    const std::optional<replay::Demonstration> d = body && app.disc() ? replay::Demonstration::parse(*body, sim::Program::load(*app.disc()), &why) : std::nullopt;
                    if (d && race_->load_ghost(*d)) LOG_INFO("Drive: the ghost loaded from %s (%d ms)", path.c_str(), d->time_ms);
                    else LOG_WARN("Drive: the best lap replay %s does not load%s%s", path.c_str(), why.empty() ? "" : ": ", why.c_str());
                } catch (const std::exception& e) {
                    LOG_WARN("Drive: the best lap replay %s: %s", path.c_str(), e.what());
                }
                path.clear();
            }
        }
        if (logger_) return logger_back(app, w);
        if (option_ && car_settings_) settings_back();
        if (option_) return menus_->game().pending_replay.reset(), enter_quick(w.get("canReplay"), false);
        // The command the scripts chose (the sequences' tables: docs/formats/race_flow.md).
        const std::string command = w.take_command();
        menus_->game().during_quick_menu = false;
        const bool session_over = session_kind() && w.get("IsSessionFinished") == 1;
        if ((command == "COMMAND_START" || command == "COMMAND_SPECTATOR") && session_over) {
            // A Gran Turismo mode race already run: the page as before a race, no run.
            enter_quick(0);
        } else if (command == "COMMAND_START") {
            apply_quick_tune();
            start_run(setup_.scripted && setup_.bspec);
        } else if (command == "COMMAND_SPECTATOR") {
            apply_quick_tune();
            start_run(true);
        } else if (command == "COMMAND_CONTINUE" && guide_page_) {
            enter_quick(last_can_replay_, false);
        } else if (command == "COMMAND_DEMONSTRATION" && prologue_hud_ && is_license(sequence_)) {
            enter_quick(last_can_replay_, false, true);
        } else if (command == "COMMAND_DEMONSTRATION" && (sequence_ == "time_trial" || sequence_ == "freerun")) {
            // Japan's time trial and free run pages (0x112A70, 0x1172E8): the player's car and settings (the time trial's quick tune
            // too), run in race mode 4; nothing of the run is kept.
            apply_quick_tune();
            start_run(false, true, true);
        } else if (command == "COMMAND_DEMONSTRATION") {
            // The test's recorded run (the event's label names its file), else the computer drives.
            const std::string code = license_code();
            quick_ = false, spectator_ = false, demo_ = true, reported_ = false, clock_ = 0;
            if (!race_->begin_demo(app, code)) start_run(true, true);
        } else if (command == "COMMAND_REPLAY" && race_->has_run()) {
            quick_ = false;
            race_->set_narration_option(menu::settings_of(menus_->game()).narration);
            race_->start_replay();
        } else if ((command == "COMMAND_SAVE_REPLAY" || (prologue_hud_ && command == "COMMAND_SAVE_GHOST")) && race_->has_run()) {
            // Save Replay (Prologue's Save Ghost too): the program's project labomode on its save page (MODE_SAVE_FULL_REPLAY: "Create new file" or over
            // one there, a title typed), here into the data folder's replays; then the menus again.
            pend_replay(app);
            if (menus_->is_prologue()) { // (no labomode there: its memcard project's save page is not run, the file is written at once)
                menus_->game().pending_replay->save("", "");
                menus_->game().pending_replay.reset();
                enter_quick(w.get("canReplay"), !session_over);
            } else {
                option_ = true;
                menus_->game().next_menu_arg = "MODE_SAVE_FULL_REPLAY";
                menus_->start_project("labomode");
            }
        } else if (command == "COMMAND_SAVE_GHOST" && !prologue_hud_ && race_->ghost_available()) {
            // Save Best Lap Replay (0x112B50, 0x11CF78): labomode's save page in MODE_SAVE_BESTLAP_REPLAY with the ghost's lap.
            pend_replay(app, true);
            option_ = true;
            menus_->game().next_menu_arg = "MODE_SAVE_BESTLAP_REPLAY";
            menus_->start_project("labomode");
        } else if (command == "COMMAND_LOAD_GHOST") {
            // Load Best Lap Replay: the program's project labomode on its load page (0x11CF08, 0x10FEE8: next_menu_arg
            // MODE_LOAD_BESTLAP_REPLAY: the best lap replays of this course and car), then the menus again; the replay chosen is the
            // ghost (load_ghost: update_quick on the way back).
            option_ = true, loading_ghost_ = !prologue_hud_;
            menus_->game().replay_file.clear();
            menus_->game().ghost_course = setup_.course, menus_->game().ghost_car = race_->world().setup().entries[0].label;
            menus_->game().next_menu_arg = "MODE_LOAD_BESTLAP_REPLAY";
            menus_->start_project(prologue_hud_ ? "memcard" : "labomode");
        } else if (command == "COMMAND_LOGGER" && !prologue_hud_ && race_) {
            // The Analyzer (0x10FEE8): the project logger with the race's two tracks; CanLogger kept to be put back.
            logger_ = true, logger_load_ = -1, logger_can_ = w.get("CanLogger"), logger_loaded_a_ = false;
            open_logger();
        } else if (command == "COMMAND_OPTION" || command == "COMMAND_SETTINGS") {
            // The options, or the car's settings (the project `setting`), then the menus again.
            option_ = true, car_settings_ = command == "COMMAND_SETTINGS";
            menus_->start_project(command == "COMMAND_OPTION" ? "option" : "setting");
        } else if (command == "COMMAND_FREE_QUALIFY" && sequence_ == "championship" && !setup_.qualify) {
            free_qualify(app);
        } else if (command == "COMMAND_NEXT_RACE" && next_race(app)) {
            // The series' or license's next race at once: its menus (0x119428, 0x10FCD0).
        } else if (command == "COMMAND_EXIT" || command == "COMMAND_NOTHING" || command == "COMMAND_RETIRE_CHAMPIONSHIP" || command == "COMMAND_NEXT_RACE" ||
                   command == "COMMAND_RETURN_MENU") {
            if (sequence_ == "championship") {
                // The series kept to go on later (left before its last race), or closed (retired,
                // or run to its end): 0x119BD8.
                menu::GameState& g = menus_->game();
                const bool over = g.series.race_count > 0 && g.series.races_run >= g.series.race_count;
                if (command == "COMMAND_RETIRE_CHAMPIONSHIP" || over) g.suspend_series(false);
                else if (command == "COMMAND_EXIT") g.suspend_series(true);
            }
            leave_to_menus(app);
        } else {
            // (Saving and loading replays and ghosts and the logger are not done here: the menus again.)
            enter_quick(w.get("canReplay"), !session_over);
        }
    }

    // ---- The Analyzer (the sequence's side, 0x10FEE8): the project logger; leaving it with a track to load (its
    // load_track 0 or 1) the card's best lap replays (labomode, MODE_LOAD_BESTLAP_REPLAY), CanLogger 1 when one was loaded,
    // and the logger again; leaving it otherwise the race's menus again with CanLogger as it was.
    void open_logger() {
        auto src = std::make_shared<menu::LoggerSource>();
        for (int t = 0; t < 2; ++t) {
            const Race::GhostLap* lap = race_->logger_lap(t);
            menu::LoggerTrackInfo& i = src->info[size_t(t)];
            i.has = lap && lap->seed && !lap->frames.empty();
            i.car = race_->world().car_label(0), i.ms = lap ? lap->ms : -1;
            if (const menu::QuickWork& w = menu::quick_work(menus_->game()); !w.rows.empty() && w.rows[0].power > 0) i.power = w.rows[0].power;
        }
        Race* race = race_.get();
        src->lap = [race](int t) { return race->logger_run(t); };
        src->course_length = race_->lap_length();
        src->course_label = setup_.course;
        std::tie(src->race_mode_label, src->race_mode_subnumber) = race_mode();
        menus_->game().logger = src;
        menus_->start_project("logger");
    }
    void logger_back(App& app, menu::QuickWork& w) {
        menu::GameState& g = menus_->game();
        if (logger_load_ >= 0) {
            // Back from the card's list: the file chosen loaded into the track (0x10FFE4 .. 0x110030).
            const int t = logger_load_;
            logger_load_ = -1;
            if (std::string& path = g.replay_file; !path.empty()) {
                try {
                    std::ifstream in(path, std::ios::binary);
                    const Bytes b((std::istreambuf_iterator<char>(in)), {});
                    const std::optional<Bytes> body = save::unscramble(b, 0, save::FileKind::Replay);
                    std::string why;
                    const std::optional<replay::Demonstration> d = body && app.disc() ? replay::Demonstration::parse(*body, sim::Program::load(*app.disc()), &why) : std::nullopt;
                    if (d && race_->load_logger_track(*d, t)) {
                        w.set("CanLogger", 1);
                        if (t == 0) logger_loaded_a_ = true;
                        LOG_INFO("Drive: the Analyzer's Track %c loaded from %s (%d ms)", t == 0 ? 'A' : 'B', path.c_str(), d->time_ms);
                    } else LOG_WARN("Drive: the best lap replay %s does not load%s%s", path.c_str(), why.empty() ? "" : ": ", why.c_str());
                } catch (const std::exception& e) {
                    LOG_WARN("Drive: the best lap replay %s: %s", path.c_str(), e.what());
                }
                path.clear();
            }
            return open_logger();
        }
        if (g.logger && g.logger->load_track >= 0) {
            logger_load_ = g.logger->load_track;
            g.replay_file.clear();
            g.ghost_course = setup_.course, g.ghost_car = race_->world().setup().entries[0].label; // (the race's course and car's files)
            g.next_menu_arg = "MODE_LOAD_BESTLAP_REPLAY";
            menus_->start_project("labomode");
            return;
        }
        logger_ = false;
        g.logger.reset();
        w.set("CanLogger", logger_can_);
        if (logger_loaded_a_) {
            // (0x10FEE8 after its loop, 0x3EB0D0: the run's replay, best lap and logger gone)
            logger_loaded_a_ = false;
            race_->forget_laps();
            w.set("canSaveGhost", 0), w.set("CanLogger", 0), w.set("canReplay", 0);
        }
        enter_quick(w.get("canReplay"), false);
    }
    bool logger_ = false;  // the Analyzer's pages (or its card list) are up
    int logger_load_ = -1; // the track the card's list loads into
    s32 logger_can_ = 0;   // CanLogger before it
    bool logger_loaded_a_ = false; // a file was loaded into Track A

    // FREE_QUALIFY (0x119310 .. 0x119420): a free practice of the race's field (RaceFreePractice on the race's information,
    // driven in mode 0: no laps, no hold, the pause's Exit ends it), then every car's best lap sorts the grid (0x3EE808) unless
    // the player made no time, the race again behind the menus (mode 4) and the page filled again (0x119918).
    void free_qualify(App& app) {
        qualify_saved_ = {setup_.laps, setup_.start, setup_.start_seconds, setup_.start_given};
        setup_.qualify = true, setup_.laps = 0, setup_.start = race::StartType::None, setup_.start_given = true;
        result_.reset(), result_tried_ = false, reported_ = false;
        hud_.reset(), race_.reset();
        start(app);
        if (!race_) return;
        start_run(false);
    }
    void end_qualify(App& app) {
        std::vector<s64> best;
        for (size_t i = 0; i < race_->flow().car_count(); ++i) best.push_back(race_->flow().car(i).best_lap_ms);
        setup_.qualify = false;
        std::tie(setup_.laps, setup_.start, setup_.start_seconds, setup_.start_given) = qualify_saved_;
        if (!best.empty() && best[0] > 0) {
            setup_.grid_slots = race::qualify_places(best);
            std::string line;
            for (size_t i = 0; i < best.size(); ++i) line += " " + std::to_string(best[i]) + "->" + std::to_string(setup_.grid_slots[i]);
            LOG_INFO("Drive: Free Qualify's grid by best laps (ms -> place):%s", line.c_str());
        }
        result_.reset(), result_tried_ = false, reported_ = false;
        hud_.reset(), race_.reset();
        start(app);
        if (!race_) return;
        enter_quick(0);
    }
    std::tuple<int, race::StartType, int, bool> qualify_saved_{};

    // NEXT_RACE: a championship's next race (0x119428: when the series has one, the race rebuilt on
    // its course with the same entrants, the menus before it) or a license's next test (the license
    // sequence ends with NEXT_RACE and 0x10FCD0 names the next test, run at once). False when there
    // is none: the sequence ends.
    bool next_race(App& app) {
        if (!menus_) return false;
        menu::GameState& g = menus_->game();
        menu::RaceRequest q = g.race;
        LOG_INFO("Drive: NEXT_RACE in the %s sequence after %s", sequence_.c_str(), q.race.c_str());
        // The next race's laps: its own row's. They stay out of the menus' request, whose laps are the scripts' (none in
        // Gran Turismo mode): a later event's race takes its own row's laps, not this race's.
        int laps = 0;
        if (sequence_ == "championship") {
            if (g.series.race_count <= 0 || g.series.races_run >= g.series.race_count) return false;
            // The series' next race (the series' label with the race's number): its course and laps.
            db::SpecDb* sdb = app.db();
            if (!sdb) return false;
            gt3r::Vfs* vfs = app.vfs();
            const db::RaceEvents events(*sdb, [vfs](const std::string& path) { return vfs->read(path); });
            const std::optional<db::RaceEvent> e = events.event(championship_race());
            if (!e || e->course.empty()) return false;
            q.course = e->course;
            laps = e->laps;
        } else if (sequence_ == "license") {
            if (!menu::next_license_request(*menus_, q)) {
                LOG_WARN("Drive: no test after %s: the sequence ends", q.race.c_str());
                return false;
            }
            if (q.course.empty() || q.car.empty()) {
                LOG_WARN("Drive: the next test %s has no %s: the sequence ends", q.race.c_str(), q.course.empty() ? "course" : "car");
                return false;
            }
            laps = std::exchange(q.laps, g.race.laps); // (a Prologue test's are its row's: menu::complete_race_request)
            // The test's own run loop ends here (0x11CB38 puts its day, 0x110800); the next test's starts afresh (its best,
            // its day).
            g.end_race_sequence();
            g.race_session = {};
            g.race_session.sequence = sequence_, g.race_session.license_open = true;
            menu::start_quick_work(*menus_, q);
        } else {
            return false;
        }
        g.race = q;
        // The race again on the new course: a championship's with the same entrants, a test with its own car and field.
        report();
        setup_.course = q.course, setup_.race = q.race;
        if (laps > 0) setup_.laps = db::event_laps(laps);
        if (sequence_ == "license") {
            setup_.car = q.car, setup_.paint = u32(std::max(0, q.paint)), setup_.player_equipment.reset(), setup_.player_condition.reset(), test_car(app, setup_, q);
            // The next test's own field, not the last test's: a pace car test's cars from its pool, else the player's car alone.
            setup_.opponents.clear(), setup_.opponent_equipment.clear(), setup_.paints.clear(), setup_.grid_slots.clear();
            setup_.cars = 1;
            int grid = 0;
            if (test_with_cars(app, setup_, grid)) {
                if (grid > 1) setup_.cars = grid;
                draw_grid(app, setup_, q);
            }
        }
        if (sequence_ == "championship") { // the start places from the second race on (0x3EE9F8); the entries keep their numbers
            std::vector<std::pair<std::string, std::optional<sim::Equipment>>> entries{{setup_.car, setup_.player_equipment}};
            for (size_t i = 0; i < setup_.opponents.size(); ++i)
                entries.emplace_back(setup_.opponents[i], i < setup_.opponent_equipment.size() ? setup_.opponent_equipment[i] : std::nullopt);
            setup_.grid_slots = g.series.races_run >= 1 ? menu::championship_grid_places(*menus_, entries) : std::vector<int>{};
        }
        const bool is_mod_course = app.db() && app.db()->mod_course(setup_.course) != nullptr;
        if (!is_mod_course && !app.vfs()->exists("crs/" + setup_.course) && setup_.course.rfind("r_", 0) == 0) setup_.course = setup_.course.substr(2);
        apply_course_start(app, setup_, true);
        result_.reset(), result_tried_ = false, reported_ = false;
        hud_.reset(), race_.reset();
        start(app);
        if (!race_) {
            LOG_WARN("Drive: the next race %s did not start (%s): the sequence ends", q.race.c_str(), error_.c_str());
            return false;
        }
        LOG_INFO("Drive: on to the next race, %s", q.race.c_str());
        enter_quick(0);
        return true;
    }

    // The music's caption for a replay: the playing piece's title and artist from the streamed
    // music's index (bgm/<region>/ads.inf).
    void music_caption(App& app) {
        caption_title_.clear(), caption_artist_.clear();
        audio::RaceSound* sound = race_->sound();
        audio::AppSound* app_sound = app.sound();
        caption_for_ = sound ? sound->report().music : std::string();
        if (caption_for_.empty()) caption_for_ = "-";
        if (sound && sound->now_playing().yours()) { // (one of the player's songs: its tags)
            sound->song_info(sound->now_playing(), caption_title_, caption_artist_);
            return;
        }
        if (!sound || !app_sound) return;
        const std::string& file = sound->report().music;
        const std::string base = file.substr(file.find_last_of("/\\") + 1);
        for (const auto& group : app_sound->library().streams().groups)
            for (const sound::MusicRecord& r : group)
                if (!base.empty() && (r.file == base || r.file + ".ads" == base || base.rfind(r.file, 0) == 0)) {
                    caption_title_ = r.title, caption_artist_ = r.artist;
                    return;
                }
    }

    // The race's mode by the program's names (0x6A0020) and its number (the license tests' and missions'), as a replay
    // file and the Analyzer's page name it.
    std::pair<std::string, int> race_mode() const {
        const menu::RaceRequest& q = menus_->game().race;
        std::pair<std::string, int> m{"NOTHING", -1};
        static const std::pair<const char*, const char*> kModes[] = {
            {"single_race", "ARCADE_SINGLE_RACE"}, {"time_trial", "ARCADE_TIME_TRIAL"},    {"solo_event", "GTMODE_EVENT_RACE"}, {"championship", "GTMODE_CHAMPIONSHIP"},
            {"freerun", "GTMODE_FREE_RUN"},        {"practice", "GTMODE_FREE_PRACTICE"}, {"mission", "GTMODE_LICENSE_MISSION"},
            {"photo_drive", "GTMODE_EVENT_RACE"}, // (the race's +0xD68 13: ✔ a photo of the original's photo drive)
        };
        m.first = "NOTHING";
        for (const auto& [sequence, mode] : kModes)
            if (sequence_ == sequence) m.first = mode;
        if (sequence_ == "machinetest") // ("mt400_testcourse")
            m.first = q.race.find("mt1000") != q.race.npos ? "GTMODE_MACHINE_TEST_0_1000" : q.race.find("mtmax") != q.race.npos ? "GTMODE_MACHINE_TEST_MAX_SPEED" : "GTMODE_MACHINE_TEST_0_400";
        const std::string label = q.race.size() > 7 ? q.race.substr(q.race.size() - 7) : q.race; // "l0b0001"
        if (is_license(sequence_)) {
            static const std::pair<const char*, const char*> kTests[] = {{"l0b", "GTMODE_LICENSE_B"},   {"l0a", "GTMODE_LICENSE_A"}, {"lib", "GTMODE_LICENSE_IB"},
                                                                        {"lia", "GTMODE_LICENSE_IA"}, {"l0s", "GTMODE_LICENSE_S"}, {"l0c", "GTMODE_LICENSE_COFFEE_BREAK"}};
            m.first = "GTMODE_LICENSE";
            for (const auto& [prefix, mode] : kTests)
                if (label.rfind(prefix, 0) == 0) m.first = mode;
        }
        if ((is_license(sequence_) || sequence_ == "mission") && label.size() == 7) m.second = std::atoi(label.c_str() + 3);
        return m;
    }

    // The run for the menus' save page (menu::GameState::pending_replay; the modes by the program's names, 0x6A0020; ❓ the
    // number given for the license tests and missions alone).
    void pend_replay(App& app, bool best_lap = false) {
        const menu::RaceRequest& q = menus_->game().race;
        auto pending = std::make_shared<menu::GameState::PendingReplay>();
        auto file = std::make_shared<race::ReplayFile>(race_->replay_file(sequence_, q.race));
        std::tie(pending->mode, pending->submode) = race_mode();
        pending->course = file->course, pending->car = file->cars.empty() ? std::string() : file->cars[0].label;
        if (race_->flow().player_finished()) pending->time_ms = u32(race_->flow().run_ms(0));
        if (best_lap && race_->ghost_best()) pending->time_ms = u32(race_->ghost_best()->ms), pending->best_lap = true;
        pending->bspec = spectator_, pending->picture = replay_picture_;
        file->mode = pending->mode, file->submode = pending->submode, file->time_ms = pending->time_ms, file->bspec = pending->bspec, file->picture = replay_picture_;
        pending->kb = int((file->encode().size() + 1023) / 1024);
        pending->save = [this, &app, file](const std::string& title, const std::string& path) {
            file->title = title;
            return write_replay(app, *file, path);
        };
        if (best_lap) {
            // Save Best Lap Replay: the program's GhostData in a card's folder (save/best_lap_card.h), beside the game's save.
            const Bytes data = race_->ghost_recording();
            pending->kb = int((save::scrambled_size(data.size()) + 0x100 + 1023) / 1024) + 2;
            save::ReplayParticulars p;
            if (db::SpecDb* sdb = app.db()) {
                const db::Labels *cars = sdb->labels("GENERIC_CAR"), *courses = sdb->labels("COURSE");
                if (const std::optional<u32> id = cars ? cars->id(pending->car) : std::nullopt) p.car = u64(cars->table_id) << 32 | *id;
                if (const std::optional<u32> id = courses ? courses->id(pending->course) : std::nullopt) p.course = u64(courses->table_id) << 32 | *id;
            }
            p.car_name = race_->world().car_short_name(0);
            p.course_label = pending->course, p.time_ms = pending->time_ms, p.submode = pending->submode, p.license = is_license(sequence_);
            for (size_t m = 0; m < std::size(save::kReplayModes); ++m)
                if (pending->mode == save::kReplayModes[m]) p.mode = int(m);
            const std::string icon = is_license(sequence_) ? "icon/GT4_Rep_to_license.ico" : sequence_ == "time_trial" ? "icon/GT4_Rep_tt1.ico" : "icon/GT4_Rep_to_race.ico";
            pending->save = [&app, data, p, icon, this](const std::string& title, const std::string& path) {
                save::ReplayParticulars q = p;
                q.title = title;
                const std::string card = menus_->data_dir().empty() ? std::string() : menus_->data_dir() + "/memorycard";
                const std::string product = menus_->config().product.empty() ? std::string("BASCUS-97328") : menus_->config().product;
                gt3r::Vfs* vfs = app.vfs();
                const save::GameSave::Reader disc = [vfs](const std::string& path) { return vfs->read(path); };
                std::string folder;
                const std::string over = path.empty() ? std::string() : std::filesystem::path(path).filename().string();
                const save::Result r = save::write_best_lap(card, product, disc, data, q, icon, "Best lap replay", over, &folder);
                LOG_INFO("Drive: the best lap replay saved to %s/%s: %s (%zu bytes)", card.c_str(), folder.c_str(), save::result_name(r), data.size());
                return r == save::Result::Ok;
            };
        }
        menus_->game().pending_replay = pending;
    }

    // The last run as a file of the data folder's `replays` (the Drive screen plays one with
    // GT4R_RACE="replay_file=<path>").
    void save_replay(App& app) {
        const menu::RaceRequest* q = menus_ ? &menus_->game().race : nullptr;
        write_replay(app, race_->replay_file(sequence_, q ? q->race : std::string()), {});
    }
    bool write_replay(App& app, const race::ReplayFile& file, const std::string& over) {
        const std::string folder = app.save_dir() + "/replays";
        SDL_CreateDirectory(folder.c_str());
        char stamp[32];
        const std::time_t now = std::time(nullptr);
        std::strftime(stamp, sizeof stamp, "%Y%m%d-%H%M%S", std::localtime(&now));
        const std::string path = over.empty() ? folder + "/" + setup_.course + "-" + stamp + ".gt4rrep" : over;
        const Bytes b = file.encode();
        if (std::FILE* fp = std::fopen(path.c_str(), "wb")) {
            std::fwrite(b.data(), 1, b.size(), fp);
            std::fclose(fp);
            last_saved_ = path;
            LOG_INFO("Drive: the replay saved to %s (%zu bytes)", path.c_str(), b.size());
            return true;
        }
        LOG_WARN("Drive: cannot write %s", path.c_str());
        return false;
    }

    // The race sequence is over: the menus go on where the scripts said (their next project), as
    // after the program's sequence routine (last_sequence = the race's, next_sequence = menu).
    void leave_to_menus(App& app) {
        quick_ = false;
        if (menus_) {
            menu::GameState& g = menus_->game();
            if (setup_.playlist) playlist_to(*setup_.playlist, g.bgm_playlist);
            pictures_to_options(g.options);
            keep_player_view();
            g.during_quick_menu = false;
            g.next_sequence.clear();
            g.last_sequence = sequence_;
            // The Replay Theater's play list: its next replay, unless the player ended this one (menu::play_list_next).
            if (sequence_ == "replay") menu::play_list_next(*menus_, false, replay_quit_ || !saved_replay_);
            // A replay the Replay Theater played: the theater again (the load_replay sequence's loop, 0x10CA50), not the
            // major menu project, which there is labomode on its first page, the photo album.
            if (sequence_ == "replay" && g.next_menu_project.empty() && menus_->sequence() == "load_replay")
                menus_->ask_replay_theater();
            if (g.next_menu_project.empty()) g.next_menu_project = g.major_menu_project;
            if (!menus_->finished()) menus_->finish();
        }
        report();
        app.pop();
    }

    // A championship's race now: the series' label ("..._0500") with the race's number for its last
    // two digits (the races run + 1).
    std::string championship_race() const {
        const menu::GameState& g = menus_->game();
        const std::string& label = g.race.race;
        if (label.size() < 2) return label;
        char n[8];
        std::snprintf(n, sizeof n, "%02d", std::clamp(g.series.races_run + 1, 1, 99));
        return label.substr(0, label.size() - 2) + n;
    }

    // The test's title: "License B-1" from its race code (usl0b0001 or l0b0001: a region's two letters, 'l', '0' or
    // 'i' for the international class, the class letter, the number; ❓ the program's own title routine is not read).
    std::string license_title() const {
        const std::string code = menus_ ? menus_->game().race.race : std::string();
        const size_t l = code.size() > 2 && code[2] == 'l' ? 2 : 0;
        if (code.size() < l + 7 || code[l] != 'l') return "License";
        std::string cls;
        if (code[l + 1] == 'i') cls += 'I';
        cls += char(std::toupper(static_cast<unsigned char>(code[l + 2])));
        return "License " + cls + "-" + std::to_string(std::atoi(code.c_str() + code.size() - 4));
    }

    // Prologue's license record (prologue_natives.cpp) through the menus' script: the test's unit's method with a number.
    int license_call(const char* method, s32 arg) {
        if (!menus_) return -1;
        script::Vm& vm = menus_->vm();
        const script::Value lic = vm.attribute(vm.lookup("game"), "license");
        if (!lic.p) return -1;
        const script::Value code[1] = {script::Value::string(menus_->game().race.race)};
        const script::Value get = vm.attribute(lic, "getUnit");
        const script::Value unit = get.kind == script::Kind::Function ? vm.call(get, code) : script::Value{};
        const script::Value m = unit.p ? vm.attribute(unit, method) : script::Value{};
        if (m.kind != script::Kind::Function) return -1;
        const script::Value a[1] = {script::Value::integer(arg)};
        const script::Value r = vm.call(m, a);
        return r.kind == script::Kind::Int ? int(r.i) : -1;
    }
    std::string license_name() {
        if (!menus_) return {};
        script::Vm& vm = menus_->vm();
        const script::Value lic = vm.attribute(vm.lookup("game"), "license");
        const script::Value m = lic.p ? vm.attribute(lic, "getDefaultName") : script::Value{};
        if (m.kind != script::Kind::Function) return {};
        const script::Value r = vm.call(m, {});
        return r.kind == script::Kind::String ? r.as_string() : std::string();
    }
    void set_license_name(const std::string& name) {
        if (!menus_) return;
        script::Vm& vm = menus_->vm();
        const script::Value lic = vm.attribute(vm.lookup("game"), "license");
        const script::Value m = lic.p ? vm.attribute(lic, "setDefaultName") : script::Value{};
        const script::Value a[1] = {script::Value::string(name)};
        if (m.kind == script::Kind::Function) vm.call(m, a);
    }

    // The race code that names the test's demonstration (the event's label).
    std::string license_code() const { return !menus_ || menus_->game().race.race.empty() ? setup_.race : menus_->game().race.race; }

    // The license test's results page is up (its live inset of the race).
    bool license_page() const { return is_license(sequence_) && results_shown() && result_; }

    // The test's grade (the movie's PrizeLevel: 0 gold, 1 silver, 2 bronze, 3 failed) by the time
    // against the page's three times; ❓ the test's own rules (a cone touched, the course left, the
    // car not stopped) are not read: the time alone.
    int prize_level() const {
        const menu::QuickWork& w = menu::quick_work(menus_->game());
        const race::RaceFlow& f = race_->flow();
        if (!f.player_finished() || race_->license_failed()) return 3;
        const s64 t = f.run_ms(0);
        (void)w;
        const s64 g = test_time(0), sv = test_time(1), b = test_time(2);
        auto known = [](s64 v) { return v > 0; };
        // (Prologue's tests may have no bronze time: any finish is bronze then, as the original's lesson 1; a test of no time
        // at all has no grade)
        if (prologue_hud_) // (0x3C1050)
            return race::prologue::grade({g, sv, b}, t, race_->license_judge().rules(), race_->graded_place(), race_->mileage(), mileage_wanted_);
        if (!known(b) && !known(g) && !known(sv)) return 3; // (ours: a test whose times are not read is not graded)
        // The license's end (0x3F8AB0, a test without other cars): gold, silver, bronze in turn, the first whose time the run
        // is not over; a grade with no time holds the "none" time 0x157529FF, which no run is over, so a coffee break without a
        // bronze time gives bronze to any run through it (✔ the original's display: the bronze line's dashes).
        const s64 times[3] = {g, sv, b};
        for (int k = 0; k < 3; ++k)
            if (!known(times[k]) || t <= times[k]) return k;
        return 3;
    }

    // A test's target time k (0 gold, 1 silver, 2 bronze), ms: the page's (MQuickWork goldTime ..),
    // else the event's row; -1 none.
    s64 test_time(int k) const {
        if (menus_) {
            const char* names[3] = {"goldTime", "silverTime", "bronzeTime"};
            const s32 v = menu::quick_work(menus_->game()).get(names[k]);
            if (v > 0 && v != menu::QuickWork::kNoTime) return v;
        }
        return targets_[k];
    }

    // The results page goes up at the player's finish (ResultArcade::vf7).
    bool results_shown() const { return race_ && !race_->replaying() && !race_->demonstrating() && !race_->over() && race_->flow().player_finished(); }

    // The results movie (menu/common/result.strb) with the race's rows: its callbacks answer from the
    // race's results (docs/formats/strobe.md "The results movie").
    void open_results(App& app) {
        result_tried_ = true, result_exit_ = false, points_phase_ = 0, ranking_shown_.clear();
        trophy_kind_ = -1, inset_shown_ = true;
        entered_name_.clear();
        if (!result_movie_) {
            try {
                for (const std::string& path : race_movie(app, "result.strb"))
                    if (const std::optional<Bytes> file = app.vfs()->read(path); file && race::StrobeMovie::is_movie(*file)) {
                        result_movie_ = std::make_shared<const race::StrobeMovie>(race::StrobeMovie::parse(*file));
                        break;
                    }
            } catch (const std::exception& e) {
                LOG_WARN("Results: %s", e.what());
            }
        }
        if (is_license(sequence_) && !license_movie_) {
            std::string chosen;
            if (const auto l = setup_.options.find("language"); l != setup_.options.end())
                if (const std::string* code = std::get_if<std::string>(&l->second)) chosen = *code;
            const std::vector<std::string> paths =
                race::license_results_paths(chosen, app.disc() ? app.disc()->info().language : std::string(), app.db() && app.db()->prologue());
            for (const std::string& path : paths)
                try {
                    if (const std::optional<Bytes> file = app.vfs()->read(path); file && race::StrobeMovie::is_movie(*file)) {
                        license_movie_ = std::make_shared<const race::StrobeMovie>(race::StrobeMovie::parse(*file));
                        prologue_license_ = app.db() && app.db()->prologue();
                        break;
                    }
                } catch (const std::exception& e) {
                    LOG_WARN("License results: %s", e.what());
                }
        }
        if (!result_movie_ && !license_movie_) return;
        auto host = [this, &app](const std::string& name, const std::vector<race::StrobePlayer::Value>& args) {
            using V = race::StrobePlayer::Value;
            std::string n = name;
            for (char& c : n) c = char(std::toupper(static_cast<unsigned char>(c)));
            race::ResultBoard& board = race_->board();
            const int i = args.empty() ? -1 : int(args[0].to_number());
            const race::ResultBoard::Row* row = i >= 0 && size_t(i) < board.rows().size() ? &board.rows()[size_t(i)] : nullptr;
            // A championship's points pages (result.strb from frame 31; docs/formats/strobe.md): Drivers Point, each row's
            // points for its place (getPoint("R1") .. "R6": "+10 pt"); past the first race (isStage1) the Point Ranking,
            // the rows in order of the points so far with this race's added ("20 pt" in the time's place).
            if (sequence_ == "championship" && menus_) {
                const menu::GameState& g = menus_->game();
                auto entrant_of = [](int car) { return car <= 0 ? size_t(0) : size_t(car); };
                auto before_of = [&](size_t r) {
                    const size_t e = entrant_of(board.rows()[r].car);
                    return e < g.series.entrants.size() ? g.series.entrants[e].points : 0;
                };
                auto total_of = [&](size_t r) { return before_of(r) + menus_->points_for_place(int(r)); };
                // A points text by the race's words ("%c%d pt": a sign or a space, the number).
                auto point_text = [&](char sign, int n) {
                    std::string f = hud_->word("ChampionShipPointFormat");
                    if (f.find("%d") == std::string::npos) f = "%c%d pt";
                    if (const size_t at = f.find("%c"); at != std::string::npos) f.replace(at, 2, 1, sign);
                    f.replace(f.find("%d"), 2, std::to_string(n));
                    return f;
                };
                // The rows in order of points (0x40C538): the most first, a tie in this race's order; before this race, or
                // with its points.
                auto ranking = [&](bool with_race) {
                    std::vector<size_t> order(board.rows().size());
                    for (size_t r = 0; r < order.size(); ++r) order[r] = r;
                    std::stable_sort(order.begin(), order.end(), [&](size_t a, size_t b) {
                        return with_race ? total_of(a) > total_of(b) : before_of(a) > before_of(b);
                    });
                    return order;
                };
                if (n == "ISCHAMPIONSHIP") return V::boolean(true);
                if (n == "ISSTAGE1") return V::boolean(g.series.races_run == 0);
                if (n == "TOPOINTDISP") points_phase_ = 1;
                if (n == "TOPOINTADDPHASE") points_phase_ = 2, board.touch(); // (the rows read again for this part)
                if (n == "TOPOINTRANKINGPHASE") points_phase_ = 3, board.touch();
                if (n == "GETPOINT") {
                    // (a row's point text: "+10 pt" by its place; once the points are added the totals, in the order before
                    // this race)
                    const std::string at = args.empty() ? std::string() : args[0].to_string();
                    const int r = at.size() > 1 && (at[0] == 'R' || at[0] == 'r') ? std::atoi(at.c_str() + 1) - 1 : -1;
                    if (r < 0 || size_t(r) >= board.rows().size()) return V::string({});
                    if (points_phase_ >= 2) return V::string(point_text(' ', total_of(ranking(false)[size_t(r)])));
                    return V::string(point_text('+', menus_->points_for_place(r)));
                }
                if (points_phase_ >= 2 && i >= 0 && size_t(i) < board.rows().size()) {
                    const size_t r = ranking(points_phase_ == 3)[size_t(i)];
                    if (n == "CB_GETNAME") {
                        for (size_t k = ranking_shown_.size(); k < board.rows().size(); ++k) ranking_shown_.push_back(k);
                        ranking_shown_[size_t(i)] = r;
                        const int car = board.rows()[r].car;
                        return V::string(car >= 0 ? race_->car_short_name(size_t(car)) : std::string());
                    }
                    if (n == "CB_GETTIME")
                        return V::string(points_phase_ == 3 ? point_text(' ', total_of(r))
                                                            : std::to_string(before_of(r)) + " +" + point_text(' ', menus_->points_for_place(int(r))));
                }
                if (points_phase_ >= 2 && n == "CB_PLAYERRANK") {
                    const std::vector<size_t> order = ranking(points_phase_ == 3);
                    for (size_t k = 0; k < order.size(); ++k)
                        if (int(order[k]) == board.player_row()) return V::number(double(k));
                }
            }
            // (docs/formats/race_flow.md "The results": the program's callbacks over its rows.)
            if (n == "CB_ISVISIBLE") return V::boolean(row != nullptr);
            if (n == "CB_STABLE") return V::boolean(row && board.take_changed(size_t(i)));
            if (n == "CB_PLAYERRANK") return V::number(board.player_row());
            if (n == "CB_GETNAME") return V::string(row && row->car >= 0 ? race_->car_short_name(size_t(row->car)) : std::string());
            if (n == "CB_GETTIME") return V::string(row ? row->time : std::string());
            if (n == "CB_ENABLEEXIT") return V::number(1);
            if (n == "CB_RACEEXIT") result_exit_ = true;
            if (n == "PLAY_SOUND")
                if (audio::AppSound* sound = app.sound()) sound->menu().play(args.empty() ? std::string() : args[0].to_string());
            if (n == "NAVIGATEALL" && result_) result_->navigate(true, true);
            return V::number(0); // isChampionship, isStage1, ...: no
        };
        if (is_license(sequence_) && license_movie_) {
            // The live picture behind the page: a run that ended with a time keeps the race's own view until the staff's
            // cameras take over (✔ the original's pass, 18-round4-gt, and slow finish, 05-gtmode `license_b1_test_run_fail.mp4`:
            // the chase view on); a run failed by the rules has the camera circling the car (license_fail_view).
            if (prologue_license_) race_->tv_view();
            // ResultLicense (0x3E1BF8: result_license.strb): the grade, the time and its gap, the
            // test's title, RETRY / EXIT.
            auto lhost = [this, &app](const std::string& name, const std::vector<race::StrobePlayer::Value>& args) {
                using V = race::StrobePlayer::Value;
                std::string n = name;
                for (char& c : n) c = char(std::toupper(static_cast<unsigned char>(c)));
                const race::RaceFlow& f = race_->flow();
                const s64 t = f.player_finished() ? f.run_ms(0) : f.time_ms();
                if (n == "PRIZELEVEL") return V::number(prize_level());
                if (prologue_license_) {
                    // Prologue's ResultLicense (0x3D95D8): the time as the program writes it (0x409D88: M'SS.mmm), the
                    // run's place in the test's ranking (0x3FE3B0, -1 none: no name entry), the name offered (the
                    // profile's, 0x402428) and the name entered (NameEntry: into the run's record and the profile's).
                    if (n == "GETTIME") return V::string(race::format_lap_time(race_->license_failed() || !f.player_finished() ? -1 : t)); // (the run's dashes when it failed)
                    if (n == "GETRANK") return V::number(f.player_finished() && prize_level() < 3 ? license_call("getRankOf", s32(t)) : -1);
                    if (n == "GETDEFAULTNAME") return V::string(license_name()); // (none before any entry: one letter at a time from A)
                    if (n == "NAMEENTRY" && !args.empty()) {
                        entered_name_ = args[0].to_string();
                        set_license_name(entered_name_);
                        return V::number(1);
                    }
                }
                // The page's time and gap (ResultLicense: 0x3E1C80 for a graded run, 0x3E1EA0 at the run's end otherwise), both
                // written as 0x42E478 writes a time (M'SS.mmm, dashes for none; ❓ its H:MM'SS.mmm past an hour is not kept). A graded run shows its
                // time alone; a timed run without a grade, its time and "+" its gap to the bronze time (✔ the original's B-1:
                // "0'10.832" on a pass, 18-round4-gt; "1'33.366" and "+1'22.066" on a slow run, 05-gtmode
                // `37_license_test_fail_page.png`). A test not driven to its end, or failed by its rules, keeps the page's
                // first words, the dashes and no gap (ResultLicense::vf2 0x3E08D0; a rule failure's end 0x3F8980 posts no time,
                // conductor +0x8C = 0x157529FF).
                const bool timed = f.player_finished() && !race_->license_failed();
                if (n == "GETTIME") return V::string(race::format_lap_time(timed ? t : -1));
                if (n == "GETTIMEDIF") {
                    const s64 bronze = test_time(2);
                    return V::string(timed && prize_level() >= 3 && bronze > 0 ? "+" + race::format_lap_time(t - bronze) : std::string());
                }
                if (n == "GETTITLE") return V::string(license_title());
                if (n == "EXIT_MENU") {
                    result_exit_ = true;
                    license_retry_ = !args.empty() && args[0].to_string() == "retry";
                }
                if (n == "PLAY_SOUND")
                    if (audio::AppSound* sound = app.sound()) sound->menu().play(args.empty() ? std::string() : args[0].to_string());
                if (n == "NAVIGATEALL" && result_) result_->navigate(true, true);
                return V::number(0);
            };
            result_ = std::make_unique<race::StrobePlayer>(license_movie_, lhost);
            result_->navigate(true, true);
            return;
        }
        // The page up (ResultArcade::vf7 0x3DFE20: the movie at its frame 0, 0x4751D0): the root stops there and waits for its
        // sprite 1 (40 frames at the movie's 12 a second, Prologue's 60) to play it on, so the rows come ~3.4 s after the line.
        result_ = std::make_unique<race::StrobePlayer>(result_movie_, host);
        result_->smooth(true); // (its 12 frames a second drawn between)
    }

    // After the run and its replay: the race's menus, back to the menus that asked for the race, or the
    // same race again.
    void finish_run(App& app) {
        result_tried_ = false, result_.reset();
        if (menus_ && saved_replay_) return leave_to_menus(app);
        if (menus_) return run_over();
        if (from_menus_ || saved_replay_) {
            report();
            app.pop();
            return;
        }
        race_->begin_run();
    }

    // The results: each car's place, name and time, the player's row marked. (A plain page in place of
    // the game's results movie.)
    void draw_results(Ui& ui) {
        const std::vector<race::RaceFlow::ResultRow> rows = race_->flow().results();
        const float w = 360, row = 16, h = 40 + row * float(rows.size()), x = (ui.width() - w) / 2, y = (Ui::kHeight - h) / 2;
        ui.fill(x, y, w, h, Color{0, 0, 0, 170});
        ui.text_center(y + 8, hud_ ? hud_->word("RaceResult") : std::string("RESULT"), colors::kText);
        for (size_t i = 0; i < rows.size(); ++i) {
            const race::RaceFlow::ResultRow& r = rows[i];
            const float ry = y + 30 + row * float(i);
            const Color c = r.car == 0 ? colors::kAccent : colors::kText;
            ui.text(x + 12, ry, std::to_string(i + 1), c);
            ui.text(x + 40, ry, Ui::clip(race_->car_name(r.car), 200), c);
            const std::string t = r.finished ? race::format_lap_time(r.total_ms) : std::string("--'--.---");
            ui.text_right(x + w - 12, ry, t, c);
        }
        ui.text_center(y + h + 4, Ui::expand_prompts("{Cross}: OK"), colors::kDim);
    }

    // Prologue's license tests that start on the move: the player's car from its row, the others' from the test's case.
    void prologue_test_start(App& app) {
        setup_.test_starts.clear();
        mileage_wanted_ = 0;
        if (!app.db() || !app.db()->prologue() || !app.disc() || !is_license(sequence_.empty() ? setup_.sequence : sequence_)) return;
        try {
            const sim::RaceRules r = sim::race_rules(setup_.event_row, sim::Program::load(*app.disc()));
            mileage_wanted_ = r.mileage;
            if (r.start_speed[0] == 0 || r.start_distance[0] >= 0) return;
            for (size_t k = 0; k < r.start_speed.size() && int(k) < setup_.cars; ++k) setup_.test_starts.push_back({float(r.start_speed[k]), float(r.start_distance[k])});
            setup_.start = race::StartType::Rolling;
            setup_.start_speed = float(r.start_speed[0]) / 3.6f;
            LOG_INFO("Drive: the test starts on the move: %d km/h, %d m before the line", r.start_speed[0], -r.start_distance[0]);
        } catch (const std::exception& e) {
            LOG_WARN("Drive: the test's start: %s", e.what());
        }
    }

    void start(App& app) {
        error_.clear();
        if (!app.gpu()) {
            error_ = "3D drawing is not available on this system.";
            return;
        }
        prologue_test_start(app);
        // The B-spec driver's book as it is now (race_finished keeps the request's up to date between a sequence's races).
        if (menus_ && !sequence_.empty()) setup_.bspec_book = menus_->game().race.bspec_book, setup_.bspec_course_marks = menus_->game().race.bspec_course_marks;
        // A standing start's hold as the event's row gives it (the machine tests' 7 s; every other race's row but the tests'
        // says 10); a rolling start stays one (RaceBase::vf38), a test's start is its conductor's (load_test).
        if (!setup_.start_given && setup_.start == race::StartType::Ten && app.db() && !app.db()->prologue())
            race::row_start(setup_.event_row, setup_.start, setup_.start_seconds);
        try {
            load_test(app, setup_, menus_ && !setup_.demo_run ? menus_->game().race.race : setup_.race);
            if (setup_.penalty_given && !setup_.event_row.empty()) race::arcade_rules(setup_.event_row, setup_.penalty_option, setup_.tire_damage);
            // An endurance race of a time limit (RACE +0x18 minutes, its laps +0x43 0): no number of laps, the time ends it.
            if (!setup_.online && race::row_time_limit_ms(setup_.event_row) > 0 && setup_.event_row.size() > 0x43 && setup_.event_row[0x43] == 0) setup_.laps = 0;
            if (setup_.limit_seconds > 0) setup_.laps = 0;
            // A machine test (DynamicsConductorMachineTest): its row's laps are the test's kind (0x3F69F8), no laps run (vf37).
            setup_.machine_test = 0;
            if (setup_.sequence == "machinetest" && setup_.event_row.size() > 0x43) setup_.machine_test = std::max(1, int(setup_.event_row[0x43]) < 4 ? int(setup_.event_row[0x43]) : 1), setup_.laps = 0;
            race_ = std::make_unique<Race>(app, setup_, cars_);
            if (setup_.online) {
                online_ = std::make_unique<net::NetRace>(gt3r::net::online(), *setup_.online);
                race_->attach_online(online_.get());
                std::vector<std::string> names;
                for (const net::NetRace::Standing& c : online_->standings()) names.push_back(c.player);
                race_->set_player_names(std::move(names));
            }
            if (setup_.bspec) spectator_ = true;
            hud_ = std::make_unique<RaceHud>(app, race_->course().section(course::kSlotMiniMap));
            prologue_hud_.reset();
            if (!hud_->ready()) { // (Prologue's display)
                auto p = std::make_unique<PrologueHud>(app, race_->course().section(course::kSlotMiniMap));
                if (p->ready()) prologue_hud_ = std::move(p);
                if (prologue_hud_)
                    if (const ByteSpan logo = race_->course().section(kSlotLogo); gt3r::has_magic(logo, "Tex1")) prologue_hud_->set_course_logo(logo);
            }
            race_->set_result_words({hud_->word("WordOfLap"), hud_->word("WordOfLaps"), hud_->word("Running")});
            // A test's gold, silver and bronze times.
            for (int k = 0; k < 3; ++k) targets_[k] = setup_.targets[k];
            // (Prologue's license race writes them into the menus' work from the row as it sets up: 0x409B70 .. 0x409BF0)
            if (menus_ && is_license(sequence_) && targets_[0] > 0 && menu::quick_work(menus_->game()).get("goldTime") == menu::QuickWork::kNoTime) {
                const char* names[3] = {"goldTime", "silverTime", "bronzeTime"};
                for (int k = 0; k < 3; ++k) menu::quick_work(menus_->game()).set(names[k], targets_[k] > 0 ? s32(targets_[k]) : menu::QuickWork::kNoTime);
            }
            // The options' speed unit (unit_velocity), when the race came with the game's options.
            if (!setup_.options.empty()) hud_->set_mph(std::string(settings_.velocity.name).find("mph") != std::string::npos);
            if (const auto l = setup_.options.find("language"); l != setup_.options.end())
                if (const std::string* code = std::get_if<std::string>(&l->second)) hud_->set_language(app, *code);
            if (const std::optional<Bytes> logo = app.vfs()->read("piece/crs_logo/" + setup_.course + ".img")) hud_->set_course_logo(*logo);
            // The replay card's tires and race name: the race's mode by its name in the race's words and its number (RaceDisplay::vf45
            // 0x39C838 with the race's vf97: RaceBase's 0x38A328 the name of vf95's mode, the race's +0xD68 its class sets: Arcade's
            // 1, the free run's 11, the free practice's 12, RaceGTmode's 13 (an event's race, the photo drive), the championship's
            // 14; a mission's with its number, 0x3BFA78: "Mission 5"). ✔ The original's photo drive replay: "Event Race".
            const std::string& seq = setup_.sequence;
            const std::pair<std::string, int> mode = menus_ && !is_license(seq) ? race_mode() : std::pair<std::string, int>{"NOTHING", -1};
            race_->set_card(menus_ ? menus_->game().race.tire : 4, is_license(seq) ? "=" + license_title() : mode.first != "NOTHING" ? mode.first : "ARCADE_SINGLE_RACE",
                            seq == "mission" ? mode.second : -1);
            work_ms_.clear(), interval_ms_.clear();
            last_frame_ns_ = 0, clock_ = 0;
        } catch (const std::exception& e) {
            error_ = e.what();
            LOG_WARN("Drive: %s", e.what());
        }
    }

    // The run's frame times in the log: the mean, the 99th percentile and the worst.
    void report() {
        // What the race's menus' scripts stopped on.
        if (menus_)
            for (const std::string& line : menus_->log())
                if (line.find("error") != std::string::npos || line.find("stopped") != std::string::npos) LOG_WARN("Race menus: %s", line.c_str());
        if (race_)
            if (audio::RaceSound* sound = race_->sound()) {
                const audio::RaceSound::Report& r = sound->report();
                LOG_INFO("Drive: the race's sound: %d count beeps, %d starts, music \"%s\", master %.2f", r.beeps, r.starts, r.music.c_str(), double(sound->master()));
            }
        if (interval_ms_.size() < 10) return;
        auto stats = [](std::vector<float> v, const char* what) {
            std::sort(v.begin(), v.end());
            double sum = 0;
            for (float x : v) sum += x;
            LOG_INFO("Drive: %s over %zu frames: mean %.2f ms, median %.2f, 99%% %.2f, worst %.2f", what, v.size(), sum / double(v.size()),
                     double(v[v.size() / 2]), double(v[v.size() * 99 / 100]), double(v.back()));
        };
        // (The first frames load textures: left out.)
        const size_t skip = std::min<size_t>(30, interval_ms_.size() / 2);
        stats({work_ms_.begin() + ptrdiff_t(skip), work_ms_.end()}, "work per frame");
        stats({interval_ms_.begin() + ptrdiff_t(skip), interval_ms_.end()}, "frame interval");
        interval_ms_.clear(), work_ms_.clear();
    }

    void draw_lists(Ui& ui) {
        ui.header("DRIVE", "");
        const float top = 34, row = 12;
        const int rows = int((Ui::kHeight - 30 - top) / row);
        mouse_.begin();
        auto list = [&](float x, float w, int n, int sel, bool active, const std::function<std::string(int)>& label, const char* title) {
            ui.text(x, top - 12, title, active ? colors::kAccent : colors::kDim);
            const int first = std::clamp(sel - rows / 2, 0, std::max(0, n - rows));
            mouse_.rows(x < 200 ? 0 : 1, first, std::min(rows, n - first), x - 4, top + 2, w, row);
            for (int i = 0; i < rows && first + i < n; ++i) {
                const int idx = first + i;
                const float y = top + 4 + float(i) * row;
                if (idx == sel) ui.fill(x - 4, y - 2, w, row, active ? colors::kHighlight : colors::kPanel);
                ui.text(x, y, Ui::clip(label(idx), w - 8), idx == sel ? colors::kText : colors::kDim);
            }
        };
        list(24, 250, int(courses_.size()), course_sel_, column_ == 0, [&](int i) {
            const db::CourseEntry& c = courses_[size_t(i)];
            return c.name.empty() || c.name == c.label ? c.label : c.name + "  (" + c.label + ")";
        }, "Course");
        list(300, 320, int(cars_.size()), car_sel_, column_ == 1, [&](int i) {
            const db::CarEntry& c = cars_[size_t(i)];
            return c.name.empty() ? c.label : c.name;
        }, "Car");
        if (!error_.empty()) ui.text(24, Ui::kHeight - 36, Ui::clip(error_, Ui::kWidth - 48), colors::kBad);
        ui.footer("{Left/Right}: course or car  {Up/Down}: select  {L1}/{R1}: a page  {Cross}: drive  {Triangle}: back");
    }

    // What Prologue's display shows besides the race's state: the count from the message the race
    // writes ("3", "2", "1", then START), the finish, the run's kind.
    PrologueHud::Extra prologue_extra() const {
        PrologueHud::Extra e;
        const HudState& h = hud_state_;
        if (is_license(setup_.sequence) || is_license(sequence_)) e.run = gt3r::race::HudRun::License;
        else if (setup_.sequence == "time_trial") e.run = gt3r::race::HudRun::TimeTrial;
        else if (setup_.sequence == "freerun") e.run = gt3r::race::HudRun::FreeRun;
        e.live = !h.replay;
        if (h.replay) e.car_label = race_->world().car_label(race_->focused());
        if (race_ && results_shown() && is_license(sequence_)) e.over_t = float(race_->flow().steps_since_player_finish()) / 60, e.passed = prize_level() < 3;
        const race::RaceFlow& flow = race_->flow();
        if (flow.holding()) e.start_left = double(flow.hold_left()) / 60, e.start_total = double(flow.hold_total()) / 60;
        else e.since_start = double(flow.steps_since_start()) / 60;
        // Best and Last called up by START, then by each lap of the display's car (its lap line's event_steps_).
        if (!flow.holding() && flow.steps_since_start() >= 0) {
            e.times_steps = flow.steps_since_start();
            if (const int lap = race_->lap_line_steps(); lap >= 0 && lap <= e.times_steps)
                e.times_from = race::prologue_times_opacity(e.times_steps - lap), e.times_steps = lap;
        }
        if (flow.player_finished()) e.finish_t = double(flow.steps_since_player_finish()) / 60.0;
        for (int k = 0; k < 3; ++k) e.targets[size_t(k)] = test_time(k);
        e.penalty = h.replay ? 0 : race_->penalty_seconds();
        race_->aid_status(e.asm_status, e.tcs_status);
        if (float limit = 0, shift = 0; race_->rev_marks(limit, shift), limit > 0 && shift > 0) e.rev_limit = limit, e.shift_rpm = shift;
        e.onboard = race_->car_view() && !race_->opening() && !h.replay; // (Prologue: the car's own views)
        const race::CarState& me = race_->player();
        e.accelerator = me.throttle, e.brake = me.brake, e.pedals = race_->viewing() && race_->view().pedals();
        if (!h.replay) {
            e.wrong_way = race_->wrong_way();
            e.auto_drive = race_->handing_over();
            if (is_license(sequence_)) {
                e.time_left = std::max(0, race_->license_judge().seconds_left());
                e.cones = race_->license_judge().cones(), e.cones_total = race_->license_judge().rules().pylons;
            }
        }
        race_->world().boost(0, e.turbo, e.boost);
        e.hybrid = race_->world().hybrid(0, e.hybrid_flags, e.hybrid_store, e.hybrid_fuel);
        if (e.hybrid) e.hybrid_mileage = mileage_wanted_ > 0 ? float(race_->mileage()) * 0.1f : race_->world().mileage_now(0); // (0x3CC1F8)
        return e;
    }

    // A plain read-out until the game's own race display is drawn.
    void draw_overlay(Ui& ui) {
        const race::CarState& s = race_->player();
        char line[160];
        std::snprintf(line, sizeof line, "%3.0f km/h   gear %s   %4.0f rpm   lap %d", std::fabs(s.speed) * 3.6f,
                      s.gear < 0 ? "R" : s.gear == 0 ? "N" : std::to_string(s.gear).c_str(), s.engine_rpm, s.lap + 1);
        ui.fill(0, Ui::kHeight - 16, ui.width(), 16, Color{10, 11, 14, 150});
        ui.text(8, Ui::kHeight - 13, line, colors::kText);
        ui.text_right(ui.width() - 8, Ui::kHeight - 13, race_->car_name(0), colors::kDim);
    }

    Setup setup_;
    std::vector<db::CarEntry> cars_;
    std::vector<db::CourseEntry> courses_;
    int course_sel_ = 0, car_sel_ = 0, column_ = 0;
    RowPointer mouse_; // Drive's lists'
    std::unique_ptr<Race> race_;
    OnlineRaceUi online_ui_;
    bool online_left_ = false, pause_leaving_ = false; // an online race left before its end; the pause window asks
    std::unique_ptr<net::NetRace> online_; // an online race between its machines (null: a race of this one)
    std::unique_ptr<RaceHud> hud_;
    std::unique_ptr<PrologueHud> prologue_hud_; // (Prologue's display, when the disc's is not Gran Turismo 4's)
    HudState hud_state_;
    std::string error_;
    bool paused_ = false, look_back_ = false, from_menus_ = false;
    bool attract_ = false; // a recorded race the title's time-out plays (RaceStart::attract)
    bool replay_paused_ = false; // a replay held still (Select)
    std::unique_ptr<RacePhotoPause> photo_; // the photo pause (Select in the Replay Theater and the photo drive)
    mutable gt3r::UiRect free_photo_hint_; // where its hint was drawn this frame (none: not shown)
    std::unique_ptr<RaceFreePhoto> free_photo_; // ours: the free photo mode (R3 from a held replay, the photo pause, the race's pause)
    bool photo_saving_ = false;             // its photo's page (photo_save) up
    bool photo_drive_replayed_ = false;     // the photo drive's run has gone on into its replay
    std::optional<photo::film::Film> film_; // a film being developed (the sequence photo_develop)
    std::shared_ptr<const race::StrobeMovie> pause_movie_, monitor_movie_, pit_movie_;
    std::unique_ptr<race::StrobePlayer> panel_; // B-spec's commands over the live race
    std::unique_ptr<race::StrobePlayer> pit_; // the PIT STOP menu
    PitChoice pit_choice_;
    bool pit_open_ = false, pit_touched_ = false;
    std::unique_ptr<race::StrobePlayer> monitor_; // B-spec's Race Monitor, while it is up
    int monitor_speed_ = 1;                       // its view speed (the monitor's +0x74): the race's steps a frame while it is up
    bool monitor_map_ = true;                     // the course map shown (the monitor's +0x70: MAP_PANEL), else the rows' L / P / Best
    std::vector<s64> monitor_lap_, monitor_best_; // each car's lap and best as the rows last saw them (+0xE8, +0x100 by car)
    std::vector<u8> monitor_mark_;                // its new-best mark (+0xE2)
    const void* monitor_race_ = nullptr;
    bool monitor_l1_ = false;                     // L1 held over it (+0x5C): the speed's text blinks
    double monitor_blink_ = 0;                    // the blink's count (+0x90, 60ths of a second mod 32)
    std::unique_ptr<race::StrobePlayer> pause_;
    std::string pause_result_;
    bool pause_exit_ = false, pause_retry_ = false;
    bool saved_replay_ = false; // the screen plays a saved replay (then leaves)
    bool replay_quit_ = false;  // the player ended it (Start)
    std::string last_saved_;
    menu::GameSettings settings_; // the game's options as the race reads them
    App& app_;
    // The player's controls and what is sent back to them (src/gt4r/input).
    input::Controllers controllers_;
    input::WheelSettings wheel_;
    input::RaceInput player_input_;
    u32 last_special_ = 0;
    bool loading_ghost_ = false; // the race's menus' Load Best Lap Replay page is up
    u32 last_views_ = 0, last_menu_ = 0;
    input::RaceFeedback feedback_;
    std::string device_; // the player's pad or wheel as last seen while driving
    s64 targets_[3] = {-1, -1, -1}; // a test's gold, silver and bronze times from its event (ms)
    std::string caption_for_, caption_title_, caption_artist_; // the replay's music caption (for the piece caption_for_)
    bool demo_ = false, reported_ = false; // the run is a demonstration; its result was given
    gt3r::race::SongSkipHold song_hold_, pause_song_hold_; // (ours: the song controls held)
    double song_shown_ = 0;                                // a skip while driving shows the song this long more
    static constexpr double kSongShown = 4.0;
    int last_can_replay_ = 0;
    bool quick_tune_filled_ = false; // the Quick Tune's values filled for this sequence (fill_quick_tune)
    std::shared_ptr<const race::StrobeMovie> result_movie_;
    std::unique_ptr<race::StrobePlayer> result_;
    bool result_tried_ = false, result_exit_ = false;
    int points_phase_ = 0; // a championship's results movie: 0 the times, 1 Drivers Point, 2 the points added, 3 Point Ranking
    std::vector<size_t> ranking_shown_; // the finishing row each row of the points pages names
    std::shared_ptr<const race::StrobeMovie> license_movie_;
    bool license_retry_ = false;
    bool guide_page_ = false, guide_told_ = false; // the guide film's page is up
    int mileage_wanted_ = 0;        // Prologue's test asks for a mileage (tenths of a kilometer per liter)
    bool prologue_license_ = false; // the license results movie is Prologue's
    std::string entered_name_;      // the name entered on Prologue's results page
    RaceHud::MovieExternal inset_{"_EXT", 320, 240, 640.0f / 300.0f, 1};
    bool inset_shown_ = true;
    // A passed license test's trophy (race/trophy.mdl in the movie's TropyPanel, 0x3E0FF8).
    std::unique_ptr<render::GpuModel> trophy_;
    int trophy_kind_ = -1;
    race::LicenseTrophy trophy_motion_;
    Uint64 trophy_ticks_ = 0;
    void draw_trophy(App& app, Ui& ui, const RaceHud::MovieExternal& panel) {
        const int kind = race::LicenseTrophy::kind_for(prize_level());
        if (kind <= 0 || !app.gpu()) return;
        if (kind != trophy_kind_) {
            trophy_kind_ = kind, trophy_.reset();
            trophy_motion_.start(kind);
            trophy_ticks_ = App::frame_time_ns();
            try {
                const std::optional<Bytes> f = app.vfs()->read("race/trophy.mdl");
                if (f && gt3r::has_magic(*f, "GTM1")) { // (Prologue's: Gran Turismo 3's model, 0x572B68's sets)
                    gt3r::gtm1::Options o;
                    o.program_alpha_test = true, o.static_env_maps = true, o.gs_mip_levels = true; // (its reflection picture its own)
                    o.paint = race::LicenseTrophy::material_for(kind, 3);
                    trophy_ = std::make_unique<render::GpuModel>(*app.gpu(), gt3r::gtm1::build_model(gt3r::gtm1::Gtm1::parse(*f), o, "trophy"));
                } else if (f && mdls::is_mdls(*f)) {
                    // Its reflection picture is its own (the file's one Tex1 picture, a sphere map in three palettes: gold,
                    // silver, bronze by the paint), not the course's.
                    gt3r::gtm1::Options o;
                    o.program_alpha_test = true, o.static_env_maps = true, o.gs_mip_levels = true;
                    o.paint = race::LicenseTrophy::material_for(kind, int(mdls::read_header(*f).variations));
                    trophy_ = std::make_unique<render::GpuModel>(*app.gpu(), mdls::build_model(*f, o, mdls::Scene{}, "trophy"));
                }
            } catch (const std::exception& e) {
                LOG_WARN("Trophy: %s", e.what());
            }
        }
        if (!trophy_) return;
        // The trophy's 640 x 448 picture covers the whole frame (0x3E1FF0), wherever the movie puts its panel: the canvas.
        const SDL_FRect rect = RaceHud::canvas();
        const render::Mat4 proj = race::LicenseTrophy::projection();
        // Its own light (0x3E1780, light set 0x66 alone: ambient 0.3, diffuse and specular 0.5, from above in the trophy's view).
        static const render::ItemLights kTrophyLight = [] {
            render::ItemLights l;
            l.count = 1;
            for (int c = 0; c < 3; ++c) l.ambient[c] = 0.3f, l.diffuse[0][c] = 0.5f, l.specular[0][c] = 0.5f;
            l.dir[0][1] = 1;
            return l;
        }();
        race_->draw_model(ui, rect, *trophy_, trophy_motion_.matrix(), proj, std::clamp(trophy_motion_.fade.value, 0.0f, 1.0f) * panel.opacity, true, // (its reflection picture its own)
                          prologue_license_ ? nullptr : &kTrophyLight);
        // Stepped by the time shown, 1/60 s a picture of the original's (two half steps a picture).
        const Uint64 now = App::frame_time_ns();
        float dt = std::min(float(double(now - trophy_ticks_) / 1e9), 0.1f);
        trophy_ticks_ = now;
        while (dt > 0) {
            const float d = std::min(dt, 1.0f / 120);
            trophy_motion_.step(d), dt -= d;
        }
    }
    // ---- Wave 9: HUD Presets, Live Pause HUD/VR Panel (ui-ux-guard) & Toast ----

    static const char* hud_preset_label(int p, bool pt) {
        switch (p) {
            case 1: return "Time Trial";
            case 2: return tr(pt, "Minimalista", "Minimal");
            case 3: return tr(pt, "Tela Limpa", "Clean VR");
            default: return tr(pt, "Completo", "Full");
        }
    }
    static const char* hud_preset_key(int p) {
        switch (p) {
            case 1: return "time_trial";
            case 2: return "minimal";
            case 3: return "clean_vr";
            default: return "full";
        }
    }
    void sync_hud_preset(App& app) {
#if GT3R_XR
        if (const gt3r::xr::Session* xr = app.xr()) {
            const int target = std::clamp(xr->settings().hud_preset, 0, 3);
            if (target != hud_preset_) apply_hud_preset(app, target, false, false);
        }
#else
        (void)app;
#endif
    }
    void load_hud_preset(App& app) {
        int p = 0;
#if GT3R_XR
        if (const gt3r::xr::Session* xr = app.xr()) {
            p = std::clamp(xr->settings().hud_preset, 0, 3);
        } else
#endif
        if (const auto v = app.config().get("vr", "hud_preset")) {
            if (*v == "1" || *v == "time_trial" || *v == "timetrial") p = 1;
            else if (*v == "2" || *v == "minimal") p = 2;
            else if (*v == "3" || *v == "clean_vr" || *v == "cleanvr") p = 3;
            else p = 0;
        }
        apply_hud_preset(app, p, false, false);
    }
    void apply_hud_preset(App& app, int preset, bool save, bool show_toast) {
        hud_preset_ = std::clamp(preset, 0, 3);
        switch (hud_preset_) {
            case 0: // Full
                hud_map_ = true; hud_time_ = true; hud_lap_ = true; hud_position_ = true;
                hud_meter_ = true; hud_mirror_ = true; hud_telemetry_ = true; hud_compact_ = false; hud_alerts_ = true;
                break;
            case 1: // Time Trial
                hud_map_ = false; hud_time_ = true; hud_lap_ = true; hud_position_ = false;
                hud_meter_ = true; hud_mirror_ = false; hud_telemetry_ = false; hud_compact_ = true; hud_alerts_ = true;
                break;
            case 2: // Minimal
                hud_map_ = false; hud_time_ = true; hud_lap_ = false; hud_position_ = false;
                hud_meter_ = true; hud_mirror_ = false; hud_telemetry_ = false; hud_compact_ = true; hud_alerts_ = true;
                break;
            case 3: // Clean VR
                hud_map_ = false; hud_time_ = false; hud_lap_ = false; hud_position_ = false;
                hud_meter_ = false; hud_mirror_ = false; hud_telemetry_ = false; hud_compact_ = false; hud_alerts_ = false;
                break;
        }
        if (race_) race_->set_show_mirror(hud_mirror_);
        if (save) {
#if GT3R_XR
            if (gt3r::xr::Session* xr = app.xr()) {
                gt3r::xr::Settings s = xr->settings();
                s.hud_preset = hud_preset_;
                app.set_xr_settings(s);
            } else
#endif
            {
                app.config().set("vr", "hud_preset", hud_preset_key(hud_preset_));
                app.save_config();
            }
        }
        if (show_toast) {
            hud_toast_ = std::string("HUD: ") + hud_preset_label(hud_preset_, ui_pt(app.config()));
            hud_toast_time_ = 1.5;
        }
    }

    void draw_hud_toast(App& app, Ui& ui) {
        const bool restarting = quick_restart_hold_ > 0.12;
        if (hud_toast_time_ <= 0 && !restarting) return;
        const bool pt = ui_pt(app.config());
        const std::string msg = restarting ? tr(pt, "Segure L3+R3 para reiniciar...", "Hold L3+R3 to restart...") : hud_toast_;
        const float alpha = restarting ? 1.0f : float(std::clamp(hud_toast_time_ / 0.25, 0.0, 1.0));
        const float tw = std::ceil(Ui::text_width(msg));
        const float pw = std::max(140.0f, tw + 28.0f), ph = restarting ? 24.0f : 20.0f;
        const float px = std::floor((ui.width() - pw) * 0.5f);
        const float py = hud_mirror_ ? 66.0f : 12.0f;
        ui.fill_round(px, py, pw, ph, 6, Color{12, 14, 20, u8(std::lround(215 * alpha))});
        ui.frame_round(px, py, pw, ph, 6, 1, Color{255, 255, 255, u8(std::lround(38 * alpha))});
        ui.text_center_in(px, pw, py + (restarting ? 5.0f : 6.0f), msg, Color{232, 234, 240, u8(std::lround(255 * alpha))});
        if (restarting) {
            const float prog = float(std::clamp(quick_restart_hold_ / 0.6, 0.0, 1.0));
            ui.fill(px + 10.0f, py + ph - 5.0f, (pw - 20.0f) * prog, 2.0f, colors::kAccent);
        }
    }

    struct PauseHudButton {
        gt3r::UiRect rect;
        enum class Kind : u8 { Preset, Toggle, VrDelta, OpenSettings, Recenter } kind = Kind::Preset;
        int id = 0;      // preset 0..3 | toggle 0..4 | vr field 0..3
        float delta = 0; // for VrDelta
    };

    bool handle_pause_hud_click(App& app) {
        if (pause_hud_buttons_.empty() && pause_hud_rect_.w <= 0.0f) return false;
        using Kind = gt3r::PointerInput::Action::Kind;
        for (const gt3r::PointerInput::Action& a : app.pointer()) {
            if (a.kind != Kind::Click) continue;
            for (const PauseHudButton& b : pause_hud_buttons_) {
                if (!b.rect.contains(a.x, a.y)) continue;
                if (b.kind == PauseHudButton::Kind::OpenSettings) {
                    app.push(make_settings_screen(app, kDisplayPage));
                } else if (b.kind == PauseHudButton::Kind::Recenter) {
#if GT3R_XR
                    if (gt3r::xr::Session* xr = app.xr()) xr->recenter();
#endif
                } else if (b.kind == PauseHudButton::Kind::Preset) {
                    apply_hud_preset(app, b.id, true, false);
                } else if (b.kind == PauseHudButton::Kind::Toggle) {
                    if (b.id == 0) hud_map_ = !hud_map_;
                    else if (b.id == 1) hud_time_ = !hud_time_;
                    else if (b.id == 2) hud_meter_ = !hud_meter_;
                    else if (b.id == 3) { hud_mirror_ = !hud_mirror_; if (race_) race_->set_show_mirror(hud_mirror_); }
                    else if (b.id == 4) { hud_telemetry_ = !hud_telemetry_; if (hud_telemetry_) hud_compact_ = false; }
                } else if (b.kind == PauseHudButton::Kind::VrDelta) {
#if GT3R_XR
                    if (gt3r::xr::Session* xr = app.xr()) {
                        gt3r::xr::Settings s = xr->settings();
                        if (b.id == 0) s.hud_width = std::clamp(std::round((s.hud_width + b.delta) * 10.0f) / 10.0f, 0.6f, 2.4f);
                        else if (b.id == 1) s.hud_distance = std::clamp(std::round((s.hud_distance + b.delta) * 10.0f) / 10.0f, 0.8f, 3.5f);
                        else if (b.id == 2) s.hud_drop = std::clamp(std::round((s.hud_drop - b.delta) * 25.0f) / 25.0f, -0.40f, 0.40f);
                        else if (b.id == 3) s.hud_offset_x = std::clamp(std::round((s.hud_offset_x + b.delta) * 20.0f) / 20.0f, -0.60f, 0.60f);
                        app.set_xr_settings(s);
                    }
#endif
                }
                return true;
            }
            // Consume clicks anywhere on the HUD panel surface so they do not bleed through to the pause menu behind it.
            if (pause_hud_rect_.w > 0.0f && pause_hud_rect_.contains(a.x, a.y)) return true;
        }
        return false;
    }

    struct PausePanelLayout {
        float px = 0.0f, py = 0.0f, pw = 0.0f, ph = 0.0f;
        float mx = -1.0f, my = -1.0f;
        float meta_h = 0.0f, body_h = 0.0f;
        bool hovering = false;
        bool pt = true;
        bool has_vr = false;
    };

    enum class PauseActionTone : u8 { Utility, Settings };

    struct PauseActionSpec {
        gt3r::UiRect rect;
        std::string_view label;
        PauseActionTone tone = PauseActionTone::Utility;
    };

    void draw_pause_action_button(Ui& ui, const PausePanelLayout& lay, const PauseActionSpec& spec) const {
        using namespace ui_v4;
        const gt3r::UiRect& br = spec.rect;
        const bool hot = lay.hovering && br.contains(lay.mx, lay.my);
        const bool is_settings = spec.tone == PauseActionTone::Settings;
        // Quiet flat action at rest (no bright border box mimicking focus alongside CONTINUE / active preset).
        if (hot) {
            ui.fill_round(br.x, br.y, br.w, br.h, kRadius, kRowFocus);
            ui.frame_round(br.x, br.y, br.w, br.h, kRadius, 1.0f, kHair2);
            if (is_settings) {
                const float ul_pad = std::min(4.0f, br.w * 0.2f);
                ui.fill(br.x + ul_pad, br.bottom() - 1.5f, br.w - ul_pad * 2.0f, 1.5f, kGtRed);
            }
        } else {
            ui.fill_round(br.x, br.y, br.w, br.h, kRadius, Color{255, 255, 255, 10});
        }
        ui.text_scaled_center_in(br.x, br.w, std::floor(br.y + (br.h - lay.meta_h) * 0.5f), spec.label, TextScale::Meta,
                                 hot ? kWhite : kInk2);
    }

    void draw_pause_presets_row(Ui& ui, const PausePanelLayout& lay, float r1y, float r1h) {
        using namespace ui_v4;
        const float pad_x = lay.has_vr ? 14.0f : 8.0f;
        constexpr float kActionGap = 6.0f;
        constexpr float kSegGap = 2.0f;

        const std::string_view cfg_lbl = lay.has_vr ? tr(lay.pt, "Config VR", "VR Settings")
                                                    : tr(lay.pt, "Ajustes", "Settings");
        const float cfg_w = std::ceil(Ui::text_scaled_width(cfg_lbl, TextScale::Meta)) + 16.0f;
        const gt3r::UiRect cfg_r{lay.px + lay.pw - pad_x - cfg_w, r1y, cfg_w, r1h};
        draw_pause_action_button(ui, lay, {cfg_r, cfg_lbl, PauseActionTone::Settings});
        pause_hud_buttons_.push_back({cfg_r, PauseHudButton::Kind::OpenSettings, 0, 0});

        float actions_left = cfg_r.x;
#if GT3R_XR
        if (lay.has_vr) {
            const std::string_view rec_lbl = tr(lay.pt, "Centralizar", "Recenter");
            const float rec_w = std::ceil(Ui::text_scaled_width(rec_lbl, TextScale::Meta)) + 14.0f;
            const gt3r::UiRect rec_r{cfg_r.x - kActionGap - rec_w, r1y, rec_w, r1h};
            draw_pause_action_button(ui, lay, {rec_r, rec_lbl, PauseActionTone::Utility});
            pause_hud_buttons_.push_back({rec_r, PauseHudButton::Kind::Recenter, 0, 0});
            actions_left = rec_r.x;
        }
#else
        (void)kActionGap;
#endif

        const float action_div_x = actions_left - 11.0f;
        ui.fill(action_div_x, r1y + 3.0f, 1.0f, r1h - 6.0f, kHair2);

        const float presets_x = lay.px + pad_x;
        const float presets_w = std::max(120.0f, (action_div_x - 10.0f) - presets_x);
        const float seg_w = std::floor((presets_w - kSegGap * 3.0f) / 4.0f);
        for (int i = 0; i < 4; ++i) {
            const gt3r::UiRect r{presets_x + float(i) * (seg_w + kSegGap), r1y, seg_w, r1h};
            const bool active = hud_preset_ == i;
            const bool hov = lay.hovering && r.contains(lay.mx, lay.my);
            if (i > 0) ui.fill(r.x - 1.0f, r.y + 4.0f, 1.0f, r.h - 8.0f, kHair1);
            if (active && hov) ui.fill(r.x, r.y, r.w, r.h, kRowFocus);
            else if (active) ui.fill(r.x, r.y, r.w, r.h, kChipActive);
            else if (hov) ui.fill(r.x, r.y, r.w, r.h, kRowHover);
            if (active) {
                const float ul_pad = std::min(4.0f, r.w * 0.2f);
                ui.fill(r.x + ul_pad, r.bottom() - 1.5f, r.w - ul_pad * 2.0f, 1.5f, kGtRed);
            }
            const std::string lbl = Ui::clip_scaled(hud_preset_label(i, lay.pt), std::max(0.0f, r.w - 6.0f), TextScale::Meta);
            ui.text_scaled_center_in(r.x, r.w, std::floor(r.y + (r.h - lay.meta_h) * 0.5f), lbl, TextScale::Meta,
                                     (active || hov) ? kInk1 : kInk2);
            pause_hud_buttons_.push_back({r, PauseHudButton::Kind::Preset, i, 0});
        }
    }

    void draw_pause_toggles_row(Ui& ui, const PausePanelLayout& lay, float div1_y, float r2h) {
        using namespace ui_v4;
        const float pad_x = lay.has_vr ? 14.0f : 8.0f;
        constexpr float kTogGap = 2.0f;
        constexpr float kDotR = 2.2f; // crisp ~8-9px indicator at 720p (hollow ring OFF vs solid dot ON)
        constexpr float kDotGap = 5.0f;

        ui.fill(lay.px + pad_x, div1_y, lay.pw - pad_x * 2.0f, 1.0f, kHair1);

        const char* toggle_names[5] = {
            tr(lay.pt, "Mapa", "Map"), tr(lay.pt, "Tempos", "Times"), tr(lay.pt, "Painel", "Gauges"),
            tr(lay.pt, "Espelho", "Mirror"), tr(lay.pt, "Telemetria", "Telemetry")
        };
        const bool toggle_vals[5] = {hud_map_, hud_time_, hud_meter_, hud_mirror_, hud_telemetry_};
        const float r2y = div1_y + 2.0f;
        const float tog_w = std::floor((lay.pw - pad_x * 2.0f - kTogGap * 4.0f) / 5.0f);
        // Elevated off-state luminance so toggles stay legible at the bottom of Quest 3 lenses under FFR 1.
        const Color kOffRing{186, 198, 218, 224};
        const Color kOffText{186, 198, 218, 255};
        for (int i = 0; i < 5; ++i) {
            const gt3r::UiRect r{lay.px + pad_x + float(i) * (tog_w + kTogGap), r2y, tog_w, r2h};
            const bool on = toggle_vals[i];
            const bool hov = lay.hovering && r.contains(lay.mx, lay.my);
            if (i > 0) ui.fill(r.x - 1.0f, r.y + 3.0f, 1.0f, r.h - 6.0f, kHair1);
            if (hov) ui.fill(r.x, r.y, r.w, r.h, kRowHover);
            const float max_tw = std::max(0.0f, r.w - (kDotR * 2.0f + kDotGap + 6.0f));
            const std::string lbl = Ui::clip_scaled(toggle_names[i], max_tw, TextScale::Body);
            const float tw = Ui::text_scaled_width(lbl, TextScale::Body);
            const float content_w = kDotR * 2.0f + kDotGap + tw;
            const float start_x = std::floor(r.x + (r.w - content_w) * 0.5f);
            const float dot_cx = start_x + kDotR;
            const float dot_cy = r.y + r.h * 0.5f;
            if (on) {
                ui.fill_circle(dot_cx, dot_cy, kDotR, kGtEmerald);
            } else {
                draw_circle_ring(ui, dot_cx, dot_cy, kDotR, 0.9f, hov ? kInk1 : kOffRing);
            }
            ui.text_scaled(start_x + kDotR * 2.0f + kDotGap, std::floor(r.y + (r.h - lay.body_h) * 0.5f),
                           lbl, TextScale::Body, (on || hov) ? kInk1 : kOffText);
            pause_hud_buttons_.push_back({r, PauseHudButton::Kind::Toggle, i, 0});
        }
    }

#if GT3R_XR
    void draw_pause_vr_steppers_row(App& app, Ui& ui, const PausePanelLayout& lay, float div2_y) {
        using namespace ui_v4;
        const float pad_x = lay.has_vr ? 14.0f : 8.0f;
        constexpr float kColGap = 8.0f;
        constexpr float kStepBtnW = 17.0f;
        constexpr float kStepBtnH = 12.5f;

        const gt3r::xr::Settings& st = app.xr()->settings();
        ui.fill(lay.px + pad_x, div2_y, lay.pw - pad_x * 2.0f, 1.0f, kHair1);
        const float r3_lbl_y = div2_y + 2.5f;
        const float r3_btn_y = div2_y + 10.5f;
        const float col_w = std::floor((lay.pw - pad_x * 2.0f - kColGap * 3.0f) / 4.0f);
        struct VrCtrl { const char* name; float val; float step; const char* fmt; };
        // Order matches Settings > VR & Display (Tamanho, Distância, Altura, Lateral).
        const VrCtrl ctrls[4] = {
            {tr(lay.pt, "Tamanho", "Size"),       st.hud_width,    0.10f, "%.1fm"},
            {tr(lay.pt, "Distância", "Distance"), st.hud_distance, 0.10f, "%.1fm"},
            {tr(lay.pt, "Altura", "Height"),     -st.hud_drop,     0.04f, "%+.2fm"},
            {tr(lay.pt, "Lateral", "Offset"),     st.hud_offset_x, 0.05f, "%+.2fm"},
        };
        const auto draw_step_btn = [&](const gt3r::UiRect& br, std::string_view sym, bool hot) {
            ui.fill_round(br.x, br.y, br.w, br.h, kRadius, hot ? kTrackBg : kRowHover);
            ui.frame_round(br.x, br.y, br.w, br.h, kRadius, 1.0f, hot ? kHair3 : kHair2);
            ui.text_scaled_center_in(br.x, br.w, std::floor(br.y + (br.h - lay.meta_h) * 0.5f), sym, TextScale::Meta,
                                     hot ? kInk1 : kInk2);
        };
        for (int i = 0; i < 4; ++i) {
            const float cx = lay.px + pad_x + float(i) * (col_w + kColGap);
            if (i > 0) {
                ui.fill(cx - kColGap * 0.5f, div2_y + 2.5f, 1.0f, (lay.py + lay.ph - 3.0f) - (div2_y + 2.5f), kHair1);
            }
            const gt3r::UiRect minus_r{cx, r3_btn_y, kStepBtnW, kStepBtnH};
            const gt3r::UiRect plus_r{cx + col_w - kStepBtnW, r3_btn_y, kStepBtnW, kStepBtnH};
            const bool hov_m = lay.hovering && minus_r.contains(lay.mx, lay.my);
            const bool hov_p = lay.hovering && plus_r.contains(lay.mx, lay.my);
            ui.text_scaled_center_in(cx, col_w, r3_lbl_y, ctrls[i].name, TextScale::Meta,
                                     (hov_m || hov_p) ? kInk2 : kInk3);
            draw_step_btn(minus_r, "-", hov_m);
            draw_step_btn(plus_r, "+", hov_p);
            const float shown_val = std::abs(ctrls[i].val) < 0.0005f ? 0.0f : ctrls[i].val;
            char vbuf[20];
            std::snprintf(vbuf, sizeof vbuf, ctrls[i].fmt, double(shown_val));
            ui.text_scaled_center_in(cx + kStepBtnW, col_w - kStepBtnW * 2.0f,
                                     std::floor(r3_btn_y + (kStepBtnH - lay.meta_h) * 0.5f), vbuf, TextScale::Meta, kInk1);
            pause_hud_buttons_.push_back({minus_r, PauseHudButton::Kind::VrDelta, i, -ctrls[i].step});
            pause_hud_buttons_.push_back({plus_r, PauseHudButton::Kind::VrDelta, i, +ctrls[i].step});
        }
    }
#endif

    void draw_pause_hud_panel(App& app, Ui& ui) {
        using namespace ui_v4;
        pause_hud_buttons_.clear();
        pause_hud_rect_ = {};

        PausePanelLayout lay;
        lay.pt = ui_pt(app.config());
#if GT3R_XR
        lay.has_vr = app.xr() != nullptr;
#endif
        const float W = ui.width();
        lay.pw = std::min(W - 24.0f, 540.0f);
        // Stay strictly in the safe band y >= 282 below the native GT4 Pause menu (~y=278):
        // Compact 67u VR panel -> py = 289 (11u clear below Exit, letting rear bumper breathe); flat 44u -> py = 312.
        lay.ph = lay.has_vr ? 67.0f : 44.0f;
        lay.px = std::floor((W - lay.pw) * 0.5f);
        lay.py = std::max(282.0f, std::floor(Ui::kHeight - lay.ph - 4.0f));
        lay.meta_h = Ui::text_scaled_height(TextScale::Meta);
        lay.body_h = Ui::text_scaled_height(TextScale::Body);

        pause_hud_rect_ = {lay.px, lay.py, lay.pw, lay.ph};
        ui.touch_first(pause_hud_rect_);

        // V4 opaque motorsport plate (kDrawerBg, 2u corners, 1u hairline border) so native GT4
        // speedometer, tachometer and pedal gauges never bleed through behind Pause controls.
        ui.fill_round(lay.px, lay.py, lay.pw, lay.ph, kRadius, kDrawerBg);
        ui.frame_round(lay.px, lay.py, lay.pw, lay.ph, kRadius, 1.0f, kHair2);
        ui.fill(lay.px + 1.0f, lay.py, lay.pw - 2.0f, 1.0f, kHair3);

        lay.hovering = app.mouse_at(lay.mx, lay.my);
        for (const gt3r::PointerInput::Action& a : app.pointer()) {
            if (a.kind == gt3r::PointerInput::Action::Kind::Hover || a.kind == gt3r::PointerInput::Action::Kind::Click) {
                lay.mx = a.x, lay.my = a.y, lay.hovering = true;
            }
        }

        const float r1y = lay.py + (lay.has_vr ? 3.0f : 4.0f);
        constexpr float r1h = 17.0f;
        constexpr float r2h = 15.0f;
        draw_pause_presets_row(ui, lay, r1y, r1h);

        const float div1_y = r1y + r1h + 2.0f;
        draw_pause_toggles_row(ui, lay, div1_y, r2h);

#if GT3R_XR
        if (lay.has_vr) {
            const float div2_y = div1_y + 2.0f + r2h + 2.0f;
            draw_pause_vr_steppers_row(app, ui, lay, div2_y);
        }
#endif
    }

    int hud_preset_ = 0;
    bool hud_map_ = true, hud_time_ = true, hud_lap_ = true, hud_position_ = true;
    bool hud_meter_ = true, hud_mirror_ = true, hud_telemetry_ = true, hud_compact_ = false, hud_alerts_ = true;
    std::string hud_toast_;
    double hud_toast_time_ = 0;
    double quick_restart_hold_ = 0;
    std::vector<PauseHudButton> pause_hud_buttons_;
    gt3r::UiRect pause_hud_rect_{};
    menu::Runtime* menus_ = nullptr;    // the race's menus run on these (from the menus that asked)
    OptionsTiles options_tiles_;        // the Options' Screen and Settings tiles there
    std::unique_ptr<menu::Runtime> own_menus_; // a scripted run's
    std::string sequence_;              // the race sequence ("single_race")
    std::unique_ptr<MenuPainter> painter_;
    std::vector<u32> replay_picture_; // the run's, for a saved replay (replay_picture.h)
    bool quick_ = false, option_ = false, car_settings_ = false, spectator_ = false;
    double clock_ = 0;
    gt3r::race::FramePacer pacer_;
    Uint64 step_ns_ = 0, last_frame_ns_ = 0, render_end_ns_ = 0, outside_ns_ = 0;
    std::vector<float> work_ms_, interval_ms_;
};

} // namespace

std::unique_ptr<Screen> make_race_screen(App& app) {
    if (const char* e = SDL_getenv("GT4R_RACE"); e && (std::string(",") + e).find(",players=2") != std::string::npos) return make_split_screen(app, nullptr);
    return std::make_unique<RaceScreen>(app);
}
std::unique_ptr<Screen> make_race_screen(App& app, const RaceStart& start) {
    if (start.sequence == "split_battle") return make_split_screen(app, &start);
    return std::make_unique<RaceScreen>(app, &start);
}

} // namespace gt4r
