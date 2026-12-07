#include "gt4r/app/vr_loft.h"

#if GT3R_XR

#include "base/file.h"
#include "base/log.h"
#include "formats/model/gltf.h"
#include "render/math3d.h"
#include "scene/model.h"

#include <algorithm>
#include <cmath>
#include <vector>

namespace gt4r {

namespace {

namespace render = gt3r::render;
namespace scene = gt3r::scene;
using gt3r::Bytes;
using gt3r::ByteSpan;
using gt3r::u32;
using gt3r::u8;

constexpr u32 rgba8(u8 r, u8 g, u8 b, u8 a = 255) {
    return u32(r) | (u32(g) << 8) | (u32(b) << 16) | (u32(a) << 24);
}

struct MeshBuilder {
    scene::Mesh mesh;

    void add_quad(const render::Vec3& a, const render::Vec3& b, const render::Vec3& c, const render::Vec3& d,
                  const render::Vec3& n, u32 color) {
        const u32 base = u32(mesh.vertices.size());
        auto push = [&](const render::Vec3& p) {
            scene::Vertex v{};
            v.pos[0] = p.x, v.pos[1] = p.y, v.pos[2] = p.z;
            v.normal[0] = n.x, v.normal[1] = n.y, v.normal[2] = n.z;
            v.color = color;
            mesh.vertices.push_back(v);
        };
        push(a);
        push(b);
        push(c);
        push(d);
        mesh.indices.push_back(base + 0);
        mesh.indices.push_back(base + 1);
        mesh.indices.push_back(base + 2);
        mesh.indices.push_back(base + 0);
        mesh.indices.push_back(base + 2);
        mesh.indices.push_back(base + 3);
    }

    void add_box(float x0, float y0, float z0, float x1, float y1, float z1, u32 color) {
        // +Y top
        add_quad({x0, y1, z1}, {x1, y1, z1}, {x1, y1, z0}, {x0, y1, z0}, {0, 1, 0}, color);
        // -Y bottom
        add_quad({x0, y0, z0}, {x1, y0, z0}, {x1, y0, z1}, {x0, y0, z1}, {0, -1, 0}, color);
        // +Z front (facing +Z)
        add_quad({x0, y0, z1}, {x1, y0, z1}, {x1, y1, z1}, {x0, y1, z1}, {0, 0, 1}, color);
        // -Z back (facing -Z)
        add_quad({x1, y0, z0}, {x0, y0, z0}, {x0, y1, z0}, {x1, y1, z0}, {0, 0, -1}, color);
        // +X right
        add_quad({x1, y0, z1}, {x1, y0, z0}, {x1, y1, z0}, {x1, y1, z1}, {1, 0, 0}, color);
        // -X left
        add_quad({x0, y0, z0}, {x0, y0, z1}, {x0, y1, z1}, {x0, y1, z0}, {-1, 0, 0}, color);
    }

