#include "gt4r/app/showroom_stage.h"

#include "base/log.h"
#include "gt4r/app/app.h"
#include "gt4r/app/ui/ui_tokens.h"
#include "gt4r/formats/db/specdb.h"
#include "gt4r/formats/model/car_model.h"
#include "gt4r/race/light_model.h"
#include "gt4r/race/mod_car_body.h"
#include "render/math3d.h"
#include "scene/model.h"
#include "xr/xr_loft_rooms.h"

#include <SDL3/SDL_timer.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
#include <iterator>
#include <vector>

namespace gt4r {

namespace {

namespace render = gt3r::render;
namespace scene = gt3r::scene;
namespace xr = gt3r::xr;
using render::Mat4;
using render::Vec3;

constexpr float kPi = 3.14159265f;
constexpr float kTwoPi = 6.28318530f;
constexpr float kMinPitch = 0.055f;
constexpr float kMaxPitch = 0.56f;
constexpr float kMinZoom = 0.78f;
constexpr float kMaxZoom = 1.38f;
constexpr float kTurntableSpeed = 0.085f; // gentle showcase rotation (rad/s)
constexpr float kTurntableResumeSec = 4.0f;
constexpr Uint64 kUploadBudgetNs = 3'000'000ULL; // <= 3 ms/frame to keep VR 72/90 Hz smooth

constexpr u32 rgba8(u8 r, u8 g, u8 b, u8 a = 255) {
    return u32(r) | (u32(g) << 8) | (u32(b) << 16) | (u32(a) << 24);
}

u8 clamp_u8(float v) { return u8(std::clamp(int(std::lround(v)), 0, 255)); }

float hash2(int x, int y, u32 seed = 0x9E3779B9u) {
    u32 h = u32(x) * 374761393u + u32(y) * 668265263u + seed * 1442695041u;
    h = (h ^ (h >> 13)) * 1274126177u;
    h ^= (h >> 16);
    return float(h & 0xFFFFu) * (1.0f / 65535.0f);
}

float damp_alpha(float speed, float dt) {
    if (dt <= 0.0f) return 1.0f;
    return 1.0f - std::exp(-speed * dt);
}

course::Vec3 cv(const Vec3& v) { return {v.x, v.y, v.z}; }

Vec3 apply_mat(const Mat4& m, const Vec3& v, float w) {
    return {m.at(0, 0) * v.x + m.at(0, 1) * v.y + m.at(0, 2) * v.z + m.at(0, 3) * w,
            m.at(1, 0) * v.x + m.at(1, 1) * v.y + m.at(1, 2) * v.z + m.at(1, 3) * w,
            m.at(2, 0) * v.x + m.at(2, 1) * v.y + m.at(2, 2) * v.z + m.at(2, 3) * w};
}

race::CarState showroom_rest_state(const race::CarSpec& spec) {
    const float ride = 0.5f * (spec.ride_height[0] + spec.ride_height[1]);
    const Mat4 model = render::translate({0.0f, ride, 0.0f});
    race::CarState s;
    s.position = cv(apply_mat(model, {0.0f, 0.0f, 0.0f}, 1.0f));
    s.right = cv(render::normalize(apply_mat(model, {1.0f, 0.0f, 0.0f}, 0.0f)));
    s.up = cv(render::normalize(apply_mat(model, {0.0f, 1.0f, 0.0f}, 0.0f)));
    s.forward = cv(render::normalize(apply_mat(model, {0.0f, 0.0f, -1.0f}, 0.0f)));
    for (int w = 0; w < 4; ++w) {
        const int axle = w / 2;
        const float x = (w & 1) ? spec.half_track[axle] : -spec.half_track[axle];
        const float z = axle == 0 ? -spec.wheelbase * 0.5f : spec.wheelbase * 0.5f;
        s.wheels[w].center = cv(apply_mat(model, {x, spec.tire_radius[axle] - spec.ride_height[axle], z}, 1.0f));
    }
    return s;
}

std::string make_car_key(const std::string& label, int paint) {
    return label + "#" + std::to_string(std::max(0, paint));
}

// ---------------------------------------------------------------------------
// Procedural showroom studio floor synchronized with the 4 LoftThemes
// (<= 300 triangles, 128x128 procedural texture, ~16 KB VRAM)

scene::Texture make_floor_texture(xr::LoftTheme theme) {
    constexpr u32 kN = 128;
    std::vector<u32> px(size_t(kN) * kN);

    if (theme == xr::LoftTheme::ModernLoft) {
        // Warm wide-plank architectural oak/walnut floor.
        for (u32 y = 0; y < kN; ++y) {
            const int plank = int(y / 32);
            const float tint = (hash2(plank, 5, 77u) - 0.5f) * 14.0f;
            const bool h_seam = (y % 32 == 0);
            for (u32 x = 0; x < kN; ++x) {
                const bool v_seam = ((x + u32(plank) * 43u) % kN) == 0;
                const float fiber = std::sin(float(y) * 0.85f + std::sin(float(x) * 0.07f + float(plank)) * 2.0f) * 6.0f;
                const float micro = (hash2(int(x), int(y), 79u) - 0.5f) * 4.0f;
                float d = tint + fiber + micro;
                if (h_seam || v_seam) d -= 20.0f;
                px[size_t(y) * kN + x] = rgba8(clamp_u8(54.0f + d), clamp_u8(41.0f + d * 0.82f), clamp_u8(31.0f + d * 0.65f));
            }
        }
    } else {
        // Sealed motorsport epoxy (F1Garage), dark slate (GtShowroom) or obsidian studio (DarkCinema).
        const float br = theme == xr::LoftTheme::F1Garage ? 30.0f : theme == xr::LoftTheme::GtShowroom ? 22.0f : 16.0f;
        const float bg = theme == xr::LoftTheme::F1Garage ? 35.0f : theme == xr::LoftTheme::GtShowroom ? 27.0f : 18.0f;
        const float bb = theme == xr::LoftTheme::F1Garage ? 44.0f : theme == xr::LoftTheme::GtShowroom ? 38.0f : 23.0f;
        const bool grid_seams = (theme != xr::LoftTheme::DarkCinema);
        for (u32 y = 0; y < kN; ++y) {
            for (u32 x = 0; x < kN; ++x) {
                const bool seam = grid_seams && (x == 0 || y == 0 || x == 64 || y == 64);
                const bool bevel = grid_seams && (x == 1 || y == 1 || x == 65 || y == 65);
                const float grain = (hash2(int(x), int(y), 17u) - 0.5f) * 8.0f;
                const float macro = std::sin(float(x) * 0.098f) * std::cos(float(y) * 0.098f) * 3.5f;
                float d = grain + macro;
                if (seam) d -= 14.0f;
                else if (bevel) d += 5.0f;
                px[size_t(y) * kN + x] = rgba8(clamp_u8(br + d), clamp_u8(bg + d), clamp_u8(bb + d * 1.06f));
            }
        }
    }

    scene::Texture tex{};
    tex.name = "showroom_floor";
    tex.width = kN;
    tex.height = kN;
    tex.rgba = scene::Texels(std::move(px));
    return tex;
}

void push_quad(scene::Mesh& mesh, const Vec3& p0, const Vec3& p1, const Vec3& p2, const Vec3& p3,
               const Vec3& n, float u0, float v0, float u1, float v1, u32 col) {
    const u32 base = u32(mesh.vertices.size());
    const Vec3 pts[4] = {p0, p1, p2, p3};
    const float uvs[4][2] = {{u0, v0}, {u1, v0}, {u1, v1}, {u0, v1}};
    for (int i = 0; i < 4; ++i) {
        scene::Vertex v{};
        v.pos[0] = pts[i].x, v.pos[1] = pts[i].y, v.pos[2] = pts[i].z;
        v.normal[0] = n.x, v.normal[1] = n.y, v.normal[2] = n.z;
        v.uv[0] = uvs[i][0], v.uv[1] = uvs[i][1];
        v.color = col;
        mesh.vertices.push_back(v);
    }
    mesh.indices.push_back(base + 0);
    mesh.indices.push_back(base + 1);
    mesh.indices.push_back(base + 2);
    mesh.indices.push_back(base + 0);
    mesh.indices.push_back(base + 2);
    mesh.indices.push_back(base + 3);
}

void push_ring(scene::Mesh& mesh, float r_in, float r_out, float y, int segs, u32 col_in, u32 col_out) {
    const u32 base = u32(mesh.vertices.size());
    for (int i = 0; i <= segs; ++i) {
        const float a = float(i) * kTwoPi / float(segs);
        const float ca = std::cos(a), sa = std::sin(a);
        scene::Vertex vi{}, vo{};
        vi.pos[0] = ca * r_in, vi.pos[1] = y, vi.pos[2] = sa * r_in;
        vi.normal[1] = 1.0f;
        vi.color = col_in;
        vo.pos[0] = ca * r_out, vo.pos[1] = y, vo.pos[2] = sa * r_out;
        vo.normal[1] = 1.0f;
        vo.color = col_out;
        mesh.vertices.push_back(vi);
        mesh.vertices.push_back(vo);
    }
    for (int i = 0; i < segs; ++i) {
        const u32 a = base + u32(i * 2);
        // CCW winding from +Y so lit floor normals stay front-facing (+Y) seamlessly with the center disc.
        mesh.indices.push_back(a + 0);
        mesh.indices.push_back(a + 3);
        mesh.indices.push_back(a + 1);
        mesh.indices.push_back(a + 0);
        mesh.indices.push_back(a + 2);
        mesh.indices.push_back(a + 3);
    }
}

void push_textured_ring(scene::Mesh& mesh, float r_in, float r_out, float y, int segs,
                        float uv_scale, u32 col_in, u32 col_out) {
    const u32 base = u32(mesh.vertices.size());
    for (int i = 0; i <= segs; ++i) {
        const float a = float(i) * kTwoPi / float(segs);
        const float ca = std::cos(a), sa = std::sin(a);
        const float xi = ca * r_in, zi = sa * r_in;
        const float xo = ca * r_out, zo = sa * r_out;
        scene::Vertex vi{}, vo{};
        vi.pos[0] = xi, vi.pos[1] = y, vi.pos[2] = zi;
        vi.normal[1] = 1.0f;
        vi.uv[0] = xi * uv_scale, vi.uv[1] = zi * uv_scale;
        vi.color = col_in;
        vo.pos[0] = xo, vo.pos[1] = y, vo.pos[2] = zo;
        vo.normal[1] = 1.0f;
        vo.uv[0] = xo * uv_scale, vo.uv[1] = zo * uv_scale;
        vo.color = col_out;
        mesh.vertices.push_back(vi);
        mesh.vertices.push_back(vo);
    }
    for (int i = 0; i < segs; ++i) {
        const u32 a = base + u32(i * 2);
        // CCW winding from +Y so lit floor normals stay front-facing (+Y) seamlessly with the center disc.
        mesh.indices.push_back(a + 0);
        mesh.indices.push_back(a + 3);
        mesh.indices.push_back(a + 1);
        mesh.indices.push_back(a + 0);
        mesh.indices.push_back(a + 2);
        mesh.indices.push_back(a + 3);
    }
}

void push_textured_disc(scene::Mesh& mesh, float radius, float y, int segs,
                        float uv_scale, u32 col_center, u32 col_edge) {
    const u32 center = u32(mesh.vertices.size());
    scene::Vertex vc{};
    vc.pos[1] = y;
    vc.normal[1] = 1.0f;
    vc.color = col_center;
    mesh.vertices.push_back(vc);
    for (int i = 0; i <= segs; ++i) {
        const float a = float(i) * kTwoPi / float(segs);
        const float x = std::cos(a) * radius;
        const float z = std::sin(a) * radius;
        scene::Vertex v{};
        v.pos[0] = x, v.pos[1] = y, v.pos[2] = z;
        v.normal[1] = 1.0f;
        v.uv[0] = x * uv_scale, v.uv[1] = z * uv_scale;
        v.color = col_edge;
        mesh.vertices.push_back(v);
    }
    for (int i = 0; i < segs; ++i) {
        mesh.indices.push_back(center);
        mesh.indices.push_back(center + 1 + u32(i + 1));
        mesh.indices.push_back(center + 1 + u32(i));
    }
}

scene::Model build_showroom_floor(xr::LoftTheme theme) {
    scene::Model model;
    model.name = "showroom_stage_floor";
    model.textures.push_back(make_floor_texture(theme));

    scene::Mesh mesh;
    mesh.name = "floor";

    constexpr int kSegs = 48;
    constexpr float kUvScale = 0.5f; // 2m per tile repeat

    // 1. Opaque inner studio floor pad (r = 0..4.4m) with subtle overhead studio pool falloff.
    const u32 p0_start = u32(mesh.indices.size());
    push_textured_disc(mesh, 2.2f, 0.0f, kSegs, kUvScale, rgba8(255, 255, 255), rgba8(236, 238, 244));
    push_textured_ring(mesh, 2.2f, 4.4f, 0.0f, kSegs, kUvScale, rgba8(236, 238, 244), rgba8(204, 208, 218));
    {
        scene::Primitive p{};
        p.first_index = p0_start;
        p.index_count = u32(mesh.indices.size()) - p0_start;
        p.texture = 0;
        p.flags = scene::kDoubleSided;
        mesh.primitives.push_back(p);
    }

    // 2. Smooth radial cyclorama dissolve skirt (r = 4.4..14.0m): tapers vertex RGB + alpha to 0
    //    so the floor melts seamlessly into the room backdrop with zero hard horizon edge.
    const u32 p_fade_start = u32(mesh.indices.size());
    struct FadeStop { float r; u8 rgb; u8 alpha; };
    constexpr FadeStop kFadeStops[] = {
        { 4.4f, 204, 255},
        { 6.0f, 158, 182},
        { 8.0f, 108, 102},
        {10.6f,  58,  34},
        {14.0f,   0,   0},
    };
    for (size_t i = 0; i + 1 < std::size(kFadeStops); ++i) {
        const FadeStop& a = kFadeStops[i];
        const FadeStop& b = kFadeStops[i + 1];
        push_textured_ring(mesh, a.r, b.r, 0.0f, kSegs, kUvScale,
                           rgba8(a.rgb, a.rgb, a.rgb, a.alpha),
                           rgba8(b.rgb, b.rgb, b.rgb, b.alpha));
    }
    {
        scene::Primitive p{};
        p.first_index = p_fade_start;
        p.index_count = u32(mesh.indices.size()) - p_fade_start;
        p.texture = 0;
        p.flags = scene::kAlphaBlend | scene::kNoDepthWrite | scene::kDoubleSided;
        mesh.primitives.push_back(p);
    }

    // 3. Subtle studio light pool + architectural floor markings per LoftTheme at y = 0.0025.
    const u32 p1_start = u32(mesh.indices.size());
    const float my = 0.0025f;
    if (theme == xr::LoftTheme::F1Garage) {
        // Subtle overhead paddock softbox bounce pool under the car
        push_ring(mesh, 0.01f, 3.80f, my, 36, rgba8(168, 192, 232, 24), rgba8(168, 192, 232, 0));
        // Refined pit-box bay guide lines flanking the car + front stop mark + GT Red pit accent.
        const u32 line_w = rgba8(212, 222, 238, 92);
        const u32 line_r = rgba8(220, 30, 45, 144);
        // Left & right longitudinal bay rails
        push_quad(mesh, {-1.58f, my, -3.10f}, {-1.52f, my, -3.10f}, {-1.52f, my, 3.10f}, {-1.58f, my, 3.10f},
                  {0, 1, 0}, 0, 0, 1, 1, line_w);
        push_quad(mesh, {1.52f, my, -3.10f}, {1.58f, my, -3.10f}, {1.58f, my, 3.10f}, {1.52f, my, 3.10f},
                  {0, 1, 0}, 0, 0, 1, 1, line_w);
        // Front pit stop bar
        push_quad(mesh, {-1.58f, my, -3.16f}, {1.58f, my, -3.16f}, {1.58f, my, -3.10f}, {-1.58f, my, -3.10f},
                  {0, 1, 0}, 0, 0, 1, 1, line_w);
        // Subtle GT Red front center pit marker
        push_quad(mesh, {-0.46f, my + 0.0005f, -3.17f}, {0.46f, my + 0.0005f, -3.17f},
                  {0.46f, my + 0.0005f, -3.09f}, {-0.46f, my + 0.0005f, -3.09f},
                  {0, 1, 0}, 0, 0, 1, 1, line_r);
        // Rear bay brackets
        push_quad(mesh, {-1.58f, my, 3.04f}, {-0.88f, my, 3.04f}, {-0.88f, my, 3.10f}, {-1.58f, my, 3.10f},
                  {0, 1, 0}, 0, 0, 1, 1, line_w);
        push_quad(mesh, {0.88f, my, 3.04f}, {1.58f, my, 3.04f}, {1.58f, my, 3.10f}, {0.88f, my, 3.10f},
                  {0, 1, 0}, 0, 0, 1, 1, line_w);
    } else if (theme == xr::LoftTheme::GtShowroom) {
        // Museum spotlight pool + brushed turntable bezel ring + soft ice-blue outer halo.
        push_ring(mesh, 0.01f, 3.40f, my, 36, rgba8(152, 188, 240, 26), rgba8(152, 188, 240, 0));
        push_ring(mesh, 2.94f, 3.00f, my, 48, rgba8(190, 214, 248, 120), rgba8(190, 214, 248, 120));
        push_ring(mesh, 3.00f, 3.55f, my, 48, rgba8(88, 148, 224, 34), rgba8(88, 148, 224, 0));
    } else if (theme == xr::LoftTheme::ModernLoft) {
        // Soft architectural warm spotlight pool on the wood planks.
        push_ring(mesh, 0.01f, 4.00f, my, 36, rgba8(244, 198, 136, 30), rgba8(244, 198, 136, 0));
    } else {
        // DarkCinema: understated overhead stage spotlight pool + hairline ring.
        push_ring(mesh, 0.01f, 3.60f, my, 36, rgba8(155, 175, 210, 24), rgba8(155, 175, 210, 0));
        push_ring(mesh, 3.10f, 3.14f, my, 48, rgba8(195, 210, 232, 48), rgba8(195, 210, 232, 48));
    }

    if (mesh.indices.size() > p1_start) {
        scene::Primitive p{};
        p.first_index = p1_start;
        p.index_count = u32(mesh.indices.size()) - p1_start;
        p.texture = -1;
        p.flags = scene::kUnlit | scene::kAlphaBlend | scene::kNoDepthWrite | scene::kDoubleSided;
        mesh.primitives.push_back(p);
    }

    model.meshes.push_back(std::move(mesh));
    model.compute_bounds();
    return model;
}

render::DrawOptions make_stage_draw_options(xr::LoftTheme theme) {
    const xr::LoftLighting l = xr::loft_room_lighting(theme);
    render::DrawOptions opt{};
    race::use_gt4_light_model(opt);

    std::memcpy(opt.clear, l.clear, sizeof(opt.clear));
    // Sculpted automotive front-left 3/4 overhead studio softbox key light so camera-facing
    // bodywork (including dark carbon/black hoods) catches clean form instead of sinking to black.
    opt.light_dir = render::normalize({-0.34f, 0.84f, -0.42f});
    opt.ambient = std::max(l.ambient, 0.42f);
    opt.gt3_lighting = true;
    opt.sort_blended = true;

    // Balanced studio key + ambient lift per theme (preserves white highlights while lifting dark paint).
    const float amb_lift = (theme == xr::LoftTheme::DarkCinema) ? 1.85f : 1.32f;
    const float dif_lift = (theme == xr::LoftTheme::DarkCinema) ? 1.65f : 1.15f;
    for (int c = 0; c < 3; ++c) {
        opt.light_ambient[c] = std::min(0.68f, l.light_ambient[c] * amb_lift + 0.10f);
        opt.light_diffuse[c] = std::min(1.22f, l.light_diffuse[c] * dif_lift + 0.08f);
        opt.light_specular[c] = std::min(1.20f, l.light_specular[c] * 1.35f + 0.22f);
    }

    // Full 3-fill automotive studio rig:
    //  0: High rear-right rim light (separates dark roofs, spoilers & fenders from dark backdrop)
    //  1: Front-left camera-side soft fill (opens dark intakes, wheels & carbon hood creases)
    //  2: Front-right wrap bounce (smooth 360 deg modeling during turntable/orbit)
    opt.fill_count = 3;
    const Vec3 d0 = render::normalize({ 0.68f, 0.60f,  0.42f});
    const Vec3 d1 = render::normalize({-0.80f, 0.34f, -0.49f});
    const Vec3 d2 = render::normalize({ 0.78f, 0.32f, -0.54f});
    opt.fill_dir[0][0] = d0.x, opt.fill_dir[0][1] = d0.y, opt.fill_dir[0][2] = d0.z;
    opt.fill_dir[1][0] = d1.x, opt.fill_dir[1][1] = d1.y, opt.fill_dir[1][2] = d1.z;
    opt.fill_dir[2][0] = d2.x, opt.fill_dir[2][1] = d2.y, opt.fill_dir[2][2] = d2.z;

    if (theme == xr::LoftTheme::ModernLoft) {
        // Warm golden rim + cool twilight side fill
        opt.fill_diffuse[0][0] = 0.44f, opt.fill_diffuse[0][1] = 0.38f, opt.fill_diffuse[0][2] = 0.30f;
        opt.fill_specular[0][0] = 0.48f, opt.fill_specular[0][1] = 0.40f, opt.fill_specular[0][2] = 0.30f;
        opt.fill_diffuse[1][0] = 0.28f, opt.fill_diffuse[1][1] = 0.30f, opt.fill_diffuse[1][2] = 0.36f;
        opt.fill_specular[1][0] = 0.24f, opt.fill_specular[1][1] = 0.26f, opt.fill_specular[1][2] = 0.32f;
        opt.fill_diffuse[2][0] = 0.30f, opt.fill_diffuse[2][1] = 0.25f, opt.fill_diffuse[2][2] = 0.19f;
        opt.fill_specular[2][0] = 0.24f, opt.fill_specular[2][1] = 0.20f, opt.fill_specular[2][2] = 0.16f;
    } else if (theme == xr::LoftTheme::DarkCinema) {
        // High-contrast crisp silver rim + gentle front modeling
        opt.fill_diffuse[0][0] = 0.42f, opt.fill_diffuse[0][1] = 0.46f, opt.fill_diffuse[0][2] = 0.56f;
        opt.fill_specular[0][0] = 0.52f, opt.fill_specular[0][1] = 0.56f, opt.fill_specular[0][2] = 0.66f;
        opt.fill_diffuse[1][0] = 0.24f, opt.fill_diffuse[1][1] = 0.26f, opt.fill_diffuse[1][2] = 0.32f;
        opt.fill_specular[1][0] = 0.26f, opt.fill_specular[1][1] = 0.28f, opt.fill_specular[1][2] = 0.34f;
        opt.fill_diffuse[2][0] = 0.18f, opt.fill_diffuse[2][1] = 0.20f, opt.fill_diffuse[2][2] = 0.24f;
        opt.fill_specular[2][0] = 0.18f, opt.fill_specular[2][1] = 0.20f, opt.fill_specular[2][2] = 0.26f;
    } else {
        // F1Garage & GtShowroom: crisp 5600K studio softbox rim + clean cool/neutral fills
        const float blue_bias = (theme == xr::LoftTheme::GtShowroom) ? 1.08f : 1.0f;
        opt.fill_diffuse[0][0] = 0.42f, opt.fill_diffuse[0][1] = 0.46f, opt.fill_diffuse[0][2] = 0.54f * blue_bias;
        opt.fill_specular[0][0] = 0.52f, opt.fill_specular[0][1] = 0.56f, opt.fill_specular[0][2] = 0.66f * blue_bias;
        opt.fill_diffuse[1][0] = 0.30f, opt.fill_diffuse[1][1] = 0.33f, opt.fill_diffuse[1][2] = 0.38f * blue_bias;
        opt.fill_specular[1][0] = 0.28f, opt.fill_specular[1][1] = 0.32f, opt.fill_specular[1][2] = 0.38f * blue_bias;
        opt.fill_diffuse[2][0] = 0.24f, opt.fill_diffuse[2][1] = 0.26f, opt.fill_diffuse[2][2] = 0.31f;
        opt.fill_specular[2][0] = 0.24f, opt.fill_specular[2][1] = 0.26f, opt.fill_specular[2][2] = 0.32f;
    }

    // Studio cyclorama clearcoat reflections so dark/carbon paint reflects crisp studio light bands.
    opt.reflection_strength = (theme == xr::LoftTheme::DarkCinema) ? 0.56f : 0.68f;
    opt.reflection_fresnel = 0.62f;
    switch (theme) {
    case xr::LoftTheme::F1Garage:
        opt.env_sky[0] = 0.78f, opt.env_sky[1] = 0.84f, opt.env_sky[2] = 0.94f;
        opt.env_horizon[0] = 0.38f, opt.env_horizon[1] = 0.42f, opt.env_horizon[2] = 0.50f;
        opt.env_ground[0] = 0.08f, opt.env_ground[1] = 0.09f, opt.env_ground[2] = 0.12f;
        break;
    case xr::LoftTheme::GtShowroom:
        opt.env_sky[0] = 0.72f, opt.env_sky[1] = 0.82f, opt.env_sky[2] = 0.96f;
        opt.env_horizon[0] = 0.36f, opt.env_horizon[1] = 0.42f, opt.env_horizon[2] = 0.54f;
        opt.env_ground[0] = 0.07f, opt.env_ground[1] = 0.09f, opt.env_ground[2] = 0.13f;
        break;
    case xr::LoftTheme::ModernLoft:
        opt.env_sky[0] = 0.86f, opt.env_sky[1] = 0.76f, opt.env_sky[2] = 0.62f;
        opt.env_horizon[0] = 0.44f, opt.env_horizon[1] = 0.38f, opt.env_horizon[2] = 0.32f;
        opt.env_ground[0] = 0.12f, opt.env_ground[1] = 0.10f, opt.env_ground[2] = 0.08f;
        break;
    case xr::LoftTheme::DarkCinema:
        opt.env_sky[0] = 0.58f, opt.env_sky[1] = 0.62f, opt.env_sky[2] = 0.72f;
        opt.env_horizon[0] = 0.26f, opt.env_horizon[1] = 0.28f, opt.env_horizon[2] = 0.36f;
        opt.env_ground[0] = 0.04f, opt.env_ground[1] = 0.04f, opt.env_ground[2] = 0.06f;
        break;
    }

    // Disable outdoor aerial-perspective fog in the indoor studio (radial floor skirt handles
    // seamless dissolve into opt.clear without model.frag's Rayleigh sky-haze brightening).
    opt.fog = false;

    return opt;
}

} // namespace

ShowroomStage::~ShowroomStage() { release(); }

void ShowroomStage::set_theme(xr::LoftTheme theme) {
    if (theme_ == theme) return;
    theme_ = theme;
    shadow_dirty_ = true;
}

void ShowroomStage::set_framing(float ndc_offset_x, float ndc_offset_y, float zoom_scale) {
    target_offset_x_ = std::clamp(ndc_offset_x, -0.6f, 0.6f);
    target_offset_y_ = std::clamp(ndc_offset_y, -0.5f, 0.5f);
    target_framing_zoom_ = std::clamp(zoom_scale, 0.65f, 1.5f);
}

void ShowroomStage::snap_framing(float ndc_offset_x, float ndc_offset_y, float zoom_scale) {
    set_framing(ndc_offset_x, ndc_offset_y, zoom_scale);
    offset_x_ = target_offset_x_;
    offset_y_ = target_offset_y_;
    framing_zoom_ = target_framing_zoom_;
}

void ShowroomStage::reset_camera() {
    yaw_ = target_yaw_ = kDefaultYaw;
    pitch_ = target_pitch_ = kDefaultPitch;
    zoom_ = target_zoom_ = 1.0f;
    idle_time_ = 0.0f;
    dragging_ = false;
}

void ShowroomStage::release() {
    // If a background make_unuploaded worker is currently running, reap it cleanly so zero CPU
    // showroom mesh buffers leak into RaceScreen on Quest 3 unified memory.
    if (loading_.valid()) {
        try {
            (void)loading_.get();
        } catch (...) {
        }
    }
    building_.reset();
    car_.reset();
    floor_model_.reset();
    view_.reset();
    floor_built_ = false;
    displayed_key_.clear();
    loading_key_.clear();
    building_key_.clear();
    pending_.reset();
    failed_current_ = false;
    dragging_ = false;
    shadow_dirty_ = true;
    released_ = true;
}

void ShowroomStage::request_car(App& app, const std::string& car_label, int paint_index) {
    paint_index = std::max(0, paint_index);
    const std::string key = make_car_key(car_label, paint_index);

    if (!released_ && key == wanted_key_) {
        if (car_ && displayed_key_ == key) return;
        if (loading_.valid() && loading_key_ == key) return;
        if (building_ && building_key_ == key) return;
        if (failed_current_) return;
    }

    released_ = false;
    wanted_car_ = car_label;
    wanted_paint_ = paint_index;
    wanted_key_ = key;
    failed_current_ = false;

    if (car_label.empty() || !app.gpu() || !app.db() || !app.vfs()) return;

    // Never block on an in-flight std::async future while browsing; queue latest request instead.
    if (loading_.valid()) {
        pending_ = PendingRequest{car_label, paint_index};
        return;
    }

    building_.reset();
    building_key_.clear();
    pending_.reset();
    start_async_load(app, car_label, paint_index);
}

const std::string* ShowroomStage::lookup_car_model(db::SpecDb& db, u32 mods_gen, const std::string& car_label) {
    if (models_db_ != &db || models_gen_ != mods_gen) {
        models_.clear();
        models_db_ = &db;
        models_gen_ = mods_gen;
        for (const db::CarEntry& e : db.cars()) models_[e.label] = e.model;
    }
    const auto it = models_.find(car_label);
    return it != models_.end() ? &it->second : nullptr;
}

void ShowroomStage::start_async_load(App& app, const std::string& car_label, int paint_index) {
    db::SpecDb* db = app.db();
    gt3r::Vfs* vfs = app.vfs();
    render::GpuContext* gpu = app.gpu();
    if (!db || !vfs || !gpu || car_label.empty()) {
        failed_current_ = true;
        return;
    }

    const std::string key = make_car_key(car_label, paint_index);
    loading_key_ = key;

    try {
        const std::string* model_name = lookup_car_model(*db, app.mods_generation(), car_label);
        if (!model_name || model_name->empty()) {
            LOG_WARN("ShowroomStage: car '%s' not found in SpecDb", car_label.c_str());
            failed_current_ = true;
            return;
        }

        // Prefer high-detail showroom model (car/menu/), falling back to race model (car/lod/).
        std::optional<Bytes> file;
        std::optional<Bytes> pat;
        bool from_menu = true;
        for (const char* folder : {"car/menu/", "car/lod/"}) {
            const std::string path = std::string(folder) + *model_name;
            std::optional<Bytes> candidate = vfs->read(path);
            if (candidate && (car::CarFile::is_car(*candidate) || race::CarVisual::is_gt3_car(*candidate))) {
                file = std::move(candidate);
                pat = vfs->read(path + ".pat");
                from_menu = (std::strcmp(folder, "car/menu/") == 0);
                break;
            }
        }
        if (!file) {
            LOG_WARN("ShowroomStage: no car model found for '%s' (%s)", car_label.c_str(), model_name->c_str());
            failed_current_ = true;
            return;
        }

        loading_spec_ = race::read_car_spec(*db, car_label);
        const std::vector<u32> paints = race::car_paints(*db, car_label);
        const u32 pick = u32(std::max(paint_index, 0));

        race::CarVisual::Options opt{};
        opt.reflection_by_draw = true;
        opt.paint = paints.empty() ? pick : paints[pick % paints.size()];

        if (car::CarFile::is_car(*file)) {
            std::optional<race::ModCarBody> mod = race::mod_car_body(*db, car_label, from_menu, 0, int(pick));
            if (!mod && from_menu) mod = race::mod_car_body(*db, car_label, false, 0, int(pick));
            if (mod) opt.mod_body = std::make_shared<const race::ModCarBody>(std::move(*mod));
        }

        const race::CarSpec spec_copy = loading_spec_;
        loading_ = std::async(std::launch::async,
                              [gpu, f = std::move(*file), p = pat ? std::move(*pat) : Bytes{}, spec_copy, opt, car_label]() mutable {
                                  return race::CarVisual::make_unuploaded(*gpu, f, p, spec_copy, opt, car_label);
                              });
    } catch (const std::exception& e) {
        LOG_WARN("ShowroomStage: load setup failed for '%s': %s", car_label.c_str(), e.what());
        failed_current_ = true;
    }
}

void ShowroomStage::poll_async_load(App& app) {
    if (loading_.valid() && loading_.wait_for(std::chrono::seconds(0)) == std::future_status::ready) {
        try {
            std::unique_ptr<race::CarVisual> ready_car = loading_.get();
            if (loading_key_ == wanted_key_ && !pending_.has_value()) {
                building_ = std::move(ready_car);
                building_key_ = loading_key_;
                building_spec_ = loading_spec_;
            }
        } catch (const std::exception& e) {
            LOG_WARN("ShowroomStage: async build failed for '%s': %s", loading_key_.c_str(), e.what());
            if (loading_key_ == wanted_key_) failed_current_ = true;
        }
        loading_key_.clear();
    }

    // If the user switched cars while the worker was busy, kick off the latest pending request now.
    if (!loading_.valid() && pending_.has_value()) {
        const PendingRequest next = std::move(*pending_);
        pending_.reset();
        const std::string key = make_car_key(next.car_label, next.paint_index);
        if (key == wanted_key_ && displayed_key_ != key) {
            start_async_load(app, next.car_label, next.paint_index);
        }
    }

    // Incremental GPU upload on main thread within a strict 3 ms budget per frame.
    if (building_) {
        if (building_key_ != wanted_key_) {
            building_.reset();
            building_key_.clear();
            return;
        }
        const Uint64 t0 = SDL_GetTicksNS();
        bool more = true;
        while (more && (SDL_GetTicksNS() - t0) < kUploadBudgetNs) {
            more = building_->upload_one();
        }
        if (!more) {
            car_ = std::move(building_);
            car_spec_ = building_spec_;
            displayed_key_ = std::move(building_key_);
            building_key_.clear();
            shadow_dirty_ = true;
            compute_car_bounds();
        }
    }
}

void ShowroomStage::compute_car_bounds() {
    if (!car_) return;
    const Vec3 bmin = car_->bounds_min();
    const Vec3 bmax = car_->bounds_max();
    const float ride = 0.5f * (car_spec_.ride_height[0] + car_spec_.ride_height[1]);

    const float dx = std::max(1.2f, bmax.x - bmin.x);
    const float dy = std::max(0.7f, bmax.y - bmin.y);
    const float dz = std::max(2.6f, bmax.z - bmin.z);

    // Effective hero radius weighted toward length/width so F1 and GT cars frame consistently.
    bound_radius_ = std::clamp(0.5f * std::sqrt(dx * dx + dy * dy + dz * dz), 1.65f, 3.35f);
    target_y_ = std::clamp(ride + 0.5f * (bmin.y + bmax.y), 0.34f, 0.95f);

    // Distance for ~38 deg vertical FOV so the car fills ~54-60% of the right-hand stage cleanly.
    constexpr float kFovY = 0.64f; // ~36.7 deg telephoto showroom lens (flattering proportions)
    base_distance_ = (bound_radius_ / std::sin(kFovY * 0.5f)) * 0.94f;
}

void ShowroomStage::ensure_floor(render::GpuContext& gpu) {
    if (floor_built_ && floor_theme_ == theme_ && floor_model_ && floor_model_->valid()) return;
    const scene::Model cpu = build_showroom_floor(theme_);
    auto gm = std::make_unique<render::GpuModel>(gpu, cpu, false, false);
    if (gm->valid()) {
        floor_model_ = std::move(gm);
        floor_theme_ = theme_;
        floor_built_ = true;
    }
}

bool ShowroomStage::apply_camera_input(App& app, float fdt, const InputOptions& input) {
    bool user_moved = false;

    if (input.allow_stick) {
        const gt3r::PadState& pad = app.menu_pad();
        const float rx = (float(pad.axes[size_t(gt3r::PadAxis::RX)]) - 128.0f) / 127.0f;
        const float ry = (float(pad.axes[size_t(gt3r::PadAxis::RY)]) - 128.0f) / 127.0f;
        constexpr float kDead = 0.18f;
        auto shape = [&](float v) {
            if (std::fabs(v) <= kDead) return 0.0f;
            const float s = (std::fabs(v) - kDead) / (1.0f - kDead);
            return std::copysign(s * s, v);
        };
        const float sx = shape(rx);
        const float sy = shape(ry);
        if (sx != 0.0f || sy != 0.0f) {
            target_yaw_ -= sx * 1.95f * fdt;
            target_pitch_ = std::clamp(target_pitch_ + sy * 1.15f * fdt, kMinPitch, kMaxPitch);
            user_moved = true;
        }
    }

    if (input.allow_drag) {
        using Action = gt3r::PointerInput::Action;
        for (const Action& a : app.pointer()) {
            if (a.kind == Action::Kind::Drag) {
                if (!dragging_ && input.drag_area.contains(a.sx, a.sy)) {
                    dragging_ = true;
                    drag_last_x_ = a.sx;
                    drag_last_y_ = a.sy;
                }
                if (dragging_) {
                    const float dx = a.x - drag_last_x_;
                    const float dy = a.y - drag_last_y_;
                    drag_last_x_ = a.x;
                    drag_last_y_ = a.y;
                    target_yaw_ -= dx * 0.0115f;
                    target_pitch_ = std::clamp(target_pitch_ + dy * 0.0075f, kMinPitch, kMaxPitch);
                    user_moved = true;
                }
            } else if (a.kind == Action::Kind::DragEnd) {
                dragging_ = false;
            } else if (a.kind == Action::Kind::Wheel && input.drag_area.contains(a.x, a.y)) {
                target_zoom_ = std::clamp(target_zoom_ * std::pow(1.09f, a.wheel), kMinZoom, kMaxZoom);
                user_moved = true;
            }
        }
    } else {
        dragging_ = false;
    }

    return user_moved;
}

void ShowroomStage::update(App& app, double dt, const InputOptions& input) {
    const float fdt = float(std::clamp(dt, 0.0, 0.1));

    if (released_ && !wanted_car_.empty() && app.gpu()) {
        released_ = false;
        request_car(app, wanted_car_, wanted_paint_);
    }

    poll_async_load(app);

    if (apply_camera_input(app, fdt, input)) {
        idle_time_ = 0.0f;
    } else {
        idle_time_ += fdt;
        if (turntable_ && !app.scripted() && idle_time_ >= kTurntableResumeSec) {
            target_yaw_ += kTurntableSpeed * fdt;
        }
    }

    // Keep yaw bounded cleanly without snapping across interpolation.
    if (target_yaw_ > kPi && yaw_ > kPi) {
        target_yaw_ -= kTwoPi;
        yaw_ -= kTwoPi;
    } else if (target_yaw_ < -kPi && yaw_ < -kPi) {
        target_yaw_ += kTwoPi;
        yaw_ += kTwoPi;
    }

    // Dry exponential smoothing (ui-ux-guard: crisp, zero rubbery overshoot).
    const float cam_a = damp_alpha(12.0f, fdt);
    yaw_ += (target_yaw_ - yaw_) * cam_a;
    pitch_ += (target_pitch_ - pitch_) * cam_a;
    zoom_ += (target_zoom_ - zoom_) * cam_a;

    const float frame_a = damp_alpha(10.0f, fdt);
    offset_x_ += (target_offset_x_ - offset_x_) * frame_a;
    offset_y_ += (target_offset_y_ - offset_y_) * frame_a;
    framing_zoom_ += (target_framing_zoom_ - framing_zoom_) * frame_a;
}

void ShowroomStage::render(App& app, gt3r::Ui& ui, const SDL_FRect& rect) {
    if (rect.w <= 1.0f || rect.h <= 1.0f) return;

    render::GpuContext* gpu = app.gpu();
    if (!gpu) {
        // Software / headless fallback: clean dark studio gradient matching theme tint.
        const xr::LoftLighting l = xr::loft_room_lighting(theme_);
        const gt3r::Color top_bg{clamp_u8(l.clear[0] * 255.0f), clamp_u8(l.clear[1] * 255.0f),
                                 clamp_u8(l.clear[2] * 255.0f), 255};
        ui.fill_grad_v(rect.x, rect.y, rect.w, rect.h, top_bg, ui_v4::kCanvas);
        return;
    }

    if (!view_) view_ = std::make_unique<render::View3D>(*gpu);
    ensure_floor(*gpu);

    const render::DrawOptions opt = make_stage_draw_options(theme_);

    // Update car shadow shear/alpha whenever theme or displayed car changes.
    if (car_ && shadow_dirty_) {
        race::CarVisual::Shadow sh{};
        sh.on = true;
        sh.alpha = (theme_ == xr::LoftTheme::DarkCinema) ? 0.64f : 0.54f;
        sh.light_factor = 0.85f;
        sh.lift = 0.006f; // slightly above floor markings (0.0025) to prevent z-fighting
        const float ly = std::max(opt.light_dir.y, 0.40f);
        sh.shear = {-opt.light_dir.x / ly, 0.0f, -opt.light_dir.z / ly};
        car_->set_shadow(sh);
        shadow_dirty_ = false;
    }

    // Build orbit camera looking at car geometric center, shifted cleanly on screen via off-axis frustum.
    const float dist = base_distance_ / std::max(0.5f, zoom_ * framing_zoom_);
    const float cp = std::cos(pitch_);
    const float sp = std::sin(pitch_);
    const Vec3 target{0.0f, target_y_, 0.0f};
    // Car front is -Z, car left is -X; positive yaw places camera in front-left 3/4 view.
    const Vec3 eye{-std::sin(yaw_) * cp * dist, target.y + sp * dist, -std::cos(yaw_) * cp * dist};
    const Mat4 view = render::look_at(eye, target, {0.0f, 1.0f, 0.0f});

    constexpr float kFovY = 0.64f; // ~36.7 deg vertical FOV
    const float aspect = rect.w / std::max(rect.h, 1.0f);
    const float half_y = std::tan(kFovY * 0.5f);
    const float half_x = half_y * aspect;
    const float tan_left = -half_x * (1.0f + offset_x_);
    const float tan_right = half_x * (1.0f - offset_x_);
    const float tan_down = -half_y * (1.0f + offset_y_);
    const float tan_up = half_y * (1.0f - offset_y_);
    const Mat4 proj = render::frustum(tan_left, tan_right, tan_down, tan_up, 0.12f, 45.0f);

    std::vector<render::DrawItem> items;
    items.reserve(24);

    if (floor_model_ && floor_model_->valid()) {
        render::DrawItem floor_item{};
        floor_item.model = floor_model_.get();
        floor_item.transform = Mat4::identity();
        floor_item.in_order = true;
        items.push_back(floor_item);
    }

    if (car_) {
        const race::CarState state = showroom_rest_state(car_spec_);
        car_->add_shadow_items(items, state);
        car_->add_items(items, state, eye, 1.0f / 60.0f, nullptr, true, nullptr, false);
    }

    view_->draw(ui.renderer(), rect, view, proj, eye, items, opt);
}

} // namespace gt4r
