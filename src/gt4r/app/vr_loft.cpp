#include "gt4r/app/vr_loft.h"

#if GT3R_XR

#include "base/file.h"
#include "base/log.h"
#include "formats/model/gltf.h"
#include "render/math3d.h"
#include "scene/model.h"

#include <cmath>
#include <cstring>
#include <vector>

namespace gt4r {

namespace {

namespace render = gt3r::render;
namespace scene = gt3r::scene;
namespace xr_ns = gt3r::xr;
using gt3r::Bytes;
using gt3r::ByteSpan;

render::DrawOptions make_draw_options(xr_ns::LoftTheme theme) {
    const xr_ns::LoftLighting l = xr_ns::loft_room_lighting(theme);
    render::DrawOptions opt{};
    std::memcpy(opt.clear, l.clear, sizeof(opt.clear));
    opt.light_dir = l.light_dir;
    opt.ambient = l.ambient;
    opt.gt3_lighting = true;
    std::memcpy(opt.light_ambient, l.light_ambient, sizeof(opt.light_ambient));
    std::memcpy(opt.light_diffuse, l.light_diffuse, sizeof(opt.light_diffuse));
    std::memcpy(opt.light_specular, l.light_specular, sizeof(opt.light_specular));
    opt.fill_count = l.fill_count;
    std::memcpy(opt.fill_dir, l.fill_dir, sizeof(opt.fill_dir));
    std::memcpy(opt.fill_diffuse, l.fill_diffuse, sizeof(opt.fill_diffuse));
    std::memcpy(opt.fill_specular, l.fill_specular, sizeof(opt.fill_specular));
    opt.fog = l.fog;
    std::memcpy(opt.fog_color, l.fog_color, sizeof(opt.fog_color));
    opt.fog_start = l.fog_start;
    opt.fog_end = l.fog_end;
    opt.fog_max = l.fog_max;
    // Indoor dark rooms: zero out daytime env_sky so aerial_fog_color() never blends Rayleigh blue
    // sky haze into the room's dark atmospheric fog.
    opt.env_sky[0] = opt.env_sky[1] = opt.env_sky[2] = 0.0f;
    std::memcpy(opt.env_horizon, l.fog_color, sizeof(opt.env_horizon));
    std::memcpy(opt.env_ground, l.fog_color, sizeof(opt.env_ground));
    return opt;
}

bool same_f(float a, float b, float eps = 1e-4f) { return std::fabs(a - b) <= eps; }

bool same_vec3(const render::Vec3& a, const render::Vec3& b, float eps = 1e-4f) {
    return same_f(a.x, b.x, eps) && same_f(a.y, b.y, eps) && same_f(a.z, b.z, eps);
}

bool same_manip_visual(const xr_ns::ScreenManipVisual& a, const xr_ns::ScreenManipVisual& b) {
    if (a.visible != b.visible || a.hovered != b.hovered || a.mode != b.mode || a.show_ray != b.show_ray ||
        a.screen.curved != b.screen.curved)
        return false;
    if (!same_f(a.aspect, b.aspect) || !same_f(a.frame_alpha, b.frame_alpha, 5e-4f) ||
        !same_f(a.corners_alpha, b.corners_alpha, 5e-4f))
        return false;
    if (!same_f(a.screen.distance, b.screen.distance) || !same_f(a.screen.width, b.screen.width) ||
        !same_f(a.screen.offset_y, b.screen.offset_y) || !same_f(a.screen.yaw, b.screen.yaw) ||
        !same_f(a.screen.curvature, b.screen.curvature))
        return false;
    if (a.show_ray && (!same_vec3(a.ray_origin, b.ray_origin) || !same_vec3(a.ray_end, b.ray_end)))
        return false;
    return true;
}

} // namespace

void VrLoft::reset() {
    overlay_.reset();
    model_.reset();
    view_.reset();
    has_last_manip_ = false;
    overlay_active_ = false;
    tried_ = false;
    using_custom_glb_ = false;
}

void VrLoft::ensure_loaded(gt3r::render::GpuContext& gpu, const std::string& mods_dir, xr_ns::LoftTheme theme) {
    if (tried_ && (using_custom_glb_ || loaded_theme_ == theme)) return;
    const bool first_load = !tried_;
    tried_ = true;
    if (!view_) view_ = std::make_unique<render::View3D>(gpu);

    scene::Model cpu_model;
    bool loaded_glb = false;
    if (first_load && !mods_dir.empty()) {
        const std::string glb_path = mods_dir + "/loft/room.glb";
        if (const std::optional<Bytes> data = gt3r::read_host_file(glb_path)) {
            try {
                gt3r::GlbOptions opt{};
                opt.reflections = false;
                opt.separate_steering_wheel = false;
                opt.separate_interior = false;
                opt.separate_lods = false;
                cpu_model = gt3r::load_glb(ByteSpan(*data), opt, "loft");
                loaded_glb = !cpu_model.meshes.empty();
                if (loaded_glb) {
                    using_custom_glb_ = true;
                    LOG_INFO("VR Loft: loaded custom room %s", glb_path.c_str());
                }
            } catch (const std::exception& e) {
                LOG_WARN("VR Loft: failed to load %s (%s), using procedural theme", glb_path.c_str(), e.what());
            }
        }
    }

    if (!loaded_glb) {
        cpu_model = xr_ns::build_loft_room(theme);
        loaded_theme_ = theme;
        const render::ModelStats st = render::model_stats(cpu_model);
        const xr_ns::LoftThemeInfo& info = xr_ns::loft_theme_info(theme);
        LOG_INFO("VR Loft: procedural room '%s' ready (%zu tris, %zu textures)",
                 info.key, st.triangles, cpu_model.textures.size());
    }

    auto gm = std::make_unique<render::GpuModel>(gpu, cpu_model, false, false);
    if (gm->valid()) model_ = std::move(gm);
    else LOG_WARN("VR Loft: GPU upload failed");
}

void VrLoft::update_overlay(gt3r::render::GpuContext& gpu, const xr_ns::ScreenManipVisual* manip) {
    if (!manip || !manip->visible || manip->frame_alpha <= 0.01f) {
        overlay_active_ = false;
        has_last_manip_ = false;
        return;
    }
    if (has_last_manip_ && overlay_ && overlay_->valid() && same_manip_visual(last_manip_, *manip)) {
        overlay_active_ = true;
        return;
    }
    const scene::Model cpu = xr_ns::build_screen_manip_overlay(*manip);
    if (cpu.meshes.empty()) {
        overlay_active_ = false;
        has_last_manip_ = false;
        return;
    }
    if (!overlay_) {
        auto gm = std::make_unique<render::GpuModel>(gpu, cpu, false, false);
        if (gm->valid()) overlay_ = std::move(gm);
        else {
            overlay_active_ = false;
            has_last_manip_ = false;
            return;
        }
    } else if (!overlay_->update_geometry(cpu.meshes)) {
        overlay_.reset();
        overlay_active_ = false;
        has_last_manip_ = false;
        return;
    }
    last_manip_ = *manip;
    has_last_manip_ = true;
    overlay_active_ = true;
}

bool VrLoft::render(gt3r::render::GpuContext& gpu, gt3r::xr::Session& xr, const std::string& mods_dir,
                    xr_ns::LoftTheme theme, const xr_ns::ScreenManipVisual* manip) {
    ensure_loaded(gpu, mods_dir, theme);
    if (!view_ || !model_ || !model_->valid()) return false;

    update_overlay(gpu, manip);

    const bool draw_overlay = overlay_active_ && overlay_ && overlay_->valid();
    std::vector<render::DrawItem> items;
    items.reserve(draw_overlay ? 2 : 1);
    {
        render::DrawItem room{};
        room.model = model_.get();
        room.transform = render::Mat4::identity();
        items.push_back(room);
    }
    if (draw_overlay) {
        render::DrawItem chrome{};
        chrome.model = overlay_.get();
        chrome.transform = render::Mat4::identity();
        chrome.late = true; // draw spatial screen handles & aim ray cleanly over the room
        items.push_back(chrome);
    }

    const render::DrawOptions opt = make_draw_options(theme);

    for (int i = 0; i < 2; ++i) {
        const gt3r::xr::Eye& e = xr.eye(i);
        if (!e.canvas) return false;
        // Always match e.canvas's real pixel dimensions so View3D::draw_to() never creates an
        // MSAA/Depth size mismatch during a dynamic-resolution transition out of a stereo race.
        float cw = 0.0f, ch = 0.0f;
        if (!SDL_GetTextureSize(e.canvas, &cw, &ch)) return false;
        const int target_w = int(std::lround(cw));
        const int target_h = int(std::lround(ch));
        if (target_w <= 0 || target_h <= 0) return false;
        SDL_GPUTexture* target = static_cast<SDL_GPUTexture*>(
            SDL_GetPointerProperty(SDL_GetTextureProperties(e.canvas), SDL_PROP_TEXTURE_GPU_TEXTURE_POINTER, nullptr));
        if (!target) return false;
        const render::Mat4 world = e.pose.matrix();
        const render::Mat4 view = render::inverse(world);
        const render::Mat4 proj = e.projection(0.05f, 60.0f);
        if (!view_->draw_to(target, target_w, target_h, view, proj, e.pose.pos, items, opt)) return false;
    }
    return true;
}

} // namespace gt4r

#endif // GT3R_XR
