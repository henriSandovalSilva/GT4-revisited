#include "gt4r/race/default_cockpit.h"

#include "base/log.h"
#include "formats/model/gltf.h"
#include "gt4r/formats/db/specdb.h"
#include "vfs/vfs.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>
#include <cstring>
#include <exception>
#include <string>

namespace gt4r::race {

namespace {

namespace render = gt3r::render;
namespace scene = gt3r::scene;
using render::Mat4;
using render::Vec3;

constexpr float kPi = 3.14159265f;
constexpr float kDeg = kPi / 180.0f;

// Local anchor offset for the cockpit shell so its DrawItem translation never coincides with
// `head.eye` (RaceWorld::render_eyes treats items translated exactly to head.eye as sky domes).
constexpr Vec3 kShellAnchor{0.0f, -0.25f, -0.45f};

// Steering wheel hub rest position in driver-eye space (+X right, +Y up, -Z forward).
Vec3 wheel_hub_pos(CockpitCategory cat) {
    switch (cat) {
    case CockpitCategory::OpenWheel: return {0.0f, -0.245f, -0.430f};
    case CockpitCategory::GtRace: return {0.0f, -0.250f, -0.440f};
    case CockpitCategory::StreetLHD:
    case CockpitCategory::StreetRHD:
    default: return {0.0f, -0.255f, -0.445f};
    }
}

// Column tilt angle in radians (negative rotate_x tilts the top of the wheel away toward -Z,
// facing slightly upward toward the driver's eyes).
float wheel_tilt_rad(CockpitCategory cat) {
    switch (cat) {
    case CockpitCategory::OpenWheel: return -17.0f * kDeg;
    case CockpitCategory::GtRace: return -19.0f * kDeg;
    default: return -21.0f * kDeg;
    }
}

constexpr u32 rgba(u8 r, u8 g, u8 b, u8 a = 255) {
    return u32(r) | (u32(g) << 8) | (u32(b) << 16) | (u32(a) << 24);
}

std::string to_lower_str(std::string_view sv) {
    std::string out;
    out.reserve(sv.size());
    for (char c : sv) out.push_back(char(std::tolower(static_cast<unsigned char>(c))));
    return out;
}

bool contains_any(std::string_view text, std::initializer_list<const char*> needles) {
    for (const char* n : needles)
        if (text.find(n) != std::string_view::npos) return true;
    return false;
}

bool is_rhd_maker_name(std::string_view maker_lower) {
    return contains_any(maker_lower, {
        "toyota", "nissan", "honda", "mazda", "subaru", "mitsubishi", "suzuki", "daihatsu",
        "isuzu", "tommykaira", "tommy kaira", "dome", "mine", "nismo", "spoon", "amuse",
        "opera", "asl", "autobacs", "blitz", "hks", "mugen", "trial", "tvr", "lotus",
        "aston martin", "jaguar", "bentley", "ginetta", "jensen", "land rover", "lister",
        "marcos", "mg", "mini", "triumph", "vauxhall", "holden", "fpv", "tickford",
        "ac cars", "caterham", "hommell", "mitsuoka"
    });
}

// ---- Procedural mesh builder (guaranteed CCW outward winding) ----

enum class MatKind : size_t {
    Matte = 0,
    Metal = 1,
    Accent = 2,
    Emissive = 3,
    Count = 4,
};

struct CockpitBuilder {
    Vec3 origin_shift{0, 0, 0}; // subtracted from every emitted vertex position
    std::array<std::vector<scene::Vertex>, size_t(MatKind::Count)> verts;
    std::array<std::vector<u32>, size_t(MatKind::Count)> indices;

    u32 push_vert(MatKind mk, const Vec3& p, const Vec3& n, u32 col) {
        auto& v = verts[size_t(mk)];
        scene::Vertex sv;
        sv.pos[0] = p.x - origin_shift.x;
        sv.pos[1] = p.y - origin_shift.y;
        sv.pos[2] = p.z - origin_shift.z;
        const Vec3 nn = render::normalize(n);
        sv.normal[0] = nn.x;
        sv.normal[1] = nn.y;
        sv.normal[2] = nn.z;
        sv.uv[0] = 0.5f;
        sv.uv[1] = 0.5f;
        sv.color = col;
        v.push_back(sv);
        return u32(v.size() - 1);
    }

    // Emits a triangle guaranteed to wind CCW with respect to `outward_hint`.
    void add_tri(MatKind mk, const Vec3& a, const Vec3& b, const Vec3& c, const Vec3& outward_hint, u32 col) {
        const Vec3 cross_n = render::cross(b - a, c - a);
        const float len = render::length(cross_n);
        if (len < 1e-8f) return;
        const bool flip = render::dot(cross_n, outward_hint) < 0.0f;
        const Vec3 n = flip ? (cross_n * (-1.0f / len)) : (cross_n * (1.0f / len));
        const u32 ia = push_vert(mk, a, n, col);
        const u32 ib = push_vert(mk, flip ? c : b, n, col);
        const u32 ic = push_vert(mk, flip ? b : c, n, col);
        auto& idx = indices[size_t(mk)];
        idx.push_back(ia);
        idx.push_back(ib);
        idx.push_back(ic);
    }

    void add_quad(MatKind mk, const Vec3& a, const Vec3& b, const Vec3& c, const Vec3& d, const Vec3& outward_hint, u32 col) {
        add_tri(mk, a, b, c, outward_hint, col);
        add_tri(mk, a, c, d, outward_hint, col);
    }

    // Axis-aligned box from `lo` to `hi` (handles swapped min/max safely, e.g. when mirrored for RHD).
    void add_box(MatKind mk, Vec3 lo, Vec3 hi, u32 col) {
        if (lo.x > hi.x) std::swap(lo.x, hi.x);
        if (lo.y > hi.y) std::swap(lo.y, hi.y);
        if (lo.z > hi.z) std::swap(lo.z, hi.z);
        const Vec3 p000{lo.x, lo.y, lo.z}, p100{hi.x, lo.y, lo.z};
        const Vec3 p010{lo.x, hi.y, lo.z}, p110{hi.x, hi.y, lo.z};
        const Vec3 p001{lo.x, lo.y, hi.z}, p101{hi.x, lo.y, hi.z};
        const Vec3 p011{lo.x, hi.y, hi.z}, p111{hi.x, hi.y, hi.z};
        add_quad(mk, p001, p101, p111, p011, {0, 0, 1}, col);   // +Z (toward driver)
        add_quad(mk, p100, p000, p010, p110, {0, 0, -1}, col);  // -Z (away)
        add_quad(mk, p011, p111, p110, p010, {0, 1, 0}, col);   // +Y (top)
        add_quad(mk, p000, p100, p101, p001, {0, -1, 0}, col);  // -Y (bottom)
        add_quad(mk, p101, p100, p110, p111, {1, 0, 0}, col);   // +X (right)
        add_quad(mk, p000, p001, p011, p010, {-1, 0, 0}, col);  // -X (left)
    }