    void finish_primitive(u32 first_index, u32 flags, const scene::Material* mat = nullptr) {
        const u32 count = u32(mesh.indices.size()) - first_index;
        if (count == 0) return;
        scene::Primitive p{};
        p.first_index = first_index;
        p.index_count = count;
        p.texture = -1;
        p.flags = flags;
        if (mat) p.material = *mat;
        mesh.primitives.push_back(p);
    }
};

// Procedural dark motorsport showroom / Meta-style loft (~450-550 tris, zero textures).
// XR seated space: origin at player head (0, 0, 0), floor at y = -1.25 m, -Z forward.
scene::Model build_procedural_loft() {
    scene::Model model;
    model.name = "vr_loft_procedural";

    MeshBuilder b;
    b.mesh.name = "loft";

    const float floor_y = -1.25f;
    const float ceil_y = 2.95f;
    const float half_w = 5.4f;
    const float z_front = -7.2f;
    const float z_back = 4.8f;

    // 1. Lit architectural shell: dark tiled floor, matte walls, ceiling, columns and plinth.
    const u32 lit_start = u32(b.mesh.indices.size());

    // Subdivided floor grid (6x6 dark slate tiles with subtle tonal variation for 6DOF grounding).
    const int nx = 6, nz = 6;
    const float dx = (2.0f * half_w) / float(nx);
    const float dz = (z_back - z_front) / float(nz);
    for (int ix = 0; ix < nx; ++ix) {
        for (int iz = 0; iz < nz; ++iz) {
            const float x0 = -half_w + float(ix) * dx;
            const float x1 = x0 + dx;
            const float z0 = z_front + float(iz) * dz;
            const float z1 = z0 + dz;
            const bool alt = ((ix + iz) & 1) != 0;
            const u32 col = alt ? rgba8(24, 27, 33) : rgba8(19, 22, 27);
            b.add_quad({x0, floor_y, z1}, {x1, floor_y, z1}, {x1, floor_y, z0}, {x0, floor_y, z0}, {0, 1, 0}, col);
        }
    }

    // Center viewing carpet / dark concrete pad under the player.
    b.add_box(-2.6f, floor_y, -5.6f, 2.6f, floor_y + 0.015f, 1.4f, rgba8(15, 17, 22));

    // Raised front architectural plinth under the virtual screen horizon.
    b.add_box(-4.2f, floor_y, z_front + 0.1f, 4.2f, floor_y + 0.18f, z_front + 1.1f, rgba8(28, 32, 40));

    // Matte dark concrete walls (inward-facing normals).
    const u32 wall_col = rgba8(30, 34, 42);
    const u32 wall_dark = rgba8(22, 25, 32);
    // Front wall (facing +Z)
    b.add_quad({-half_w, floor_y, z_front}, {half_w, floor_y, z_front}, {half_w, ceil_y, z_front}, {-half_w, ceil_y, z_front},
               {0, 0, 1}, wall_dark);
    // Back wall (facing -Z)
    b.add_quad({half_w, floor_y, z_back}, {-half_w, floor_y, z_back}, {-half_w, ceil_y, z_back}, {half_w, ceil_y, z_back},
               {0, 0, -1}, wall_dark);
    // Left wall (facing +X)
    b.add_quad({-half_w, floor_y, z_back}, {-half_w, floor_y, z_front}, {-half_w, ceil_y, z_front}, {-half_w, ceil_y, z_back},
               {1, 0, 0}, wall_col);
    // Right wall (facing -X)
    b.add_quad({half_w, floor_y, z_front}, {half_w, floor_y, z_back}, {half_w, ceil_y, z_back}, {half_w, ceil_y, z_front},
               {-1, 0, 0}, wall_col);
    // Ceiling (facing -Y)
    b.add_quad({-half_w, ceil_y, z_front}, {half_w, ceil_y, z_front}, {half_w, ceil_y, z_back}, {-half_w, ceil_y, z_back},
               {0, -1, 0}, rgba8(18, 20, 26));

    // Structural side ribs/columns + overhead beams (4 bays along Z for crisp stereo parallax).
    const u32 rib_col = rgba8(38, 43, 52);
    const float bay_z[4] = {-5.4f, -2.6f, 0.2f, 3.0f};
    for (float bz : bay_z) {
        // Left & right columns
        b.add_box(-half_w, floor_y, bz - 0.16f, -half_w + 0.32f, ceil_y, bz + 0.16f, rib_col);
        b.add_box(half_w - 0.32f, floor_y, bz - 0.16f, half_w, ceil_y, bz + 0.16f, rib_col);
        // Overhead transverse beam
        b.add_box(-half_w + 0.32f, ceil_y - 0.24f, bz - 0.14f, half_w - 0.32f, ceil_y, bz + 0.14f, rib_col);
    }

    // Subtle matte acoustic slats along the front wall behind the screen.
    for (int i = -3; i <= 3; ++i) {
        const float sx = float(i) * 1.15f;
        b.add_box(sx - 0.06f, floor_y + 0.18f, z_front, sx + 0.06f, ceil_y - 0.24f, z_front + 0.12f, rgba8(34, 38, 46));
    }

    scene::Material shell_mat{};
    shell_mat.valid = true;
    shell_mat.ambient[0] = 0.42f, shell_mat.ambient[1] = 0.45f, shell_mat.ambient[2] = 0.52f;
    shell_mat.diffuse[0] = 0.85f, shell_mat.diffuse[1] = 0.88f, shell_mat.diffuse[2] = 0.94f;
    shell_mat.specular[0] = 0.12f, shell_mat.specular[1] = 0.14f, shell_mat.specular[2] = 0.18f;
    shell_mat.shininess = 18.0f;
    b.finish_primitive(lit_start, 0, &shell_mat);

    // 2. Unlit emissive light strips: overhead garage light bars, recessed floor guides & front accent.
    const u32 unlit_start = u32(b.mesh.indices.size());

    // Overhead cool-white light bars recessed between beams.
    const u32 ceil_light = rgba8(190, 214, 245);
    const float light_z[3] = {-4.0f, -1.2f, 1.6f};
    for (float lz : light_z) {
        b.add_quad({-2.8f, ceil_y - 0.02f, lz - 0.09f}, {2.8f, ceil_y - 0.02f, lz - 0.09f},
                   {2.8f, ceil_y - 0.02f, lz + 0.09f}, {-2.8f, ceil_y - 0.02f, lz + 0.09f}, {0, -1, 0}, ceil_light);
    }

    // Recessed floor LED guide rails framing the viewing zone (subtle GT-blue / ice accent).
    const u32 floor_accent = rgba8(72, 148, 235);
    const float fy = floor_y + 0.018f;
    for (float sx : {-2.62f, 2.62f}) {
        b.add_quad({sx - 0.025f, fy, 1.4f}, {sx + 0.025f, fy, 1.4f},
                   {sx + 0.025f, fy, -5.6f}, {sx - 0.025f, fy, -5.6f}, {0, 1, 0}, floor_accent);
    }

    // Subtle warm-amber horizon strip along the front plinth edge.
    const u32 plinth_accent = rgba8(215, 138, 62);
    b.add_quad({-4.15f, floor_y + 0.182f, z_front + 1.04f}, {4.15f, floor_y + 0.182f, z_front + 1.04f},
               {4.15f, floor_y + 0.182f, z_front + 1.09f}, {-4.15f, floor_y + 0.182f, z_front + 1.09f},
               {0, 1, 0}, plinth_accent);

    // Subtle vertical side wall accent strips beside the front bay.
    const u32 wall_accent = rgba8(60, 122, 200);
    b.add_quad({-half_w + 0.02f, floor_y + 0.35f, -5.0f}, {-half_w + 0.02f, floor_y + 0.35f, -5.06f},
               {-half_w + 0.02f, ceil_y - 0.45f, -5.06f}, {-half_w + 0.02f, ceil_y - 0.45f, -5.0f},
               {1, 0, 0}, wall_accent);
    b.add_quad({half_w - 0.02f, floor_y + 0.35f, -5.06f}, {half_w - 0.02f, floor_y + 0.35f, -5.0f},
               {half_w - 0.02f, ceil_y - 0.45f, -5.0f}, {half_w - 0.02f, ceil_y - 0.45f, -5.06f},
               {-1, 0, 0}, wall_accent);

    b.finish_primitive(unlit_start, scene::kUnlit);

    model.meshes.push_back(std::move(b.mesh));
    model.compute_bounds();
    return model;
}

} // namespace

void VrLoft::reset() {
    model_.reset();
    view_.reset();
    tried_ = false;
}

void VrLoft::ensure_loaded(gt3r::render::GpuContext& gpu, const std::string& mods_dir) {
    if (tried_) return;
    tried_ = true;
    view_ = std::make_unique<render::View3D>(gpu);

    scene::Model cpu_model;
    bool loaded_glb = false;
    if (!mods_dir.empty()) {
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
                if (loaded_glb) LOG_INFO("VR Loft: loaded custom room %s", glb_path.c_str());
            } catch (const std::exception& e) {
                LOG_WARN("VR Loft: failed to load %s (%s), using procedural loft", glb_path.c_str(), e.what());
            }
        }
    }
    if (!loaded_glb) {
        cpu_model = build_procedural_loft();
        const render::ModelStats st = render::model_stats(cpu_model);
        LOG_INFO("VR Loft: procedural room ready (%zu tris)", st.triangles);
    }

    auto gm = std::make_unique<render::GpuModel>(gpu, cpu_model, false, false);
    if (gm->valid()) model_ = std::move(gm);
    else LOG_WARN("VR Loft: GPU upload failed");
}

