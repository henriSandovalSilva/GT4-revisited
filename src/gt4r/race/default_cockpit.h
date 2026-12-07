#pragma once

// Procedural low-poly 3D VR default cockpits (with optional .glb overrides in mods/cockpits/)
// for GT4's closed-cabin cars when viewed in VR in-car camera.
//
// Coordinate frame of DefaultCockpit::add_items():
//   `seat_world` places the driver's nominal centred eye at (0, 0, 0) in course space,
//   with axes +X right, +Y up, -Z forward (matching vr_seat_place in vr_seat.h).
//   The steering wheel hub sits ~0.44m ahead (-Z) and ~0.24m below (-Y) eye level,
//   tilted ~20 deg toward the driver, spinning around its column axis by `steer_rad`
//   (positive = turning right / clockwise from the driver's POV).

#include "gt4r/base/types.h"
#include "gt4r/race/simulation.h"
#include "render/gpu_model.h"
#include "render/view3d.h"

#include <memory>
#include <optional>
#include <string_view>
#include <vector>

namespace gt3r {
class Vfs;
}

namespace gt4r::db {
class SpecDb;
}

namespace gt4r::race {

enum class CockpitCategory : u8 {
    StreetLHD,
    StreetRHD,
    GtRace,
    OpenWheel,
};

// Short lowercase key matching optional override files `mods/cockpits/<key>.glb`:
// "street_lhd", "street_rhd", "gt_race", "open_wheel".
const char* cockpit_category_key(CockpitCategory category);

// Classifies a car into one of the 4 default cockpit templates using:
//   - optional driver seat lateral offset (`driver_x`: metres right of centre; < -0.05 LHD, > +0.05 RHD)
//   - optional SpecDb (GENERIC_CAR category & maker)
//   - car label and display name heuristics (OpenWheel / GtRace / RHD fallback)
CockpitCategory classify_cockpit(db::SpecDb* db, std::string_view car_label, std::string_view car_name = {},
                                 std::optional<float> driver_x = std::nullopt);

// Steering wheel angle in radians (+ = turning right) from CarState for the given cockpit category.
float cockpit_steer_rad(const CarState& car, CockpitCategory category);

class DefaultCockpit {
public:
    // Builds the cockpit shell and animated steering wheel for `category`.
    // If `vfs` is non-null and `mods/cockpits/<key>.glb` exists and loads cleanly, uses it instead
    // of the procedural geometry.
    DefaultCockpit(gt3r::render::GpuContext& ctx, CockpitCategory category, const gt3r::Vfs* vfs = nullptr);
    ~DefaultCockpit();
    DefaultCockpit(const DefaultCockpit&) = delete;
    DefaultCockpit& operator=(const DefaultCockpit&) = delete;

    CockpitCategory category() const { return category_; }
    bool valid() const { return shell_ && shell_->valid(); }

    // Appends the cockpit shell and animated steering wheel to `items`.
    // `seat_world`: driver nominal eye frame -> course space (+X right, +Y up, -Z ahead).
    // `steer_rad`: steering wheel rotation in radians (+ = turning right / clockwise from driver).
    void add_items(std::vector<gt3r::render::DrawItem>& items, const gt3r::render::Mat4& seat_world, float steer_rad) const;

private:
    CockpitCategory category_;
    std::unique_ptr<gt3r::render::GpuModel> shell_;
    std::unique_ptr<gt3r::render::GpuModel> wheel_;
    gt3r::render::Mat4 shell_offset_; // non-zero local anchor so render_eyes never confuses shell with sky dome
    gt3r::render::Mat4 wheel_rest_;   // hub translation + column tilt (or .glb steering_wheel node rest pose)
};

} // namespace gt4r::race
