#pragma once

// The race display drawn from the disc: the pictures of race_display/gt4/<region>/display.gpb,
// the fonts of font/system.fnt, the words of the race's text table, the course's map, and the
// places the game's program gives each element. docs/formats/race_display.md.

#include "gt4r/app/app.h"
#include "gt4r/race/race_display.h"
#include "gt4r/race/strobe.h"

#include <memory>
#include <optional>
#include <span>
#include <set>
#include <string>
#include <vector>

namespace gt4r {

// What the display shows this frame.
struct HudState {
    float speed = 0;                  // metres per second
    float rpm = 0, red_line = 7000, rev_limit = 7500;
    float top_speed = 70;             // metres per second: the speedometer's face
    int gear = 1;                     // -1 reverse, 0 neutral
    bool clutch_closed = true;        // the clutch is locked (0x343BE0): the gear's digit in full, else at half
    std::array<int, 3> signs{}; // the stability aid's, the brake's and the oil's signs: 0 out, 1 half lit, 2 lit, 3 blinking
    float gear_flash = 0;             // 1 as a new gear is taken with the clutch locked, falling to 0 in 0.15 s
    bool stepless = false;            // a stepless gearbox: forward "C"
    bool driver_view = false;         // the car's own views' panel (in-car, roof, bumper), else the small one
    int place = 1;                    // 1 the leader
    int lap = 1, laps = 0;            // the lap being driven; the race's laps (0: no count)
    bool no_lap = false;              // no lap count at all
    s64 lap_ms = -1, best_ms = -1, last_ms = -1;
    struct Dot {
        float x = 0, z = 0;
    };
    std::vector<Dot> cars;            // every car's place on the course; the first is the player's
    std::vector<int> letters;         // a network race: each car's letter (0 "A" .. 5 "F", its entry), in place of the dots
    double time = 0;                  // seconds since the race began, for the pulsing marker
    std::string message;              // the big middle message ("3", "START", "FINISH"); UTF-8
    float message_opacity = 0;
    std::string event;                // the line under the times ("L1/3   1'23.456")
    bool event_notice = false;        // the line is a notice of the race's (shown in a replay with its display off too)
    float event_opacity = 0;
    std::string event_gap;            // a section time's gap to the car ahead at the split ("+0'05.800"), under the line
    float event_gap_opacity = 0;
    int event_gap_car = -1;           // the car the gap is to: its picture beside the gap (-1 none)
    std::string card_title, card_line; // a replay's opening card: the car, its power, tires and the race
    float card_opacity = 0;
    std::string status;               // the status line over the panel ("FULL THROTTLE"); UTF-8
    float status_opacity = 0;
    bool status_red = false;          // (a penalty's seconds)
    std::string points_title, points_line; // the A-spec points' two lines (0x39C570, 0x39C6D0)
    float points_opacity = 0;
    bool fuel_on = true; // the race counts fuel (its gauge over the chase views)
    bool refuel = false; // the refuel bar (0x2D78), with the fuel and the tank (liters)
    float refuel_fuel = 0, refuel_tank = 0;
    std::string tooltip; // the help strip's line in place of B-spec's (the pit menu's, the refuel bar's); UTF-8
    float logo_opacity = 0;           // a replay's opening: the course's logo at the bottom right
    std::string caption_title, caption_artist; // a replay: the music's caption at the bottom left
    float caption_opacity = 0;
    bool replay = false;              // a replay (its opening card, caption, logo and mode's plate)
    bool replay_display = false;      // the replay's display on (else only the logo)
    std::string mode_text;            // a replay: its playback mode's plate
    float mode_opacity = 0;
    float replay_cover = 0, replay_shown = 1, mini_logo = 1; // a replay's opening: the black over the picture, the display after the card, the small logo after the caption
    bool replay_paused = false;       // a replay held still: "Press SELECT to resume" on a strip
    float opacity = 1;                // of the whole display
    // The panels' smaller parts.
    float lateral_g = 0;              // the G meter's value in g: the sideways push felt (+ right: the point to the right)
    float throttle = 0, brake = 0;    // the pedals, 0..1
    int suggested_gear = -1;          // the gear the car's driver would take for the corner ahead (-1 none)
    bool suggested_blink = false;     // the driver is braking for it (D +0x41): the suggested gear blinks
    bool shift_lamp = false;          // the engine past the gearbox's up-shift revolutions: the shift lamp blinks
    float trip_m = 0;                 // meters the car ran this race: the odometer's figure without one
    std::optional<u32> odometer_m;    // the car's odometer (meters, its condition block's)
    float fuel = 1, tire_wear = 1;    // 0..1 left
    std::optional<float> nitrous;    // fraction left when the car has a kit
    // The boost gauge of the driver's panel: the car has a turbocharger (P +0x230, the boost's cap, not 0), and its intake
    // pressure (F +0x508: 1 at full throttle without boost, 1 + the boost under it).
    bool turbo = false;
    float boost = 0;
    // The tire diagram, drawn only in a race that wears its tires (RaceTireWearDisplay's flag):
    // each wheel's color by its wear level (front left, front right, rear left, rear right), and
    // B-spec's pit command waiting ("P" lit, the box saying "Pit Stop").
    bool tires_on = false;
    u32 tire_rgb[4] = {0, 0, 0, 0}; // 0xBBGGRR
    bool pit_command = false;
    // B-spec (the player directs, the computer drives his car): display mode 1's places (the total
    // time in place of the best and last laps), the commands' bar and the help strip.
    bool bspec = false;
    int pace = 3;                     // 1 .. 5 (the words key_pace1 .. 5)
    bool overtake = false;            // the overtake command is on
    s64 total_ms = -1;                // the race's time
    // The single race's display with the total time (race::total_time_display: 10 laps or more, a time limit): "Total Time" and
    // the race's time, "Best Lap" and the best lap in place of the best and the last laps.
    bool total_display = false;
    bool help = true;                 // the help strip along the bottom
    std::string strip_name;           // Select Car: the followed car's name on the strip, over the help line
    float strip_name_opacity = 0;
    std::string car_name;             // a replay: the followed car's name on the text line, after the car changed
    float car_name_opacity = 0;
    // A license test (the race's kind 3): no place, the three target times with their trophies in place
    // of the last lap (ms; <= 0 none).
    bool license = false;
    s64 targets[3] = {-1, -1, -1};
    int cones = 0, cones_total = 0; // a test that counts cones: those knocked down, of how many (0: it counts none)
    // A two-player half (0 the whole picture's display): 1 one above the other, 2 side by side; which of the two.
    int split = 0, half = 0;
    bool event_gap_lead = false; // the gap is a lead (blue), not behind (red)
    // The display's parts the options leave on (race_display_*).
    bool show_map = true, show_time = true, show_lap = true, show_position = true, show_meter = true, show_car_name = true;
    // Granular HUD controls & Time Trial VR telemetry.
    bool show_telemetry = true;       // secondary panel parts (G-meter, pedals, tires, fuel, nitrous, boost, odometer, signs)
    bool compact_meter = false;       // slim digital speed + gear + shift lamp + RPM bar in place of full panel
    bool show_alerts = true;          // false in Clean VR: hides routine splits/notices while keeping START/FINISH/Penalty
    bool show_mirror = true;          // true when the virtual rear-view mirror is active (guides Live Delta placement)
    bool time_trial_hud = false;      // true in time_trial / freerun (non-replay)
    bool has_live_delta = false;      // true when a reference lap exists for continuous delta
    s64 live_delta_ms = 0;            // negative = ahead (green), positive = behind (red)
    struct SectorSplit {
        s64 current_ms = -1;          // individual sector time on current lap (-1 = pending)
        s64 best_ms = -1;             // session best for this sector (-1 = none)
        int state = 0;                // 0 = neutral, 1 = session best (purple), 2 = ahead of ref (green), 3 = behind (amber)
    };
    std::vector<SectorSplit> sectors; // S1, S2, S3
    s64 optimal_ms = -1;              // theoretical best lap (sum of best sectors, -1 if incomplete)
    // Ours, touch screens: the on-screen controls showing (UI units of the game's picture); the meters at the bottom right move
    // left just clear of them (App::touch_control_bounds).
    std::vector<SDL_FRect> touch_controls;
};

class RaceHud {
public:
    // `gtcm`: the course's map section (slot 33).
    RaceHud(App& app, ByteSpan gtcm);
    ~RaceHud();
    // False when the disc's program is not the one the places were read from, or a file is
    // missing: nothing is drawn.
    bool ready() const;
    void draw(Ui& ui, const HudState& s);
    // Only a license test's three target times with their trophies (over its results page).
    void draw_license_targets(Ui& ui, const HudState& s);
    // The two-player halves' layouts are the program's (HudState::split).
    bool split_ready() const;
    // The race's words by key ("RaceStart"); the key itself when the table has none.
    std::string word(const std::string& key) const;
    bool mph() const;
    // The speed in mph (else km/h): the options' unit (unit_velocity); the disc's region by default.
    void set_mph(bool on);
    // The menus' language (the options' `language`: Europe's player's choice): its pictures' pack
    // (race_display/gt4/<language>/display.gpb) and words (rtext/race<language>.rt2) where the disc has them.
    void set_language(App& app, const std::string& language);
    // A race movie (the pause menu, the results) as its player shows it now, over the whole canvas:
    // its shapes, pictures and texts (the texts' words looked up in the race's text table).
    // `externals`: the pictures the program supplies (the results' car icons), where they go on the
    // canvas, for the caller to draw.
    struct MovieExternal {
        std::string name;
        float x = 0, y = 0; // the canvas (640 x 480)
        float scale = 1;    // the placed picture's scale
        float opacity = 1;
    };
    void draw_movie(const race::StrobeMovie& movie, const race::StrobePlayer& player, std::vector<MovieExternal>* externals = nullptr);
    // A movie's text field whose words are cut to its box's width with "..." (the Race Monitor's car names: 0x3DA668
    // fits them with 0x48F790 to the field's width).
    void fit_field(const race::StrobeMovie::TextField* field) { fitted_fields_.insert(field); }
    // The course map fitted in a box `size` canvas units across centred on (cx, cy), each car's letter at its
    // place (`lit` the one drawn orange): the Race Monitor's MAP_PANEL.
    struct Letter {
        float x = 0, z = 0;
        char letter = 'A';
    };
    // A paint's chip (its words' colors in bands, the gloss over them) at a place of the canvas.
    void draw_chip(float x, float y, float w, float h, const std::array<u32, 4>& words);
    // A plain box in a GS colour (R the low byte, alpha 0x80 full) on the canvas (640 x 480): the Race Monitor's sector bars.
    void draw_box(float x, float y, float w, float h, u32 color, float opacity);
    // The help strip with its line (a movie's page).
    void draw_strip(const std::string& words);
    void draw_map_box(float cx, float cy, float size, std::span<const Letter> cars, size_t lit);
    // The course map at a place of the screen, its picture's top left at (x, y), `k` screen pixels a picture pixel, with the
    // marks point_target (`rival` false) or point_rival at course places (the Analyzer's course map, 0x11FF98).
    struct Mark {
        float x = 0, z = 0;
        bool rival = false;
    };
    void draw_map_on_screen(float x, float y, float k, std::span<const Mark> marks, float opacity);
    // The Race Monitor's tire panel (its movie's external "tire", 0x3D7EAC): the tire diagram at (x0 + 12, y0 + 10) of the
    // external's box and the fuel gauge at (x0 + 60, y0 + 44), both from their top left, at the external's opacity; the
    // diagram's tires black while the race wears none, the gauge at a quarter of it while no fuel is counted (0x354E38).
    void draw_monitor_tires(float x0, float y0, float opacity, const HudState& s);
    // The course's logo (piece/crs_logo/<course>.img, a Tex1 picture) for the replays' opening.
    void set_course_logo(ByteSpan tex1);
    // The 640 x 480 canvas on the screen.
    // (`edge` -1: the canvas of the parts at the top, 1 of those at the bottom, which a picture narrower than 4:3 moves out to its
    // edges; 0 the middle's)
    static SDL_FRect canvas(float edge = 0);
    // The pointer's hovers and taps (UI units) on a movie's buttons drawn on the canvas (StrobePlayer::point):
    // a hover or a tap on a button focuses it, a tap on the focused one chooses it. True when one was tapped.
    static bool point_movie(const App& app, race::StrobePlayer& player);
    // Whether one of a movie's buttons drawn on the canvas is under (x, y), UI units.
    static bool movie_button_at(const race::StrobePlayer& player, float x, float y);
    // The event line's place on the canvas in the display `s` draws (false: none).
    bool event_line_at(const HudState& s, float& x, float& y) const;

private:
    std::set<const race::StrobeMovie::TextField*> fitted_fields_;
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace gt4r