    // Smooth cylinder / frustum between `a` (radius `ra`) and `b` (radius `rb`).
    void add_tube(MatKind mk, const Vec3& a, const Vec3& b, float ra, float rb, int segs, u32 col, bool caps = true) {
        const Vec3 d = b - a;
        const float len = render::length(d);
        if (len < 1e-5f || segs < 3) return;
        const Vec3 axis = d * (1.0f / len);
        const Vec3 ref = std::fabs(axis.y) < 0.9f ? Vec3{0, 1, 0} : Vec3{1, 0, 0};
        const Vec3 u = render::normalize(render::cross(ref, axis));
        const Vec3 v = render::cross(axis, u);

        auto& verts_vec = verts[size_t(mk)];
        auto& idx = indices[size_t(mk)];
        const u32 base = u32(verts_vec.size());

        for (int i = 0; i <= segs; ++i) {
            const float ang = (2.0f * kPi * float(i)) / float(segs);
            const float ca = std::cos(ang), sa = std::sin(ang);
            const Vec3 radial = u * ca + v * sa;
            push_vert(mk, a + radial * ra, radial, col);
            push_vert(mk, b + radial * rb, radial, col);
        }
        // Check winding on first quad against outward radial normal at angle 0.
        const Vec3 p0 = a + u * ra;
        const Vec3 p1 = b + u * rb;
        const float ang1 = (2.0f * kPi) / float(segs);
        const Vec3 p2 = a + (u * std::cos(ang1) + v * std::sin(ang1)) * ra;
        const bool flip = render::dot(render::cross(p1 - p0, p2 - p0), u) < 0.0f;

        for (int i = 0; i < segs; ++i) {
            const u32 a0 = base + u32(2 * i);
            const u32 b0 = a0 + 1;
            const u32 a1 = a0 + 2;
            const u32 b1 = a0 + 3;
            if (!flip) {
                idx.push_back(a0); idx.push_back(b0); idx.push_back(a1);
                idx.push_back(a1); idx.push_back(b0); idx.push_back(b1);
            } else {
                idx.push_back(a0); idx.push_back(a1); idx.push_back(b0);
                idx.push_back(a1); idx.push_back(b1); idx.push_back(b0);
            }
        }
        if (caps) {
            for (int i = 0; i < segs; ++i) {
                const float t0 = (2.0f * kPi * float(i)) / float(segs);
                const float t1 = (2.0f * kPi * float(i + 1)) / float(segs);
                const Vec3 r0 = u * std::cos(t0) + v * std::sin(t0);
                const Vec3 r1 = u * std::cos(t1) + v * std::sin(t1);
                if (ra > 1e-5f) add_tri(mk, a, a + r0 * ra, a + r1 * ra, -axis, col);
                if (rb > 1e-5f) add_tri(mk, b, b + r0 * rb, b + r1 * rb, axis, col);
            }
        }
    }

    // Flat circular ring/disc facing +Z (in local frame) — used for gauges, bezels, and horn pad.
    void add_ring_xy(MatKind mk, const Vec3& center, float r_in, float r_out, int segs, u32 col,
                     float start_ang = 0.0f, float end_ang = 2.0f * kPi) {
        const Vec3 fwd{0, 0, 1};
        for (int i = 0; i < segs; ++i) {
            const float a0 = start_ang + (end_ang - start_ang) * (float(i) / float(segs));
            const float a1 = start_ang + (end_ang - start_ang) * (float(i + 1) / float(segs));
            const Vec3 d0{std::cos(a0), std::sin(a0), 0.0f};
            const Vec3 d1{std::cos(a1), std::sin(a1), 0.0f};
            if (r_in <= 1e-5f) {
                add_tri(mk, center, center + d0 * r_out, center + d1 * r_out, fwd, col);
            } else {
                add_quad(mk, center + d0 * r_in, center + d0 * r_out, center + d1 * r_out, center + d1 * r_in, fwd, col);
            }
        }
    }

    // Smooth steering wheel rim (torus in XY plane around origin), optionally flat-bottomed (`flat_bottom_y`),
    // with a contrasting 12-o'clock top stripe (`stripe_col`) of half-angle `stripe_half_rad`.
    void add_steering_rim(float major_r, float minor_r, int major_segs, int minor_segs,
                          u32 rim_col, u32 stripe_col, float stripe_half_rad,
                          float flat_bottom_y = -1.0f) {
        auto center_at = [&](float theta) -> Vec3 {
            // theta = 0 at 12 o'clock (+Y), clockwise toward +X.
            float x = std::sin(theta) * major_r;
            float y = std::cos(theta) * major_r;
            if (flat_bottom_y > -0.9f && y < flat_bottom_y) y = flat_bottom_y;
            return {x, y, 0.0f};
        };

        for (int i = 0; i < major_segs; ++i) {
            const float t0 = (2.0f * kPi * float(i)) / float(major_segs);
            const float t1 = (2.0f * kPi * float(i + 1)) / float(major_segs);
            const float tm = 0.5f * (t0 + t1);
            // Distance from 12 o'clock (theta = 0 or 2*pi).
            float dist_top = tm;
            if (dist_top > kPi) dist_top = 2.0f * kPi - dist_top;
            const bool is_stripe = dist_top <= stripe_half_rad;
            const MatKind mk = is_stripe ? MatKind::Accent : MatKind::Matte;
            const u32 col = is_stripe ? stripe_col : rim_col;

            const Vec3 c0 = center_at(t0);
            const Vec3 c1 = center_at(t1);
            const Vec3 rad0 = render::normalize(c0);
            const Vec3 rad1 = render::normalize(c1);
            const Vec3 z_ax{0, 0, 1};

            for (int j = 0; j < minor_segs; ++j) {
                const float p0 = (2.0f * kPi * float(j)) / float(minor_segs);
                const float p1 = (2.0f * kPi * float(j + 1)) / float(minor_segs);
                const Vec3 n00 = rad0 * std::cos(p0) + z_ax * std::sin(p0);
                const Vec3 n01 = rad0 * std::cos(p1) + z_ax * std::sin(p1);
                const Vec3 n10 = rad1 * std::cos(p0) + z_ax * std::sin(p0);
                const Vec3 n11 = rad1 * std::cos(p1) + z_ax * std::sin(p1);
                const Vec3 q00 = c0 + n00 * minor_r;
                const Vec3 q01 = c0 + n01 * minor_r;
                const Vec3 q10 = c1 + n10 * minor_r;
                const Vec3 q11 = c1 + n11 * minor_r;
                const Vec3 hint = render::normalize(n00 + n01 + n10 + n11);
                add_quad(mk, q00, q10, q11, q01, hint, col);
            }
        }
    }

