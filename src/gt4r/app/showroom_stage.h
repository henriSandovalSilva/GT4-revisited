#pragma once

// Live 3D Showroom Stage rendered inside 2D menu screens (Hub, Selector, Settings) via View3D::draw().
//
// Design contracts (Wave 15.2):
// - Strictly asynchronous car loading (CarVisual::make_unuploaded on worker + <= 3 ms incremental
//   upload_one() on main thread) so VR 72/90 Hz never hitches while browsing cars or paints.
// - Synchronized procedural studio floor, lighting, fog and clearcoat reflections across all 4
//   gt3r::xr::LoftTheme rooms (works identically with GT3R_XR=0 and GT3R_XR=1).
// - Low 3/4 hero camera shifted to the right via off-axis frustum projection so orbiting with
//   Right Stick or pointer drag always pivots smoothly around the car's geometric center.
// - Explicit release() frees View3D targets, CarVisual and stage floor GPU buffers before
//   entering a race to protect unified RAM/VRAM on Quest 3.

#include "app/ui.h"
#include "gt4r/race/car_spec.h"
#include "gt4r/race/car_visual.h"
#include "render/gpu_model.h"
#include "render/view3d.h"
#include "xr/xr_screen_manip.h"

#include <SDL3/SDL_rect.h>

#include <future>
#include <map>
#include <memory>
#include <optional>
#include <string>

namespace gt4r::db {
class SpecDb;
}

namespace gt4r {

class App;

class ShowroomStage {
public:
    ShowroomStage() = default;
    ~ShowroomStage();
    ShowroomStage(const ShowroomStage&) = delete;
    ShowroomStage& operator=(const ShowroomStage&) = delete;

    // Requests a car and paint index asynchronously. Keeps rendering the previous car until the
    // new one finishes building and uploading. Safe to call every frame with the current selection.
    void request_car(App& app, const std::string& car_label, int paint_index = 0);

    // Syncs lighting, reflections, clear color, fog and procedural floor to the active VR Loft theme.
    void set_theme(gt3r::xr::LoftTheme theme);
    gt3r::xr::LoftTheme theme() const { return theme_; }

    // Off-axis hero framing (smoothly damped):
    //   ndc_offset_x > 0 shifts car to the right (e.g. +0.28 Hub, +0.26 Selector Car, +0.44 Settings)
    //   ndc_offset_y > 0 lifts car upward (e.g. +0.16 Selector Car above bottom carousel)
    //   zoom_scale   > 1 zooms slightly closer; < 1 pulls back.
    void set_framing(float ndc_offset_x, float ndc_offset_y = -0.02f, float zoom_scale = 1.0f);
    void snap_framing(float ndc_offset_x, float ndc_offset_y = -0.02f, float zoom_scale = 1.0f);

    void set_turntable(bool enabled) { turntable_ = enabled; }
    void reset_camera();

    struct InputOptions {
        gt3r::UiRect drag_area{0.0f, 0.0f, 640.0f, 360.0f};
        bool allow_drag = true;
        bool allow_stick = true;
    };

    // Advances async loading, incremental GPU upload, Right Stick orbit, pointer drag/wheel orbit,
    // and smooth framing interpolation. Call once per frame from Screen::update().
    void update(App& app, double dt, const InputOptions& input);
    void update(App& app, double dt) { update(app, dt, InputOptions{}); }

    // Renders the themed studio floor and car into `rect` (UI logical units) via View3D::draw().
    // Falls back cleanly to a themed dark studio gradient when no GPU context is available.
    void render(App& app, gt3r::Ui& ui, const SDL_FRect& rect = {0, 0, 640, 360});

    // Explicitly frees View3D, targets, CarVisual and floor GPU resources. Call before launching
    // RaceScreen so Quest 3 unified RAM/VRAM is not pinned by showroom assets during races.
    void release();

    bool ready() const { return car_ != nullptr; }
    bool loading() const { return loading_.valid() || building_ != nullptr || pending_.has_value(); }
    const std::string& car_label() const { return wanted_car_; }
    int paint_index() const { return wanted_paint_; }

private:
    struct PendingRequest {
        std::string car_label;
        int paint_index = 0;
    };

    void start_async_load(App& app, const std::string& car_label, int paint_index);
    void poll_async_load(App& app);
    bool apply_camera_input(App& app, float fdt, const InputOptions& input);
    void ensure_floor(gt3r::render::GpuContext& gpu);
    void compute_car_bounds();
    const std::string* lookup_car_model(db::SpecDb& db, u32 mods_gen, const std::string& car_label);

    const db::SpecDb* models_db_ = nullptr;
    u32 models_gen_ = 0;
    std::map<std::string, std::string> models_;

    gt3r::xr::LoftTheme theme_ = gt3r::xr::LoftTheme::F1Garage;
    gt3r::xr::LoftTheme floor_theme_ = gt3r::xr::LoftTheme::F1Garage;
    bool floor_built_ = false;

    std::unique_ptr<gt3r::render::View3D> view_;
    std::unique_ptr<gt3r::render::GpuModel> floor_model_;

    // Currently displayed car (kept alive while a replacement builds/uploads).
    std::unique_ptr<race::CarVisual> car_;
    race::CarSpec car_spec_{};
    std::string displayed_key_;

    // Async build + incremental upload pipeline.
    std::string wanted_car_;
    int wanted_paint_ = 0;
    std::string wanted_key_;
    std::string loading_key_;
    race::CarSpec loading_spec_{};
    std::future<std::unique_ptr<race::CarVisual>> loading_;
    std::unique_ptr<race::CarVisual> building_;
    std::string building_key_;
    race::CarSpec building_spec_{};
    std::optional<PendingRequest> pending_;
    bool failed_current_ = false;
    bool released_ = false;

    // Auto-framed geometry metrics of the currently displayed car.
    float base_distance_ = 5.4f;
    float target_y_ = 0.52f;
    float bound_radius_ = 2.4f;

    // Camera orbit state (low 3/4 front-left hero angle looking slightly toward the left title).
    static constexpr float kDefaultYaw = 0.64f;
    static constexpr float kDefaultPitch = 0.145f;
    float yaw_ = kDefaultYaw;
    float pitch_ = kDefaultPitch;
    float zoom_ = 1.0f;
    float target_yaw_ = kDefaultYaw;
    float target_pitch_ = kDefaultPitch;
    float target_zoom_ = 1.0f;
    float idle_time_ = 0.0f;
    bool turntable_ = true;

    // Off-axis frustum framing (smoothed).
    float offset_x_ = 0.28f;
    float offset_y_ = -0.02f;
    float framing_zoom_ = 1.0f;
    float target_offset_x_ = 0.28f;
    float target_offset_y_ = -0.02f;
    float target_framing_zoom_ = 1.0f;

    // Pointer drag orbit tracking.
    bool dragging_ = false;
    float drag_last_x_ = 0.0f;
    float drag_last_y_ = 0.0f;

    // Shadow state cache so we only rebuild shadow colors when theme/car changes.
    bool shadow_dirty_ = true;
};

} // namespace gt4r
