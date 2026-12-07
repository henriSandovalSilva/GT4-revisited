#pragma once

// How a mod car's body differs from its body car's model (formats/db/mod_cars.h): the borrowed model stretched to the car's
// dimensions ([car] fit_body), or a body of the mod's own (binary glTF, [model]) drawn in its place in that model, with the
// body car's wheels, lamps, shadows, driver and camera places (CarVisual::Options::mod_body).

#include "gt4r/base/types.h"
#include "formats/model/car_model.h"

#include <array>
#include "race/car_lamp_list.h"

#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace gt4r::db {
class SpecDb;
}

namespace gt4r::race {

struct ModCarBody {
    std::optional<gt3r::BodyFit> fit;             // the borrowed body (and its shadow, lamps, camera places) stretched
    std::shared_ptr<const Bytes> glb;             // a body of its own: the model's body at every level of detail
    std::string glb_path;
    std::shared_ptr<const Bytes> wheel;           // [model] wheel: custom .glb, GT3RIM1-wrapped .glb, or MDLS wheel set
    std::shared_ptr<const Bytes> showroom_wheel;  // optional showroom wheel when [model] wheel names a mod wheel with a separate menu rim
    std::string wheel_key;                        // identifies the wheel for key()
    std::optional<std::array<float, 3>> paint;    // its paint materials' color (0..1): the paint chosen of [paints]
    float lower = 0;                              // m: [model] lower_mm
    gt3r::race::ModLamps lamps; // [lamps]: the body of its own's lamp glows (race/car_lamp_list.h)
    // [cockpit]: optional VR cockpit settings (mod_cars.h).
    std::optional<std::array<float, 3>> cockpit_seat;
    bool hide_driver_in_vr = false;
    bool has_interior = false;
    // What tells two bodies apart (the race keeps one model of each).
    std::string key() const;
};

// A mod car's body for the menus' model (`menu`) or a race's at a time of day (0 day, 1 evening, 2 night), in paint `paint`
// (the menus' number); none for a disc car or a mod car drawn as its body car is. Reads the .glb.
std::optional<ModCarBody> mod_car_body(db::SpecDb& db, const std::string& label, bool menu, int time_of_day, int paint);

} // namespace gt4r::race