bool VrLoft::render(gt3r::render::GpuContext& gpu, gt3r::xr::Session& xr, const std::string& mods_dir) {
    ensure_loaded(gpu, mods_dir);
    if (!view_ || !model_ || !model_->valid()) return false;

    std::vector<render::DrawItem> items;
    render::DrawItem item{};
    item.model = model_.get();
    item.transform = render::Mat4::identity();
    items.push_back(item);

    render::DrawOptions opt{};
    opt.clear[0] = 0.03f, opt.clear[1] = 0.035f, opt.clear[2] = 0.048f, opt.clear[3] = 1.0f;
    opt.light_dir = render::normalize(render::Vec3{0.25f, 0.92f, 0.30f});
    opt.ambient = 0.30f;
    opt.light_ambient[0] = 0.32f, opt.light_ambient[1] = 0.35f, opt.light_ambient[2] = 0.42f;
    opt.light_diffuse[0] = 0.85f, opt.light_diffuse[1] = 0.90f, opt.light_diffuse[2] = 0.98f;
    opt.light_specular[0] = 0.35f, opt.light_specular[1] = 0.40f, opt.light_specular[2] = 0.50f;
    opt.fog = true;
    opt.fog_color[0] = 0.03f, opt.fog_color[1] = 0.035f, opt.fog_color[2] = 0.048f;
    opt.fog_start = 6.0f;
    opt.fog_end = 22.0f;
    opt.fog_max = 0.72f;

    for (int i = 0; i < 2; ++i) {
        const gt3r::xr::Eye& e = xr.eye(i);
        if (!e.canvas || e.width <= 0 || e.height <= 0) return false;
        SDL_GPUTexture* target = static_cast<SDL_GPUTexture*>(
            SDL_GetPointerProperty(SDL_GetTextureProperties(e.canvas), SDL_PROP_TEXTURE_GPU_TEXTURE_POINTER, nullptr));
        if (!target) return false;
        const render::Mat4 world = e.pose.matrix();
        const render::Mat4 view = render::inverse(world);
        const render::Mat4 proj = e.projection(0.05f, 60.0f);
        if (!view_->draw_to(target, e.width, e.height, view, proj, e.pose.pos, items, opt)) return false;
    }
    return true;
}

} // namespace gt4r

#endif // GT3R_XR