    scene::Model finish(const std::string& name) const {
        scene::Model model;
        model.name = name;

        // 1x1 white texture so View3D keeps mat_emission.w = 1.0 (untextured Material uses 128/255).
        scene::Texture white;
        white.name = "cockpit_white";
        white.width = 1;
        white.height = 1;
        white.no_mips = true;
        white.rgba = {0xFFFFFFFFu};
        model.textures.push_back(std::move(white));

        scene::Mesh mesh;
        mesh.name = name;
        mesh.lod = 0;

        auto make_material = [](MatKind mk, u32& flags) -> scene::Material {
            scene::Material m;
            flags = 0;
            switch (mk) {
            case MatKind::Matte:
                m.valid = true;
                m.ambient[0] = 0.80f; m.ambient[1] = 0.80f; m.ambient[2] = 0.82f;
                m.diffuse[0] = 0.58f; m.diffuse[1] = 0.58f; m.diffuse[2] = 0.60f;
                m.specular[0] = 0.06f; m.specular[1] = 0.06f; m.specular[2] = 0.07f;
                m.emission[0] = 0.08f; m.emission[1] = 0.08f; m.emission[2] = 0.09f;
                m.shininess = 12.0f;
                break;
            case MatKind::Metal:
                m.valid = true;
                m.ambient[0] = 0.72f; m.ambient[1] = 0.74f; m.ambient[2] = 0.78f;
                m.diffuse[0] = 0.65f; m.diffuse[1] = 0.67f; m.diffuse[2] = 0.72f;
                m.specular[0] = 0.42f; m.specular[1] = 0.44f; m.specular[2] = 0.48f;
                m.emission[0] = 0.06f; m.emission[1] = 0.06f; m.emission[2] = 0.07f;
                m.shininess = 40.0f;
                break;
            case MatKind::Accent:
                m.valid = true;
                m.ambient[0] = 0.82f; m.ambient[1] = 0.82f; m.ambient[2] = 0.82f;
                m.diffuse[0] = 0.58f; m.diffuse[1] = 0.58f; m.diffuse[2] = 0.58f;
                m.specular[0] = 0.14f; m.specular[1] = 0.14f; m.specular[2] = 0.14f;
                m.emission[0] = 0.16f; m.emission[1] = 0.14f; m.emission[2] = 0.12f;
                m.shininess = 18.0f;
                break;
            case MatKind::Emissive:
                flags = scene::kUnlit;
                m.valid = false;
                break;
            default:
                break;
            }
            return m;
        };

        for (size_t k = 0; k < size_t(MatKind::Count); ++k) {
            if (indices[k].empty()) continue;
            const u32 v_base = u32(mesh.vertices.size());
            const u32 i_base = u32(mesh.indices.size());
            mesh.vertices.insert(mesh.vertices.end(), verts[k].begin(), verts[k].end());
            for (u32 idx : indices[k]) mesh.indices.push_back(v_base + idx);

            scene::Primitive prim;
            prim.first_index = i_base;
            prim.index_count = u32(indices[k].size());
            prim.texture = 0;
            prim.material = make_material(MatKind(k), prim.flags);
            mesh.primitives.push_back(prim);
        }

        if (!mesh.primitives.empty()) model.meshes.push_back(std::move(mesh));
        model.compute_bounds();
        return model;
    }
};

// ---- Palette constants ----
constexpr u32 kDashTop      = rgba(46, 49, 56);
constexpr u32 kDashMid      = rgba(56, 60, 68);
constexpr u32 kDashLower    = rgba(40, 43, 49);
constexpr u32 kConsoleBody  = rgba(50, 54, 61);
constexpr u32 kDoorSill     = rgba(52, 56, 63);
constexpr u32 kPillarTrim   = rgba(66, 70, 78);
constexpr u32 kCarbonDark   = rgba(42, 46, 52);
constexpr u32 kCarbonEdge   = rgba(64, 70, 79);
constexpr u32 kLeatherRim   = rgba(46, 49, 55);
constexpr u32 kAlcantaraRim = rgba(42, 44, 50);
constexpr u32 kMetalLight   = rgba(162, 168, 178);
constexpr u32 kMetalSatin   = rgba(116, 122, 132);
constexpr u32 kRollCage     = rgba(102, 108, 118);
constexpr u32 kStripeRed    = rgba(220, 48, 46);
constexpr u32 kStripeYellow = rgba(238, 194, 42);
constexpr u32 kButtonBlue   = rgba(52, 140, 224);
constexpr u32 kGaugeFace    = rgba(18, 22, 28);
constexpr u32 kGaugeRing    = rgba(196, 206, 218);
constexpr u32 kGaugeRedline = rgba(224, 62, 52);
constexpr u32 kGaugeNeedle  = rgba(238, 92, 56);
constexpr u32 kLcdBg        = rgba(16, 24, 28);
constexpr u32 kLcdTeal      = rgba(76, 218, 182);
constexpr u32 kLcdAmber     = rgba(238, 174, 58);
constexpr u32 kLedGreen     = rgba(74, 216, 98);
constexpr u32 kLedAmber     = rgba(240, 184, 46);
constexpr u32 kLedRed       = rgba(234, 54, 48);

// ---- 1 & 2. StreetLHD & StreetRHD ----
// `side = +1.0f` for LHD (console on +X right, door on -X left).
// `side = -1.0f` for RHD (console on -X left, door on +X right).
scene::Model build_street_shell(float side) {
    CockpitBuilder b;
    b.origin_shift = kShellAnchor;

    const auto sx = [&](float x) { return x * side; };

    // Upper dashboard main deck (low enough to keep the road 100% clear: y <= -0.19).
    b.add_box(MatKind::Matte, {sx(-0.46f), -0.26f, -0.86f}, {sx(1.06f), -0.195f, -0.57f}, kDashTop);
    // Soft angled front cowl lip toward the driver.
    b.add_box(MatKind::Matte, {sx(-0.44f), -0.34f, -0.62f}, {sx(1.04f), -0.255f, -0.55f}, kDashMid);
    // Subtle satin trim accent strip across the passenger dash.
    b.add_box(MatKind::Metal, {sx(0.24f), -0.265f, -0.56f}, {sx(0.98f), -0.248f, -0.542f}, kMetalSatin);
    // Lower knee bolster / under-dash cavity.
    b.add_box(MatKind::Matte, {sx(-0.44f), -0.48f, -0.78f}, {sx(1.00f), -0.34f, -0.60f}, kDashLower);

    // Sculpted instrument binnacle hood (viseira) centred at x = 0, top at y = -0.148m (-13 deg below eye).
    b.add_box(MatKind::Matte, {-0.175f, -0.165f, -0.74f}, {0.175f, -0.148f, -0.54f}, kDashTop); // hood roof
    b.add_box(MatKind::Matte, {-0.185f, -0.245f, -0.74f}, {-0.162f, -0.148f, -0.55f}, kDashTop); // left cheek
    b.add_box(MatKind::Matte, {0.162f, -0.245f, -0.74f}, {0.185f, -0.148f, -0.55f}, kDashTop);   // right cheek
    b.add_box(MatKind::Emissive, {-0.160f, -0.245f, -0.655f}, {0.160f, -0.166f, -0.642f}, kGaugeFace); // cluster backing

    // Twin analog gauges (tachometer + speedometer) with brushed metal bezels and glowing dial arcs.
    for (int g = 0; g < 2; ++g) {
        const float gx = (g == 0) ? -0.068f : 0.068f;
        const Vec3 gc{gx, -0.205f, -0.640f};
        b.add_ring_xy(MatKind::Metal, gc, 0.036f, 0.042f, 20, kMetalLight);
        b.add_ring_xy(MatKind::Emissive, {gx, -0.205f, -0.638f}, 0.029f, 0.034f, 18, kGaugeRing, -0.25f * kPi, 1.25f * kPi);
        b.add_ring_xy(MatKind::Emissive, {gx, -0.205f, -0.637f}, 0.029f, 0.034f, 6, kGaugeRedline, -0.25f * kPi, 0.15f * kPi);
        // Needle pointing to ~11 o'clock / ~1 o'clock for immediate visual life.
        const float na = (g == 0) ? 1.85f : 2.35f;
        const Vec3 dir{std::cos(na), std::sin(na), 0.0f};
        const Vec3 perp{-dir.y, dir.x, 0.0f};
        const Vec3 nc{gx, -0.205f, -0.636f};
        b.add_quad(MatKind::Emissive, nc - perp * 0.0025f, nc + perp * 0.0025f,
                   nc + dir * 0.027f + perp * 0.001f, nc + dir * 0.027f - perp * 0.001f, {0, 0, 1}, kGaugeNeedle);
        b.add_ring_xy(MatKind::Metal, {gx, -0.205f, -0.635f}, 0.0f, 0.006f, 10, kMetalSatin);
    }
    // Small central odometer / gear indicator bar between dials.
    b.add_box(MatKind::Emissive, {-0.016f, -0.228f, -0.640f}, {0.016f, -0.214f, -0.636f}, kLcdAmber);

    // Steering column shroud emerging along the tilted column axis into the wheel hub.
    const Vec3 hub = wheel_hub_pos(side > 0 ? CockpitCategory::StreetLHD : CockpitCategory::StreetRHD);
    const float tilt = wheel_tilt_rad(CockpitCategory::StreetLHD);
    const Vec3 col_dir{0.0f, std::sin(tilt), -std::cos(tilt)}; // forward & down into dash
    b.add_tube(MatKind::Matte, hub + col_dir * 0.035f, hub + col_dir * 0.22f, 0.044f, 0.056f, 12, kDashLower);
    // Indicator & wiper stalks.
    const Vec3 stalk_base = hub + col_dir * 0.085f;
    b.add_tube(MatKind::Matte, stalk_base + Vec3{-0.035f, 0.008f, 0}, stalk_base + Vec3{-0.125f, 0.025f, 0.01f}, 0.006f, 0.008f, 8, kDashMid);
    b.add_tube(MatKind::Matte, stalk_base + Vec3{0.035f, 0.008f, 0}, stalk_base + Vec3{0.125f, 0.025f, 0.01f}, 0.006f, 0.008f, 8, kDashMid);

    // Center console stack + gear tunnel (on +X for LHD, -X for RHD).
    b.add_box(MatKind::Matte, {sx(0.24f), -0.48f, -0.62f}, {sx(0.50f), -0.21f, -0.49f}, kConsoleBody);
    b.add_box(MatKind::Emissive, {sx(0.28f), -0.31f, -0.492f}, {sx(0.46f), -0.245f, -0.486f}, kLcdBg);
    b.add_box(MatKind::Emissive, {sx(0.295f), -0.288f, -0.486f}, {sx(0.445f), -0.278f, -0.483f}, kLcdAmber);
    // Lower transmission tunnel running back beside the driver's hip.
    b.add_box(MatKind::Matte, {sx(0.24f), -0.58f, -0.56f}, {sx(0.50f), -0.44f, 0.05f}, kConsoleBody);
    // Shifter boot + brushed metal shift knob.
    const Vec3 shift_base{sx(0.36f), -0.44f, -0.36f};
    b.add_tube(MatKind::Matte, shift_base, shift_base + Vec3{0.0f, 0.075f, 0.01f}, 0.042f, 0.014f, 10, kDashLower);
    b.add_tube(MatKind::Metal, shift_base + Vec3{0.0f, 0.070f, 0.01f}, shift_base + Vec3{0.0f, 0.125f, 0.015f}, 0.018f, 0.021f, 12, kMetalLight);

    // Driver-side door sill & slim swept A-pillar (close on -X for LHD, +X for RHD).
    b.add_box(MatKind::Matte, {sx(-0.48f), -0.48f, -0.76f}, {sx(-0.39f), -0.24f, 0.10f}, kDoorSill);
    b.add_tube(MatKind::Matte, {sx(-0.44f), -0.19f, -0.74f}, {sx(-0.40f), 0.27f, -0.30f}, 0.024f, 0.022f, 8, kPillarTrim);
    // Far-side A-pillar framing the passenger corner of the windshield.
    b.add_tube(MatKind::Matte, {sx(1.02f), -0.19f, -0.74f}, {sx(0.96f), 0.27f, -0.30f}, 0.024f, 0.022f, 8, kPillarTrim);
    // Slim roof header rail well above eye level (y = +0.28m) connecting the two A-pillars.
    b.add_box(MatKind::Matte, {sx(-0.42f), 0.265f, -0.34f}, {sx(0.98f), 0.31f, -0.26f}, kDashLower);

    return b.finish(side > 0 ? "default_cockpit_street_lhd" : "default_cockpit_street_rhd");
}

scene::Model build_street_wheel() {
    CockpitBuilder b;
    // Wheel built in its own local frame around pivot (0, 0, 0), facing +Z toward the driver.
    constexpr float kRimR = 0.165f;
    constexpr float kTubeR = 0.0175f;
    b.add_steering_rim(kRimR, kTubeR, 32, 10, kLeatherRim, kStripeRed, 6.5f * kDeg);

    // 3 sculpted brushed-aluminum spokes (9h, 3h, 6h).
    b.add_box(MatKind::Metal, {-kRimR + 0.012f, -0.015f, -0.012f}, {-0.036f, 0.015f, 0.006f}, kMetalLight);
    b.add_box(MatKind::Metal, {0.036f, -0.015f, -0.012f}, {kRimR - 0.012f, 0.015f, 0.006f}, kMetalLight);
    b.add_box(MatKind::Metal, {-0.017f, -kRimR + 0.012f, -0.012f}, {0.017f, -0.034f, 0.006f}, kMetalLight);

    // Center horn pad / boss + metallic emblem ring.
    b.add_tube(MatKind::Matte, {0, 0, -0.038f}, {0, 0, 0.016f}, 0.044f, 0.048f, 16, kDashMid);
    b.add_ring_xy(MatKind::Metal, {0, 0, 0.017f}, 0.018f, 0.023f, 16, kMetalLight);

    return b.finish("default_wheel_street");
}

// ---- 3. GtRace ----
scene::Model build_gt_race_shell() {
    CockpitBuilder b;
    b.origin_shift = kShellAnchor;

    // Compact glare-free carbon race dash.
    b.add_box(MatKind::Matte, {-0.46f, -0.255f, -0.84f}, {0.96f, -0.195f, -0.58f}, kCarbonDark);
    b.add_box(MatKind::Matte, {-0.44f, -0.35f, -0.64f}, {0.94f, -0.255f, -0.56f}, kDashLower);
    b.add_box(MatKind::Matte, {-0.46f, -0.205f, -0.60f}, {0.96f, -0.192f, -0.575f}, kCarbonEdge); // crisp dash lip

    // Floating digital race display (MoTeC-style) right above the steering column, below horizon.
    b.add_box(MatKind::Matte, {-0.115f, -0.215f, -0.605f}, {0.115f, -0.132f, -0.578f}, kCarbonDark);
    b.add_box(MatKind::Emissive, {-0.102f, -0.205f, -0.580f}, {0.102f, -0.150f, -0.575f}, kLcdBg);
    // Digital telemetry bars (RPM graph + gear/speed blocks).
    b.add_box(MatKind::Emissive, {-0.092f, -0.167f, -0.575f}, {0.065f, -0.157f, -0.572f}, kLcdTeal);
    b.add_box(MatKind::Emissive, {-0.092f, -0.196f, -0.575f}, {-0.022f, -0.174f, -0.572f}, kLcdAmber);
    b.add_box(MatKind::Emissive, {0.010f, -0.196f, -0.575f}, {0.092f, -0.174f, -0.572f}, kLcdTeal);
    // Shift-light LED row along the top bezel (green -> amber -> red).
    for (int i = 0; i < 8; ++i) {
        const float lx = -0.084f + float(i) * 0.024f;
        const u32 led_col = i < 4 ? kLedGreen : (i < 6 ? kLedAmber : kLedRed);
        b.add_box(MatKind::Emissive, {lx - 0.007f, -0.145f, -0.577f}, {lx + 0.007f, -0.137f, -0.573f}, led_col);
    }

    // Steering column.
    const Vec3 hub = wheel_hub_pos(CockpitCategory::GtRace);
    const float tilt = wheel_tilt_rad(CockpitCategory::GtRace);
    const Vec3 col_dir{0.0f, std::sin(tilt), -std::cos(tilt)};
    b.add_tube(MatKind::Metal, hub + col_dir * 0.03f, hub + col_dir * 0.22f, 0.026f, 0.032f, 12, kMetalSatin);

    // Center race switch panel (angled carbon console on +X) + sequential shifter.
    b.add_box(MatKind::Matte, {0.23f, -0.48f, -0.60f}, {0.47f, -0.22f, -0.49f}, kCarbonDark);
    for (int r = 0; r < 2; ++r)
        for (int c = 0; c < 4; ++c) {
            const float bx = 0.265f + float(c) * 0.045f;
            const float by = -0.265f - float(r) * 0.055f;
            b.add_box(MatKind::Metal, {bx - 0.009f, by - 0.012f, -0.492f}, {bx + 0.009f, by + 0.012f, -0.480f},
                      (r == 0 && c == 0) ? kStripeRed : kMetalLight);
        }
    // Tall sequential shifter & tunnel.
    b.add_box(MatKind::Matte, {0.23f, -0.58f, -0.54f}, {0.46f, -0.45f, 0.05f}, kDashLower);
    b.add_tube(MatKind::Metal, {0.31f, -0.45f, -0.35f}, {0.31f, -0.24f, -0.33f}, 0.008f, 0.008f, 8, kMetalLight);
    b.add_tube(MatKind::Matte, {0.31f, -0.25f, -0.33f}, {0.31f, -0.19f, -0.325f}, 0.015f, 0.016f, 10, kAlcantaraRim);

    // Discreet tubular roll cage (santantonio): left & right A-pillar bars + high roof crossbar.
    b.add_tube(MatKind::Metal, {-0.44f, -0.34f, -0.72f}, {-0.39f, 0.27f, -0.28f}, 0.019f, 0.019f, 10, kRollCage);
    b.add_tube(MatKind::Metal, {0.92f, -0.34f, -0.72f}, {0.87f, 0.27f, -0.28f}, 0.019f, 0.019f, 10, kRollCage);
    b.add_tube(MatKind::Metal, {-0.39f, 0.27f, -0.28f}, {0.87f, 0.27f, -0.28f}, 0.018f, 0.018f, 10, kRollCage);
    // Low door-bar diagonal on driver's left.
    b.add_tube(MatKind::Metal, {-0.44f, -0.34f, -0.70f}, {-0.44f, -0.42f, 0.05f}, 0.018f, 0.018f, 10, kRollCage);

    return b.finish("default_cockpit_gt_race");
}

scene::Model build_gt_race_wheel() {
    CockpitBuilder b;
    // Flat-bottomed GT racing wheel (D-shape) with yellow 12h stripe, buttons, and shift paddles.
    constexpr float kRimR = 0.155f;
    constexpr float kTubeR = 0.0185f;
    b.add_steering_rim(kRimR, kTubeR, 32, 10, kAlcantaraRim, kStripeYellow, 7.5f * kDeg, -0.128f);

    // Dark anodized 3-spoke center plate.
    b.add_box(MatKind::Metal, {-kRimR + 0.012f, -0.020f, -0.010f}, {kRimR - 0.012f, 0.020f, 0.005f}, kMetalSatin);
    b.add_box(MatKind::Metal, {-0.022f, -0.122f, -0.010f}, {0.022f, -0.020f, 0.005f}, kMetalSatin);
    b.add_tube(MatKind::Matte, {0, 0, -0.042f}, {0, 0, 0.014f}, 0.040f, 0.042f, 14, kCarbonDark);

    // 4 colored motorsport buttons on the spokes.
    b.add_box(MatKind::Accent, {-0.095f, -0.007f, 0.005f}, {-0.081f, 0.007f, 0.014f}, kStripeRed);
    b.add_box(MatKind::Accent, {-0.068f, -0.007f, 0.005f}, {-0.054f, 0.007f, 0.014f}, kStripeYellow);
    b.add_box(MatKind::Accent, {0.054f, -0.007f, 0.005f}, {0.068f, 0.007f, 0.014f}, kButtonBlue);
    b.add_box(MatKind::Accent, {0.081f, -0.007f, 0.005f}, {0.095f, 0.007f, 0.014f}, kStripeRed);

    // Metallic shift paddles behind 9h and 3h spokes.
    b.add_box(MatKind::Metal, {-0.120f, -0.038f, -0.028f}, {-0.065f, 0.036f, -0.022f}, kMetalLight);
    b.add_box(MatKind::Metal, {0.065f, -0.038f, -0.028f}, {0.120f, 0.036f, -0.022f}, kMetalLight);

    return b.finish("default_wheel_gt_race");
}

// ---- 4. OpenWheel (Formula / Single-Seater) ----
scene::Model build_open_wheel_shell() {
    CockpitBuilder b;
    b.origin_shift = kShellAnchor;

    // Sculpted narrow monocoque nose cowl extending forward (-Z) and sloping down gently.
    // Top nose deck: rear at z = -0.58, y = -0.195; tip at z = -1.20, y = -0.29.
    const Vec3 n_rl{-0.27f, -0.205f, -0.58f}, n_rr{0.27f, -0.205f, -0.58f};
    const Vec3 n_ml{-0.22f, -0.235f, -0.88f}, n_mr{0.22f, -0.235f, -0.88f};
    const Vec3 n_fl{-0.14f, -0.285f, -1.22f}, n_fr{0.14f, -0.285f, -1.22f};
    b.add_quad(MatKind::Matte, n_rl, n_rr, n_mr, n_ml, {0, 1, 0}, kCarbonDark);
    b.add_quad(MatKind::Matte, n_ml, n_mr, n_fr, n_fl, {0, 1, 0}, kCarbonDark);
    // Nose side flanks.
    const Vec3 n_rlb{-0.31f, -0.38f, -0.58f}, n_rrb{0.31f, -0.38f, -0.58f};
    const Vec3 n_mlb{-0.25f, -0.38f, -0.88f}, n_mrb{0.25f, -0.38f, -0.88f};
    const Vec3 n_flb{-0.16f, -0.38f, -1.22f}, n_frb{0.16f, -0.38f, -1.22f};
    b.add_quad(MatKind::Matte, n_rlb, n_rl, n_ml, n_mlb, {-1, 0, 0}, kDashLower);
    b.add_quad(MatKind::Matte, n_mlb, n_ml, n_fl, n_flb, {-1, 0, 0}, kDashLower);
    b.add_quad(MatKind::Matte, n_rr, n_rrb, n_mrb, n_mr, {1, 0, 0}, kDashLower);
    b.add_quad(MatKind::Matte, n_mr, n_mrb, n_frb, n_fr, {1, 0, 0}, kDashLower);

    // Symmetric cockpit side coaming walls framing the tub left & right.
    b.add_box(MatKind::Matte, {-0.335f, -0.36f, -0.60f}, {-0.265f, -0.155f, 0.04f}, kCarbonDark);
    b.add_box(MatKind::Matte, {0.265f, -0.36f, -0.60f}, {0.335f, -0.155f, 0.04f}, kCarbonDark);
    // Subtle lighter chamfer lip along the top of the coaming.
    b.add_box(MatKind::Matte, {-0.330f, -0.156f, -0.59f}, {-0.268f, -0.145f, 0.03f}, kCarbonEdge);
    b.add_box(MatKind::Matte, {0.268f, -0.156f, -0.59f}, {0.330f, -0.145f, 0.03f}, kCarbonEdge);

    // Bulkhead dash recess behind steering column.
    b.add_box(MatKind::Matte, {-0.27f, -0.38f, -0.61f}, {0.27f, -0.205f, -0.56f}, kDashLower);
    const Vec3 hub = wheel_hub_pos(CockpitCategory::OpenWheel);
    const float tilt = wheel_tilt_rad(CockpitCategory::OpenWheel);
    const Vec3 col_dir{0.0f, std::sin(tilt), -std::cos(tilt)};
    b.add_tube(MatKind::Metal, hub + col_dir * 0.025f, hub + col_dir * 0.20f, 0.022f, 0.024f, 10, kMetalSatin);

    // Sleek open-wheel Halo: ultra-slim center pylon (18mm wide so stereo eyes see right around it)
    // sweeping cleanly up to a high carbon arch at y = +0.23m (well above eye level).
    const Vec3 pylon_base{0.0f, -0.205f, -0.64f};
    const Vec3 pylon_top{0.0f, 0.225f, -0.48f};
    b.add_tube(MatKind::Matte, pylon_base, pylon_top, 0.010f, 0.011f, 8, kCarbonEdge);
    // Left and right swept halo arms curving back to the rear roll-hoop shoulders.
    const Vec3 halo_l1{-0.18f, 0.235f, -0.38f}, halo_l2{-0.30f, 0.16f, -0.12f}, halo_l3{-0.31f, -0.14f, 0.04f};
    const Vec3 halo_r1{0.18f, 0.235f, -0.38f}, halo_r2{0.30f, 0.16f, -0.12f}, halo_r3{0.31f, -0.14f, 0.04f};
    b.add_tube(MatKind::Matte, pylon_top, halo_l1, 0.014f, 0.015f, 8, kCarbonDark);
    b.add_tube(MatKind::Matte, halo_l1, halo_l2, 0.015f, 0.016f, 8, kCarbonDark);
    b.add_tube(MatKind::Matte, halo_l2, halo_l3, 0.016f, 0.018f, 8, kCarbonDark);
    b.add_tube(MatKind::Matte, pylon_top, halo_r1, 0.014f, 0.015f, 8, kCarbonDark);
    b.add_tube(MatKind::Matte, halo_r1, halo_r2, 0.015f, 0.016f, 8, kCarbonDark);
    b.add_tube(MatKind::Matte, halo_r2, halo_r3, 0.016f, 0.018f, 8, kCarbonDark);

    return b.finish("default_cockpit_open_wheel");
}

scene::Model build_open_wheel_steering() {
    CockpitBuilder b;
    // Rectangular F1 butterfly steering wheel around (0, 0, 0), facing +Z.
    // Central carbon faceplate.
    b.add_box(MatKind::Matte, {-0.105f, -0.068f, -0.014f}, {0.105f, 0.072f, 0.008f}, kCarbonDark);
    // Top brow with red 12h center marker.
    b.add_box(MatKind::Matte, {-0.135f, 0.064f, -0.015f}, {0.135f, 0.084f, 0.012f}, kCarbonEdge);
    b.add_box(MatKind::Accent, {-0.014f, 0.066f, -0.016f}, {0.014f, 0.086f, 0.014f}, kStripeRed);
    // Bottom horizontal bar.
    b.add_box(MatKind::Matte, {-0.132f, -0.082f, -0.015f}, {0.132f, -0.062f, 0.012f}, kCarbonEdge);

    // Contoured alcantara side grips (left & right).
    b.add_tube(MatKind::Matte, {-0.134f, -0.072f, 0.0f}, {-0.134f, 0.074f, 0.0f}, 0.018f, 0.018f, 10, kAlcantaraRim);
    b.add_tube(MatKind::Matte, {0.134f, -0.072f, 0.0f}, {0.134f, 0.074f, 0.0f}, 0.018f, 0.018f, 10, kAlcantaraRim);

    // Integrated F1 digital display & shift-LED strip on the wheel face.
    b.add_box(MatKind::Emissive, {-0.066f, 0.002f, 0.008f}, {0.066f, 0.048f, 0.011f}, kLcdBg);
    b.add_box(MatKind::Emissive, {-0.056f, 0.026f, 0.011f}, {0.056f, 0.036f, 0.013f}, kLcdTeal);
    b.add_box(MatKind::Emissive, {-0.022f, 0.008f, 0.011f}, {0.022f, 0.022f, 0.013f}, kLcdAmber);
    for (int i = 0; i < 6; ++i) {
        const float lx = -0.050f + float(i) * 0.020f;
        const u32 led_col = i < 2 ? kLedGreen : (i < 4 ? kLedAmber : kLedRed);
        b.add_box(MatKind::Emissive, {lx - 0.006f, 0.052f, 0.009f}, {lx + 0.006f, 0.059f, 0.013f}, led_col);
    }

    // Rotary encoders + colored buttons below the screen.
    b.add_tube(MatKind::Accent, {-0.055f, -0.034f, 0.006f}, {-0.055f, -0.034f, 0.017f}, 0.012f, 0.010f, 10, kStripeRed);
    b.add_tube(MatKind::Accent, {0.0f, -0.034f, 0.006f}, {0.0f, -0.034f, 0.017f}, 0.012f, 0.010f, 10, kStripeYellow);
    b.add_tube(MatKind::Accent, {0.055f, -0.034f, 0.006f}, {0.055f, -0.034f, 0.017f}, 0.012f, 0.010f, 10, kButtonBlue);

    // Rear quick-release boss + metallic shift paddles.
    b.add_tube(MatKind::Metal, {0, 0, -0.044f}, {0, 0, -0.012f}, 0.028f, 0.030f, 12, kMetalSatin);
    b.add_box(MatKind::Metal, {-0.112f, -0.022f, -0.030f}, {-0.058f, 0.028f, -0.024f}, kMetalLight);
    b.add_box(MatKind::Metal, {0.058f, -0.022f, -0.030f}, {0.112f, 0.028f, -0.024f}, kMetalLight);

    return b.finish("default_wheel_open_wheel");
}

} // namespace

const char* cockpit_category_key(CockpitCategory category) {
    switch (category) {
    case CockpitCategory::StreetLHD: return "street_lhd";
    case CockpitCategory::StreetRHD: return "street_rhd";
    case CockpitCategory::GtRace: return "gt_race";
    case CockpitCategory::OpenWheel: return "open_wheel";
    }
    return "street_lhd";
}

CockpitCategory classify_cockpit(db::SpecDb* db, std::string_view car_label, std::string_view car_name,
                                 std::optional<float> driver_x) {
    const std::string label = to_lower_str(car_label);
    const std::string name = to_lower_str(car_name);

    // 1. Open-wheel single-seaters (exclude McLaren F1 GTR/road supercars, keep McLaren F1 monopostos like MP4/4).
    const bool is_mclaren_f1_gt = contains_any(label, {"mclaren_f1", "f1_gtr"}) || contains_any(name, {"mclaren f1", "f1 gtr"});
    if (!is_mclaren_f1_gt &&
        (contains_any(label, {"formula", "fgt", "caterham", "auto_union", "open_wheel", "polyphony_001", "polyphony_002", "mp4_", "f2004", "f1_", "f2_"}) ||
         contains_any(name, {"formula", "caterham", "auto union", "indy", "open wheel", "mp4/"}))) {
        return CockpitCategory::OpenWheel;
    }

    // 2. Race / GT / Touring / Rally cars (prefer SpecDb GENERIC_CAR +0x11 category == 1).
    bool is_race = false;
    std::string maker_lower;
    if (db && !car_label.empty()) {
        const db::Labels* labels = db->labels("GENERIC_CAR");
        const db::Table* rows = db->table("GENERIC_CAR");
        if (labels && rows) {
            if (const std::optional<u32> id = labels->id(car_label)) {
                const ByteSpan row = rows->row(*id);
                if (row.size() > 0x11 && (row[0x11] % 100) == 1) is_race = true;
                if (row.size() > 0x0F) {
                    const auto& makers = db->makers();
                    if (const auto it = makers.find(int(row[0x0F])); it != makers.end()) {
                        maker_lower = to_lower_str(it->second);
                    }
                }
            }
        }
    }
    if (!is_race &&
        (contains_any(label, {"_lm_", "_lm", "jgtc", "gt300", "gt500", "dtm", "_rc_", "_rc", "rally", "touring", "lmp", "gt_one", "gtone", "pescarolo", "minolta", "sauber", "787b", "r89c", "r92cp"}) ||
         contains_any(name, {"race car", "racing", " lm ", "lm edition", "touring car", "rally car", "jgtc", "dtm", "gt300", "gt500", "le mans", "super gt"}))) {
        is_race = true;
    }
    if (is_race) return CockpitCategory::GtRace;

    // 3. Street car: LHD vs RHD. Use actual driver figure seat X when present (+X = right = RHD).
    if (driver_x) {
        if (*driver_x > 0.05f) return CockpitCategory::StreetRHD;
        if (*driver_x < -0.05f) return CockpitCategory::StreetLHD;
    }
    if (!maker_lower.empty() && is_rhd_maker_name(maker_lower)) return CockpitCategory::StreetRHD;
    if (is_rhd_maker_name(name) || is_rhd_maker_name(label)) return CockpitCategory::StreetRHD;
    return CockpitCategory::StreetLHD;
}

float cockpit_steer_rad(const CarState& car, CockpitCategory category) {
    const float max_rad = category == CockpitCategory::OpenWheel ? 1.7453293f  // 100 deg each way
                        : category == CockpitCategory::GtRace    ? 2.3561945f  // 135 deg each way
                                                                 : 2.6179939f; // 150 deg each way
    if (car.steer != 0.0f) return std::clamp(car.steer * max_rad, -max_rad, max_rad);
    const float road_steer = 0.5f * (car.wheels[0].steer + car.wheels[1].steer);
    if (road_steer != 0.0f) return std::clamp(road_steer * 4.5f, -max_rad, max_rad);
    return 0.0f;
}

DefaultCockpit::DefaultCockpit(render::GpuContext& ctx, CockpitCategory category, const gt3r::Vfs* vfs)
    : category_(category),
      shell_offset_(render::translate(kShellAnchor)),
      wheel_rest_(render::translate(wheel_hub_pos(category)) * render::rotate_x(wheel_tilt_rad(category))) {
    // Optional .glb override in mods/cockpits/<category>.glb via Vfs.
    if (vfs) {
        const std::string path = std::string("mods/cockpits/") + cockpit_category_key(category) + ".glb";
        if (std::optional<Bytes> file = vfs->read(path)) {
            try {
                gt3r::GlbOptions opt;
                opt.reflections = false;
                opt.separate_steering_wheel = true;
                scene::Model full = gt3r::load_glb(*file, opt, path);

                auto is_wheel_mesh = [](const scene::Mesh& m) {
                    return m.name == "steering_wheel" || m.name == "steering_wheel_env";
                };
                scene::Model wheel_m = scene::extract(full, is_wheel_mesh);
                scene::Model shell_m = scene::extract(full, [&](const scene::Mesh& m) { return !is_wheel_mesh(m); });

                if (!shell_m.meshes.empty()) {
                    // Left-multiply translate(-kShellAnchor) onto each mesh transform so
                    // seat_world * shell_offset_ * mesh.transform' == seat_world * mesh.transform.
                    for (scene::Mesh& mesh : shell_m.meshes) {
                        mesh.transform[12] -= kShellAnchor.x;
                        mesh.transform[13] -= kShellAnchor.y;
                        mesh.transform[14] -= kShellAnchor.z;
                    }
                    shell_m.compute_bounds();
                    shell_ = std::make_unique<render::GpuModel>(ctx, shell_m);
                    if (!wheel_m.meshes.empty()) {
                        wheel_rest_ = Mat4::from(wheel_m.meshes[0].transform);
                        for (scene::Mesh& mesh : wheel_m.meshes) mesh.transform = Mat4::identity().m;
                        wheel_ = std::make_unique<render::GpuModel>(ctx, wheel_m);
                    }
                    LOG_INFO("DefaultCockpit: loaded custom GLB override %s", path.c_str());
                    return;
                }
            } catch (const std::exception& e) {
                LOG_WARN("DefaultCockpit: failed to load %s (%s), falling back to procedural geometry", path.c_str(), e.what());
            }
        }
    }

    // Procedural low-poly geometry fallback.
    scene::Model shell_model;
    scene::Model wheel_model;
    switch (category) {
    case CockpitCategory::StreetLHD:
        shell_model = build_street_shell(+1.0f);
        wheel_model = build_street_wheel();
        break;
    case CockpitCategory::StreetRHD:
        shell_model = build_street_shell(-1.0f);
        wheel_model = build_street_wheel();
        break;
    case CockpitCategory::GtRace:
        shell_model = build_gt_race_shell();
        wheel_model = build_gt_race_wheel();
        break;
    case CockpitCategory::OpenWheel:
        shell_model = build_open_wheel_shell();
        wheel_model = build_open_wheel_steering();
        break;
    }

    shell_ = std::make_unique<render::GpuModel>(ctx, shell_model);
    wheel_ = std::make_unique<render::GpuModel>(ctx, wheel_model);
}

DefaultCockpit::~DefaultCockpit() = default;

void DefaultCockpit::add_items(std::vector<render::DrawItem>& items, const Mat4& seat_world, float steer_rad) const {
    if (shell_ && shell_->valid()) {
        render::DrawItem it{shell_.get(), seat_world * shell_offset_, 0};
        it.far_whole = true;
        it.no_fog = true;
        items.push_back(it);
    }
    if (wheel_ && wheel_->valid()) {
        // Positive `steer_rad` = turning right = clockwise from driver POV looking down -Z -> negative rotate_z.
        render::DrawItem wit{wheel_.get(), seat_world * wheel_rest_ * render::rotate_z(-steer_rad), 0};
        wit.far_whole = true;
        wit.no_fog = true;
        items.push_back(wit);
    }
}

} // namespace gt4r::race
