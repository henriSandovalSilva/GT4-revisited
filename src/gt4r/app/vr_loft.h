#pragma once

// Thematic 3D VR Loft environments rendered behind the 2D virtual screen in VR menus
// (when !stereo && settings.loft_room). Supports 4 built-in AAA procedural rooms
// (F1 Pit Garage, GT Showroom, Modern Cozy Loft, Dark Cinema) with instant hot-swap,
// optional custom mods/loft/room.glb override, and optional 3D spatial screen handles
// (Horizon OS-style MoveBar, Curved/Flat toggle, corner resize brackets, and aim ray).

#if GT3R_XR

#include "render/gpu_context.h"
#include "render/gpu_model.h"
#include "render/view3d.h"
#include "xr/xr_loft_rooms.h"
#include "xr/xr_screen_manip.h"
#include "xr/xr_session.h"

#include <memory>
#include <string>

namespace gt4r {

class VrLoft {
public:
    VrLoft() = default;
    ~VrLoft() = default;
    VrLoft(const VrLoft&) = delete;
    VrLoft& operator=(const VrLoft&) = delete;

    // Backward-compatible overload: renders the default AAA theme (F1 Pit Garage) or mods/loft/room.glb.
    bool render(gt3r::render::GpuContext& gpu, gt3r::xr::Session& xr, const std::string& mods_dir) {
        return render(gpu, xr, mods_dir, gt3r::xr::LoftTheme::F1Garage, nullptr);
    }

    // Renders the selected thematic VR Loft room (hot-swapping GPU geometry if `theme` changed)
    // plus optional 3D spatial screen manipulation handles into both XR eye canvases.
    bool render(gt3r::render::GpuContext& gpu, gt3r::xr::Session& xr, const std::string& mods_dir,
                gt3r::xr::LoftTheme theme, const gt3r::xr::ScreenManipVisual* manip = nullptr);

    // Releases GPU resources; call before GpuContext / xr::Session teardown.
    void reset();

private:
    void ensure_loaded(gt3r::render::GpuContext& gpu, const std::string& mods_dir, gt3r::xr::LoftTheme theme);
    void update_overlay(gt3r::render::GpuContext& gpu, const gt3r::xr::ScreenManipVisual* manip);

    std::unique_ptr<gt3r::render::View3D> view_;
    std::unique_ptr<gt3r::render::GpuModel> model_;
    std::unique_ptr<gt3r::render::GpuModel> overlay_;
    gt3r::xr::ScreenManipVisual last_manip_{};
    bool has_last_manip_ = false;
    bool overlay_active_ = false;
    bool tried_ = false;
    bool using_custom_glb_ = false;
    gt3r::xr::LoftTheme loaded_theme_ = gt3r::xr::LoftTheme::F1Garage;
};

} // namespace gt4r

#endif // GT3R_XR
