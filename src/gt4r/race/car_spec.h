#pragma once

// What the race view needs of a car from the database: where its wheels are and how large, the
// rev counter's numbers, its paints. docs/formats/model.md "Wheels as the game places them",
// docs/formats/race_display.md "The meters".

#include "gt4r/formats/db/specdb.h"
#include "gt4r/race/rail_simulation.h"

#include <array>
#include <optional>
#include <string>
#include <vector>

namespace gt4r::race {

// Index 0 front, 1 rear; metres.
struct CarSpec {
    float wheelbase = 2.6f;
    float half_track[2] = {0.75f, 0.75f};  // from the car's middle to a hub's middle
    float ride_height[2] = {0.13f, 0.13f}; // the body's underside above the road
    float tire_width[2] = {0.2f, 0.2f};
    float tire_radius[2] = {0.31f, 0.31f}; // R: rim radius + sidewall
    float rim_radius[2] = {0.2f, 0.2f};    // r
    // The height the top of a tire may reach in the model's frame (the car file's info +0x58 / +0x5C;
    // 0: no limit): the drawn hub rises at most to this less R.
    float tire_top[2] = {0, 0};
    float red_line = 7000, rev_limit = 7500; // revolutions per minute
    bool from_database = false; // false: a row was missing and the values above are stand-ins
};
CarSpec read_car_spec(db::SpecDb& db, const std::string& car_label);

// The Pat0 paint of each of a car's paint rows, in the rows' order (VARIATION +0x04, less 1).
std::vector<u32> car_paints(db::SpecDb& db, const std::string& car_label);
// A paint's chip words (its row's +0x24 .. +0x33, 0x445B28): its colors and their flags, as the menus' color chips take them.
std::array<u32, 4> paint_chip(db::SpecDb& db, const std::string& car_label, u32 paint);

// The body's box (VARIATION +0x10, metres): height above the model's y = 0, width, length ahead of and behind its origin.
std::optional<std::array<float, 4>> car_box(db::SpecDb& db, const std::string& car_label);

// The car's open-top kind (GENERIC_CAR +0x14, 0x448968): 0 a closed car, 1 a convertible with a closed and an open body, 2
// an open car; 0 when the car has no row.
int open_top_kind(db::SpecDb& db, const std::string& car_label);
// Whether a race draws a car's open body (car/open/<model>) in place of its closed one (car/lod/<model>), as RaceBase::vf38
// (0x3882F8) decides it for each car: kind 2 always; kind 1 in a race of at most two cars on a course that is not dirt (the
// COURSE row's +0x10 not 2), unless it is the split-screen battle (RaceSplitBattleBase::vf25). Arcade's open-top option is
// this rule: choosing the open top cuts the field to two cars.
bool open_body(int open_top_kind, size_t cars, bool dirt_course, bool split_screen, bool always_open_top = false);

// The stand-in simulation's car of those sizes.
RailCar rail_car(const CarSpec& spec);

} // namespace gt4r::race
