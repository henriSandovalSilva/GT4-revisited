#pragma once

// Lightweight 3D garage/loft environment rendered behind the 2D virtual screen in VR menus
// (when !stereo && settings.loft_room). Loads mods/loft/room.glb if present, otherwise builds
// a procedural dark architectural loft (~500 tris, dark floor + recessed light strips).

#if GT3R_XR

#include "render/gpu_context.h"
#include "render/gpu_model.h"
#include "render/view3d.h"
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

    // Lazily builds or loads the loft scene and renders it into both XR eye canvases.
    // Returns true when both eyes rendered cleanly.
    bool render(gt3r::render::GpuContext& gpu, gt3r::xr::Session& xr, const std::string& mods_dir);

    // Releases GPU resources; call before GpuContext / xr::Session teardown.
    void reset();

private:
    void ensure_loaded(gt3r::render::GpuContext& gpu, const std::string& mods_dir);

    std::unique_ptr<gt3r::render::View3D> view_;
    std::unique_ptr<gt3r::render::GpuModel> model_;
    bool tried_ = false;
};

} // namespace gt4r

#endif // GT3R_XR
