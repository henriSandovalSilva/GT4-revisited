#include "gt4r/race/car_visual.h"
#include "gt4r/race/car_lods.h"

#include "base/log.h"
#include "formats/course/course_model.h"
#include "formats/model/brake_model.h"
#include "formats/model/gltf.h"
#include "formats/model/rim_light.h"
#include "formats/model/wheel_model.h"
#include "race/wheel_fx.h"
#include "gt4r/race/car_lamps.h"
#include "gt4r/race/car_pose.h"
#include "gt4r/race/driver_figure.h"
#include "gt4r/race/picture_scale.h"
#include "gt4r/race/rim_texture_transfer.h"
#include "gt4r/formats/model/mdls_skin.h"
#include "gt4r/formats/model/car_model.h"
#include "gt4r/formats/model/mdls.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <map>
#include <optional>
#include <set>

namespace gt4r::race {

namespace {

namespace scene = gt3r::scene;
using render::Mat4;

thread_local bool t_unuploaded = false; // make_unuploaded is building

constexpr int kSkip = 99;       // a callback value no switch has a case for: the construct is left out
constexpr int kWheelLevels = 2; // the body's levels whose wheels are items of their own (the far level draws its own)

// Row-vector 4 x 4 matrices (v' = v M), as the decoder places the shapes.
using RowMatrix = std::array<float, 16>;
RowMatrix row_mul(const RowMatrix& a, const RowMatrix& b) {
    RowMatrix r{};
    for (int i = 0; i < 4; ++i)
        for (int j = 0; j < 4; ++j)
            for (int k = 0; k < 4; ++k) r[size_t(i * 4 + j)] += a[size_t(i * 4 + k)] * b[size_t(k * 4 + j)];
    return r;
}
// The inverse of a matrix of turns, scales and a translation (row vectors).
RowMatrix inverse_affine(const RowMatrix& m) {
    const float a = m[0], b = m[1], c = m[2], d = m[4], e = m[5], f = m[6], g = m[8], h = m[9], i = m[10];
    const float det = a * (e * i - f * h) - b * (d * i - f * g) + c * (d * h - e * g);
    RowMatrix r{1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
    if (std::fabs(det) < 1e-12f) return r;
    r[0] = (e * i - f * h) / det, r[1] = (c * h - b * i) / det, r[2] = (b * f - c * e) / det;
    r[4] = (f * g - d * i) / det, r[5] = (a * i - c * g) / det, r[6] = (c * d - a * f) / det;
    r[8] = (d * h - e * g) / det, r[9] = (b * g - a * h) / det, r[10] = (a * e - b * d) / det;
    for (int j = 0; j < 3; ++j) r[size_t(12 + j)] = -(m[12] * r[size_t(j)] + m[13] * r[size_t(4 + j)] + m[14] * r[size_t(8 + j)]);
    return r;
}

render::Vec3 v3(const course::Vec3& v) { return {v.x, v.y, v.z}; }

// The callback values of a car's body for the race view's draws: the wheels' constructs are left
// out (the wheels are items of their own), the spoiler is as built.
mdls::Scene body_scene(bool brake, int lamp_level, int spoiler = 0) {
    mdls::Scene s;
    s.resolve_callbacks = true;
    s.callback_default = 0;
    s.callback_values[0] = brake ? 1 : 0;
    s.callback_values[7] = lamp_level;
    for (u16 id = 11; id <= 18; ++id) s.callback_values[id] = kSkip;
    for (u16 id = 20; id <= 39; ++id) s.callback_values[id] = kSkip;
    s.callback_values[47] = spoiler; // 0 as built, 1 a wing fitted, 2 the spoiler taken off
    s.car_turns = true;              // (the steering wheel, 8, and the lever, 9: parts of their own)
    return s;
}

// What model 0's draw program reaches: every level switch (0x07) with the stack's depth there, in address order, and
// whether it calls callback 46 (0x59 46 or a 0x06 on it: the far level's wheels drawn as shapes of the body).
struct ProgramWalk {
    struct Switch : BodyLods::Switch {
        int depth = 0;
    };
    std::vector<Switch> switches;
    bool wheel_face = false;
};
ProgramWalk walk_program(ByteSpan b) {
    ProgramWalk out;
    const mdls::Header h = mdls::read_header(b);
    if (!h.models || h.model_table + 0x1C > b.size()) return out;
    std::vector<std::pair<size_t, int>> work{{rd32(b, h.model_table + 0x18), 0}};
    std::set<size_t> seen;
    const auto rel = [&](size_t at) { return size_t(s64(at) + s64(s16(rd16(b, at)))); };
    while (!work.empty()) {
        auto [pc, depth] = work.back();
        work.pop_back();
        while (pc && pc < b.size() && seen.insert(pc).second) {
            const u8 op = b[pc];
            const size_t a = pc + 1;
            if (op == 0x00) break;
            if (op == 0x06 || op == 0x4D) {
                if (a + 3 > b.size()) break;
                const u32 n = b[a + 2];
                if (op == 0x06 && rd16(b, a) == 46) out.wheel_face = true;
                for (u32 k = 0; k < n && a + 5 + 2 * k <= b.size(); ++k) work.push_back({rel(a + 3 + 2 * k), depth});
                pc = a + 3 + 2 * size_t(n);
            } else if (op == 0x07) {
                if (a + 17 > b.size()) break;
                ProgramWalk::Switch sw;
                float f[4];
                std::memcpy(f, b.data() + a, 16);
                sw.at = u32(pc), sw.centre[0] = f[0], sw.centre[1] = f[1], sw.centre[2] = f[2], sw.size = f[3], sw.levels = b[a + 16];
                sw.depth = depth;
                out.switches.push_back(sw);
                for (int k = 0; k < sw.levels && a + 19 + 2 * size_t(k) <= b.size(); ++k) work.push_back({rel(a + 17 + 2 * size_t(k)), depth});
                if (sw.levels) break;
                pc = a + 17;
            } else if (op == 0x08) {
                if (a >= b.size()) break;
                pc = size_t(s64(a) + std::int8_t(b[a]));
            } else if (op == 0x09) {
                if (a + 2 > b.size()) break;
                pc = rel(a);
            } else if (op == 0x0A) {
                if (a >= b.size()) break;
                const size_t skip = a + 1 + 12 * size_t(b[a]);
                if (skip + 2 > b.size()) break;
                work.push_back({rel(skip), depth});
                pc = skip + 2;
            } else {
                const int k = mdls::command_operand_bytes(op);
                if (k < 0) break;
                if (op == 0x59 && a < b.size() && b[a] == 46) out.wheel_face = true;
                depth += op == 0x0C ? 1 : op == 0x0D ? -1 : 0;
                pc = a + size_t(k);
            }
        }
    }
    std::sort(out.switches.begin(), out.switches.end(), [](const ProgramWalk::Switch& x, const ProgramWalk::Switch& y) { return x.at < y.at; });
    return out;
}

// The body's level of detail switch (0x07: centre, size, levels): the first one at the program's top level, outside
// every push (on 785 of the 807 race bodies the program's first command after the render states without operands;
// on the other 22, after the four wheels' constructs, which have switches of their own). `at` 0: none.
using LodSwitch = BodyLods::Switch;
LodSwitch lod_switch(ByteSpan body) {
    for (const ProgramWalk::Switch& sw : walk_program(body).switches)
        if (sw.depth == 0) return sw;
    return {};
}

// A car's sets as the shared engine decodes its own cars': the programs' alpha test cuts the wheel
// arches and grilles out, the reflection passes are weighted by the paint's own alpha, the
// pictures are sampled at full size.
gt3r::gtm1::Options car_options() {
    gt3r::gtm1::Options o;
    o.program_alpha_test = true;
    o.weighted_reflection = true;
    o.gs_mip_levels = true;
    // Parts the program draws with culling off are seen from both sides (a fitted wing's stays,
    // callback 47's case 1: each a flat shape, the far one seen from its inner face).
    o.program_cull = true;
    use_node_fog(o);
    return o;
}

// The reflection passes' weights: those the program draws with its constant factors (0x57, marked C1 = -0 by
// mdls::to_gtm1) keep C0 = 1, C1 = 0; the others take the draw's (Options::reflection_by_draw, reflection_c0 / _c1).
void weigh_reflections(scene::Model& m, bool by_draw, float c0, float c1) {
    for (scene::Mesh& mesh : m.meshes)
        for (scene::Primitive& p : mesh.primitives) {
            if (!(p.flags & scene::kEnvironmentMap) || !p.env_rows || p.env_c0[0] != 1 || p.env_c1[0] != 0) continue;
            if (std::signbit(p.env_c1[0])) {
                for (float& c : p.env_c1) c = 0;
            } else if (c0 >= 0) {
                for (int i = 0; i < 3; ++i) p.env_c0[i] = c0, p.env_c1[i] = c1;
            } else if (by_draw) {
                p.env_rows = false;
            }
        }
}

// A set's model at every level of detail it has (at most `levels`) as one model, the meshes
// tagged with their level.
scene::Model build_levels(mdls::Converted& set, int model, int levels, int texture_list, const std::string& name) {
    scene::Model out;
    out.name = name;
    for (int lod = 0; lod < levels; ++lod) {
        gt3r::gtm1::Options o = car_options();
        o.node = model;
        o.run.lod = lod;
        o.run.texture_lod = texture_list;
        scene::Model m = set.build(o, name);
        for (scene::Mesh& mesh : m.meshes) mesh.lod = lod;
        gt3r::course::append_model(out, std::move(m));
    }
    return out;
}

// The tire shape every car shares, made the car's size (in units of the rim's radius): as wide
// as the tire, the inside at 1 and the outside at R / r.
void reshape_tire(scene::Model& tire, float width, float rim_radius, float tire_radius) {
    float r_in = 1e9f, r_out = 0, x_max = 0;
    for (const scene::Mesh& mesh : tire.meshes)
        for (const scene::Vertex& v : mesh.vertices) {
            const float d = std::hypot(v.pos[1], v.pos[2]);
            r_in = std::min(r_in, d), r_out = std::max(r_out, d), x_max = std::max(x_max, std::fabs(v.pos[0]));
        }
    if (r_out <= r_in || x_max <= 0 || rim_radius <= 0) return;
    const float kx = (width / rim_radius) / x_max, kr = ((tire_radius - rim_radius) / rim_radius) / (r_out - r_in);
    for (scene::Mesh& mesh : tire.meshes)
        for (scene::Vertex& v : mesh.vertices) {
            const float d = std::hypot(v.pos[1], v.pos[2]);
            const float to = 1 + (d - r_in) * kr;
            v.pos[0] *= kx;
            if (d > 1e-6f) v.pos[1] *= to / d, v.pos[2] *= to / d;
        }
}

// A model put together from several decodes of a set (its levels of detail, its lit and unlit lamps) holds the set's
// pictures once for each: the pictures its shapes use, each kept once.
void share_textures(scene::Model& m) {
    const auto same = [](const scene::Texture& a, const scene::Texture& b) {
        return a.width == b.width && a.height == b.height && a.clamp_u == b.clamp_u && a.clamp_v == b.clamp_v && a.no_mips == b.no_mips && a.nearest == b.nearest &&
               a.livery_cover == b.livery_cover && a.rgba == b.rgba && a.ktx2 == b.ktx2;
    };
    std::vector<int> to(m.textures.size(), -1);
    std::vector<scene::Texture> kept;
    for (scene::Mesh& mesh : m.meshes)
        for (scene::Primitive& p : mesh.primitives) {
            if (p.texture < 0 || size_t(p.texture) >= to.size()) continue;
            int& at = to[size_t(p.texture)];
            if (at < 0) {
                scene::Texture& t = m.textures[size_t(p.texture)];
                const auto it = std::find_if(kept.begin(), kept.end(), [&](const scene::Texture& k) { return same(k, t); });
                at = int(it - kept.begin());
                if (it == kept.end()) kept.push_back(std::move(t));
            }
            p.texture = at;
        }
    m.textures = std::move(kept);
}

// Mirrors a model front to back (a wheel whose right side is the left's mirror image).
void mirror_z(scene::Model& m) {
    for (scene::Mesh& mesh : m.meshes) {
        for (scene::Vertex& v : mesh.vertices) v.pos[2] = -v.pos[2], v.normal[2] = -v.normal[2];
        for (size_t i = 0; i + 2 < mesh.indices.size(); i += 3) std::swap(mesh.indices[i + 1], mesh.indices[i + 2]);
    }
}

// Whether the wheel set's symbols name model `model` a mirror image ("SYM").
bool is_mirror_model(ByteSpan set, u32 model) {
    if (set.size() < 0x60) return false;
    const u32 n = rd16(set, 0x2A), table = rd32(set, 0x58);
    for (u32 i = 0; i < n && table + 8 * size_t(i) + 8 <= set.size(); ++i) {
        const u32 name = rd32(set, table + 8 * size_t(i)), value = rd32(set, table + 8 * size_t(i) + 4);
        if (value == model && name + 4 <= set.size() && std::memcmp(set.data() + name, "SYM", 4) == 0) return true;
    }
    return false;
}

// A model set with one more texture set in each of its lists, `tex1` (a Tex1 set of another file):
// the new set's number is the set's count of sets before. Its lists and the set go after the block.
Bytes with_texture_set(ByteSpan set, ByteSpan tex1, int& index) {
    const mdls::Header h = mdls::read_header(set);
    index = int(h.texture_sets);
    const u32 tex_size = tex1.size() >= 0x10 ? std::min<u32>(rd32(tex1, 0x0C), u32(tex1.size())) : 0;
    Bytes out(set.begin(), set.begin() + std::min<size_t>(h.size ? h.size : set.size(), set.size()));
    auto align = [&] { out.resize((out.size() + 15) & ~size_t(15), 0); };
    auto put32 = [&](size_t at, u32 v) { std::memcpy(out.data() + at, &v, 4); };
    align();
    const u32 tex_at = u32(out.size());
    out.insert(out.end(), tex1.begin(), tex1.begin() + tex_size);
    for (u32 l = 0; l < h.texture_lists; ++l) {
        align();
        const u32 list = u32(out.size());
        const u32 old_list = rd32(set, h.texture_table + 4 * l);
        for (u32 k = 0; k < h.texture_sets; ++k) {
            const u32 v = old_list + 4 * k + 4 <= set.size() ? rd32(set, old_list + 4 * k) : 0;
            out.resize(out.size() + 4), put32(out.size() - 4, v);
        }
        out.resize(out.size() + 4), put32(out.size() - 4, tex_at);
        put32(h.texture_table + 4 * l, list);
    }
    align();
    const u16 sets = u16(h.texture_sets + 1);
    std::memcpy(out.data() + 0x1C, &sets, 2);
    put32(0x10, u32(out.size()));
    return out;
}

Mat4 basis(const render::Vec3& right, const render::Vec3& up, const render::Vec3& back, const render::Vec3& origin) {
    Mat4 m;
    m.m = {right.x, right.y, right.z, 0, up.x, up.y, up.z, 0, back.x, back.y, back.z, 0, origin.x, origin.y, origin.z, 1};
    return m;
}

} // namespace

namespace {

// A point of the body's frame where gt3r::fit_body puts the body's (the lamps, the camera places).
render::Vec3 fit_point(const gt3r::BodyFit& f, render::Vec3 p) {
    if (f.from_wheelbase <= 0 || f.to_wheelbase <= 0 || f.from_width <= 0 || f.from_height <= 0) return p;
    const float hw0 = f.from_wheelbase * 0.0005f, hw1 = f.to_wheelbase * 0.0005f;
    const float oh0 = f.from_length - f.from_wheelbase, oh1 = f.to_length - f.to_wheelbase;
    const float kz = hw1 / hw0, ko = oh0 > 1 && oh1 > 1 ? oh1 / oh0 : kz;
    const float a = std::fabs(p.z);
    p.z = a <= hw0 ? p.z * kz : std::copysign(hw1 + (a - hw0) * ko, p.z);
    p.x *= f.to_width / f.from_width, p.y *= f.to_height / f.from_height;
    return p;
}

// Derives roof and front-bumper camera mounts from a custom .glb body's real AABB so 2D views
// stay clear of the roof, rollcage, airbox and front bumper instead of using the donor's mounts.
void fit_own_mounts(std::vector<CameraMount>& mounts, const render::Vec3& bmin, const render::Vec3& bmax,
                    const CarVisual::ModCockpit& cockpit) {
    if (!(bmin.y < bmax.y) || !(bmin.z < bmax.z)) return;
    const size_t need = size_t(std::max(DriveCamera::kRoof, DriveCamera::kBumper)) + 1;
    if (mounts.size() < need) mounts.resize(need);
    const float len = bmax.z - bmin.z;
    const float height = bmax.y - bmin.y;

    CameraMount& roof = mounts[size_t(DriveCamera::kRoof)];
    const bool had_roof = roof.flags != 0;
    const float roof_z = (cockpit.seat && cockpit.seat_in_body_frame)
                             ? std::clamp((*cockpit.seat)[2], bmin.z + 0.30f * len, bmax.z - 0.25f * len)
                             : bmin.z + 0.45f * len;
    roof.pos = {0.0f, bmax.y + 0.14f, roof_z};
    roof.pitch = had_roof ? std::clamp(roof.pitch, 0.0f, 6.0f) : 2.0f;
    roof.yaw = 0.0f, roof.roll = 0.0f;
    roof.flags |= 7u;

    CameraMount& bumper = mounts[size_t(DriveCamera::kBumper)];
    bumper.pos = {0.0f, bmin.y + std::min(std::max(0.35f * height, 0.20f), height), bmin.z - 0.15f};
    bumper.pitch = 0.0f, bumper.yaw = 0.0f, bumper.roll = 0.0f;
    bumper.flags = (bumper.flags ? bumper.flags : 1u) | 4u;
}

// A mod's body of its own in place of the model's (a glTF: origin on the ground, the car facing +z, metres; the loader turns
// it to this frame), moved down to the body frame's height (the ride height above the road: car_pose.cpp body_matrix), drawn
// at the nearest level for every distance. Its reflection passes weighed as the model's own paint's are: the course's
// factors, as GT4 draws a car (weigh_reflections).
scene::Model own_body(const ModCarBody& b, const CarSpec& spec, const std::string& name) {
    gt3r::GlbOptions go;
    go.paint = b.paint;
    go.separate_steering_wheel = true;
    go.separate_interior = true;
    go.separate_lods = true;
    scene::Model m = gt3r::load_glb(*b.glb, go, name + "/own");
    const float down = 0.5f * (spec.ride_height[0] + spec.ride_height[1]) + b.lower;
    for (scene::Mesh& mesh : m.meshes) {
        const bool is_wheel = mesh.name == "steering_wheel" || mesh.name == "steering_wheel_env";
        if (is_wheel) {
            // Preserve the steering wheel's local pivot at (0, 0, 0) for rotate_z; shift its rest pose instead.
            mesh.transform[13] -= down;
        } else {
            for (scene::Vertex& v : mesh.vertices) v.pos[1] -= down;
        }
        for (scene::Primitive& p : mesh.primitives)
            if (p.flags & scene::kEnvironmentMap) {
                p.env_rows = true;
                for (int i = 0; i < 3; ++i) p.env_c0[i] = 1, p.env_c1[i] = 0;
            }
    }
    m.compute_bounds();
    return m;
}

// Flags a GT4 MDLS car body's tinted windows as scene::kGlass (for VR [vr] car_windows = clear).
// gt3r::mark_car_glass looks for mesh.name == "body" (GT3's convention), while GT4's gtm1::build
// names body meshes "node0" per LOD. Save/restore mesh names so every LOD is processed cleanly,
// and fall back to untextured dark grey alpha-blended glass only if no textured glass was found.
void mark_gt4_car_glass(scene::Model& m) {
    std::vector<std::string> names;
    names.reserve(m.meshes.size());
    for (scene::Mesh& mesh : m.meshes) {
        names.push_back(mesh.name);
        mesh.name = "body";
    }
    gt3r::mark_car_glass(m);
    constexpr u32 kSkip = scene::kAdditive | scene::kEnvironmentMap | scene::kMultiplyDest | scene::kAlphaOnly | scene::kDepthOnly;
    constexpr u32 kOver = scene::kEnvironmentMap | scene::kAlphaOnly | scene::kDepthOnly;
    for (scene::Mesh& mesh : m.meshes) {
        bool has_glass = false;
        for (const scene::Primitive& p : mesh.primitives)
            if (p.flags & scene::kGlass) {
                has_glass = true;
                break;
            }
        if (has_glass || mesh.vertices.empty()) continue;
        float lo = INFINITY, hi = -INFINITY;
        for (const scene::Vertex& v : mesh.vertices) lo = std::min(lo, v.pos[1]), hi = std::max(hi, v.pos[1]);
        const float low = lo + 0.45f * (hi - lo);
        std::vector<std::array<float, 3>> corners;
        for (scene::Primitive& p : mesh.primitives) {
            if (!(p.flags & scene::kAlphaBlend) || (p.flags & kSkip) || p.texture >= 0 || !p.index_count) continue;
            if (size_t(p.first_index) + p.index_count > mesh.indices.size()) continue;
            float bottom = INFINITY;
            double r = 0, g = 0, b = 0;
            size_t n = 0;
            for (u32 i = p.first_index; i < p.first_index + p.index_count; ++i) {
                const u32 idx = mesh.indices[i];
                if (idx >= mesh.vertices.size()) {
                    n = 0;
                    break;
                }
                const scene::Vertex& v = mesh.vertices[idx];
                bottom = std::min(bottom, v.pos[1]);
                r += v.color & 255u, g += (v.color >> 8) & 255u, b += (v.color >> 16) & 255u;
                ++n;
            }
            if (!n || !(bottom > low)) continue;
            r /= double(n), g /= double(n), b /= double(n);
            const double brightest = std::max({r, g, b});
            const double chroma = brightest - std::min({r, g, b});
            if (brightest > 100.0 || chroma > 40.0) continue;
            p.flags |= scene::kGlass;
            for (u32 i = p.first_index; i < p.first_index + p.index_count; ++i) {
                const float* pos = mesh.vertices[mesh.indices[i]].pos;
                corners.push_back({pos[0], pos[1], pos[2]});
            }
        }
        if (corners.empty()) continue;
        std::sort(corners.begin(), corners.end());
        for (scene::Primitive& p : mesh.primitives) {
            if (!(p.flags & kOver) || (p.flags & scene::kGlass) || !p.index_count) continue;
            if (size_t(p.first_index) + p.index_count > mesh.indices.size()) continue;
            bool all = true;
            for (u32 i = p.first_index; i < p.first_index + p.index_count; ++i) {
                const u32 idx = mesh.indices[i];
                if (idx >= mesh.vertices.size()) {
                    all = false;
                    break;
                }
                const float* pos = mesh.vertices[idx].pos;
                if (!std::binary_search(corners.begin(), corners.end(), std::array<float, 3>{pos[0], pos[1], pos[2]})) {
                    all = false;
                    break;
                }
            }
            if (all) p.flags |= scene::kGlass;
        }
    }
    for (size_t i = 0; i < m.meshes.size() && i < names.size(); ++i) m.meshes[i].name = std::move(names[i]);
}

} // namespace

// A menus' rim's image lit from one side past this (its brightness's first harmonic round the axle over its mean,
// rim_light_one_sidedness): the light painted in, which would turn with the wheel. The engine's measure puts Gran Turismo 3's
// painted stock rims at about 0.04 and the wheel shop's at about 0.015; an image under 0.02 is taken as evenly lit.
constexpr double kOneSidedRim = 0.02;

CarVisual::CarVisual(render::GpuContext& ctx, ByteSpan file, ByteSpan pat, const CarSpec& spec, const Options& opt, const std::string& name)
    : spec_(spec), ctx_(&ctx) {
    if (!car::CarFile::is_car(file) && is_gt3_car(file)) {
        build_gt3(file, opt, name); // (Prologue's cars)
        return;
    }
    reflection_by_draw_ = opt.reflection_by_draw, reflection_c0_ = opt.reflection_c0, reflection_c1_ = opt.reflection_c1;
    lamp_level_ = opt.lamp_level;
    const car::CarFile c = car::CarFile::parse(file);
    if (c.body_paint && c.body_paint < file.size()) pat = file.subspan(c.body_paint);
    Bytes painted;
    ByteSpan body = file.subspan(c.body);
    if (car::paint_count(pat)) {
        painted = car::apply_paint(body, pat, std::min(opt.paint, car::paint_count(pat) - 1));
        body = painted;
    }
    const u32 body_models = mdls::read_header(body).models;
    gt3r::gtm1::SharedBuilds shared; // the small texture sets and cut-outs the car's sets have in common

    if (const LodSwitch sw = lod_switch(body); sw.at) lod_centre_ = {sw.centre[0], sw.centre[1], sw.centre[2]}, lod_size_ = sw.size, lod_levels_ = sw.levels;
    far_wheel_face_ = walk_program(body).wheel_face;
    // A fitted wing (wing/lod/<label>): the stock spoiler's case 1 of callback 47; the wing set's
    // model 0 is drawn before the body at the parts block's place (+0xD0), scaled by half its width
    // (+0xDC) (0x4533A8).
    const int spoiler = opt.wing.empty() ? 0 : 1;
    if (!opt.wing.empty() && c.info && c.info + 0x58 <= file.size()) {
        const u32 parts = rd32(file, c.info + 0x50);
        if (parts && parts + 0xE0 <= file.size()) {
            float f[4];
            std::memcpy(f, file.data() + parts + 0xD0, 16);
            wing_place_ = {f[0], f[1], f[2]}, wing_scale_ = f[3] * 0.5f;
            mdls::Scene ws;
            ws.resolve_callbacks = true;
            mdls::Converted wing(opt.wing, ws, &shared);
            scene::Model m = build_levels(wing, 0, 3, 0, name + "/wing");
            for (const scene::Mesh& mesh : m.meshes) wing_lods_ = std::max(wing_lods_, mesh.lod + 1);
            if (!m.meshes.empty()) to_gpu(wing_, std::move(m));
        }
    }
    // The body with its lamps unlit and lit, at its three levels of detail. The far level draws its
    // wheels as shapes of its own with the picture callback 46 binds to slot 2: the wheel set's last
    // texture set (its far level's turning face), given to the body as a set of its own here. A body
    // without callback 46 (22 of the 807: their wheels' constructs come first, each with a switch of its
    // own) draws its wheels by their callbacks at every level, and its far level is built as the others.
    const int kLevels = far_wheel_face_ ? kWheelLevels : std::clamp(lod_levels_, 1, 3);
    Bytes far_body;
    int far_set = -1;
    const ModCarBody* mod = opt.mod_body.get();
    // The wheel set: a fitted aftermarket wheel's, else a mod car's [model] wheel, else the car file's own.
    const auto glb_rim = [&](ByteSpan bytes) -> std::optional<scene::Model> {
        if (bytes.empty() || mdls::is_mdls(bytes)) return std::nullopt;
        try {
            if (!gt3r::is_glb_rim(gt3r::unwrap_rim(bytes))) return std::nullopt;
            auto rim = gt3r::load_wheel_model(bytes, car_options(), "wheel");
            if (rim.meshes.empty()) throw FormatError("GLB rim has no drawable meshes");
            return rim;
        } catch (const std::exception& error) {
            LOG_WARN("Car %s: fitted GLB wheel: %s", name.c_str(), error.what());
            return std::nullopt;
        }
    };
    const ByteSpan eff_wheel = !opt.wheel.empty() ? opt.wheel
                             : (mod && mod->wheel) ? ByteSpan(*mod->wheel) : ByteSpan{};
    const auto fitted_rim = glb_rim(eff_wheel);
    const ByteSpan stock_wheel = c.wheel ? file.subspan(c.wheel) : ByteSpan{};
    const ByteSpan wheel_set = mdls::is_mdls(eff_wheel) ? eff_wheel : stock_wheel;
    if (!fitted_rim && !wheel_set.empty()) {
        const mdls::Header wh = mdls::read_header(wheel_set);
        const u32 list = wh.texture_lists ? rd32(wheel_set, wh.texture_table) : 0;
        const u32 last = wh.texture_sets && list + 4 * wh.texture_sets <= wheel_set.size() ? rd32(wheel_set, list + 4 * (wh.texture_sets - 1)) : 0;
        if (far_wheel_face_ && lod_levels_ >= 3 && last && last + 0x20 <= wheel_set.size()) far_body = with_texture_set(body, wheel_set.subspan(last), far_set);
    }
    // A scripted body (docs/formats/model.md "What a car's script reads"): the brake lamps by script, and on a few cars
    // moving parts, the shapes under a turn by a register (0x48: the 1886 Benz's flywheel and belts) and those blended by
    // a register's weight (0x4C: a pace car's light bar).
    mdls::Script script;
    try {
        script = mdls::Script::parse(body);
    } catch (const std::exception&) {
    }
    // A scripted body's registers for its still draws, the brake off and on (the brake lamps by script: their lenses under
    // 0x54's `gtala`, 1 while `brake` is above 0).
    std::array<std::vector<u32>, 2> still_registers;
    for (int brake = 0; brake < 2; ++brake) {
        const std::pair<std::string, float> hosts[] = {{"brake", brake ? 1.0f : 0.0f}, {"taillamp", brake ? 1.0f : 0.0f}, {"timezone", float(opt.lamp_level)}};
        still_registers[size_t(brake)] = mdls::still_registers(script, hosts);
    }
    mdls::RegisterReads reads;
    try {
        reads = mdls::register_reads(body, 0, true);
    } catch (const std::exception&) {
    }
    // The wheels the body draws: each where its program calls callback 11 + wheel, in the program's matrix there (the
    // three-wheelers leave the front right out; the Daimler draws its front axle as wheel 0, moved to the middle).
    // A body that calls none of them has all four.
    bool any_wheel = false;
    for (u16 w = 0; w < 4; ++w) any_wheel |= reads.callbacks.count(u16(11 + w)) != 0;
    for (u16 w = 0; w < 4 && any_wheel; ++w) {
        const auto it = reads.callbacks.find(u16(11 + w));
        wheel_drawn_[w] = it != reads.callbacks.end();
        if (wheel_drawn_[w]) wheel_program_[w] = Mat4::from(it->second); // (row vectors: the same order as Mat4's columns)
    }
    // (Without a script only the car's own values move parts: the car value callbacks' weights (the 787B's wiper, mud flaps,
    // rising spoilers) and the turning callbacks (steering wheels, levers).)
    if (script.empty()) {
        std::erase_if(reads.turns, [](const mdls::RegisterTurn& t) { return t.op != 0x06; });
        std::erase_if(reads.weights, [](u16 c) { return !mdls::is_car_value_cell(c); });
    }
    if (!reads.turns.empty() || !reads.weights.empty()) {
        moving_ = std::make_unique<Moving>();
        Moving& mv = *moving_;
        mv.script = script;
        mv.time_cell = script.host_cell("time"), mv.rpm_cell = script.host_cell("engineRPM"), mv.brake_cell = script.host_cell("brake");
        mv.left_cell = script.host_cell("pedalLeft"), mv.right_cell = script.host_cell("pedalRight");
        mv.taillamp_cell = script.host_cell("taillamp"), mv.timezone_cell = script.host_cell("timezone");
        mv.weights = reads.weights;
        for (const mdls::RegisterTurn& t : reads.turns) {
            Moving::Part part;
            part.op = t.op, part.cell = t.cell, part.pivot = t.pivot;
            part.pivot_inverse = inverse_affine(t.pivot);
            mv.parts.push_back(std::move(part));
        }
    }
    const auto body_levels = [&](int brake, float morph_weight, int turned = -2, const std::map<u16, float>& weights = {}) {
        mdls::Scene base = body_scene(brake != 0, opt.lamp_level, spoiler);
        base.morph_weight = morph_weight;
        base.morph_weights = weights;
        base.registers = still_registers[size_t(brake)];
        base.turned = turned;
        mdls::Converted converted(body, base, &shared);
        scene::Model m = build_levels(converted, 0, kLevels, 0, name);
        if (!far_body.empty()) {
            mdls::Scene sc = base;
            sc.outside_sets[mdls::kWheelFaceSlot] = far_set;
            gt3r::gtm1::Options o = car_options();
            o.node = 0;
            o.run.lod = 2;
            scene::Model far = mdls::Converted(far_body, sc, &shared).build(o, name);
            for (scene::Mesh& mesh : far.meshes) mesh.lod = 2;
            gt3r::course::append_model(m, std::move(far));
        }
        return m;
    };
    if (mod) {
        mod_cockpit_.seat = mod->cockpit_seat;
        mod_cockpit_.hide_driver_in_vr = mod->hide_driver_in_vr;
        mod_cockpit_.has_interior = mod->has_interior;
    }
    std::optional<scene::Model> own;
    if (mod && mod->glb) try {
            own = own_body(*mod, spec, name);
            // Convert glTF/AC [cockpit] seat (DRIVEREYES in car-origin +Z-forward coords) with the exact
            // same transform applied to the .glb vertices: 180 deg Y turn (gltf.cpp: -x, +y, -z) and
            // vertical shift down into GT4's body_matrix frame (own_body: y -= ride_height + lower).
            if (mod->cockpit_seat) {
                const float down = 0.5f * (spec.ride_height[0] + spec.ride_height[1]) + mod->lower;
                const auto& s = *mod->cockpit_seat;
                mod_cockpit_.seat = std::array<float, 3>{-s[0], s[1] - down, -s[2]};
                mod_cockpit_.seat_in_body_frame = true;
            }
            moving_.reset(); // (the model's moving parts are its body's)
            far_wheel_face_ = false; // (a .glb body's lod2 has no baked wheel cards; always draw the wheels)
            wheel_drawn_.fill(true);
            wheel_program_.fill(Mat4{});
            // Extract separate steering_wheel (rotates around pivot) and interior/cockpit (drawn only up close/in-car).
            scene::Model wheel_m, interior_m;
            wheel_m.name = name + "/steering_wheel";
            interior_m.name = name + "/interior";
            bool have_rest = false;
            constexpr std::array<float, 16> kIdentity{1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
            for (auto it = own->meshes.begin(); it != own->meshes.end();) {
                if (it->name == "steering_wheel" || it->name == "steering_wheel_env") {
                    if (!have_rest) glb_wheel_rest_ = render::Mat4::from(it->transform), have_rest = true;
                    it->transform = kIdentity;
                    wheel_m.meshes.push_back(std::move(*it));
                    it = own->meshes.erase(it);
                } else if (it->name == "interior" || it->name == "interior_env") {
                    interior_m.meshes.push_back(std::move(*it));
                    it = own->meshes.erase(it);
                } else {
                    ++it;
                }
            }
            const bool has_wheel = !wheel_m.meshes.empty();
            if (has_wheel) {
                wheel_m.textures = own->textures;
                wheel_m.compute_bounds();
                to_gpu(glb_wheel_, std::move(wheel_m));
            }
            if (!interior_m.meshes.empty()) {
                interior_m.textures = own->textures;
                interior_m.compute_bounds();
                to_gpu(glb_interior_, std::move(interior_m));
                mod_cockpit_.has_interior = true;
            }
            // Custom .glb cars with a defined [cockpit] seat or steering wheel (e.g. open-wheel F1 cars
            // or single-mesh interiors without a separate COCKPIT_HR node) should render their own .glb
            // body around the VR view instead of hiding it under the generic procedural GT cockpit.
            if (has_wheel || mod->cockpit_seat.has_value()) {
                mod_cockpit_.has_interior = true;
            }
        } catch (const std::exception& e) {
            LOG_WARN("Car %s: its body of its own (%s): %s; the model's is drawn", name.c_str(), mod->glb_path.c_str(), e.what());
        }
    body_shown_.fill(false);
    // A custom .glb body has no separate brake-lamp geometry variant; upload it once in body_[0] and share it.
    const int brake_count = own ? 1 : 2;
    for (int brake = 0; brake < brake_count; ++brake) {
        // With turned parts: the body without them, and each part alone.
        const int turned = moving_ && !moving_->parts.empty() ? -1 : -2;
        scene::Model m = own ? std::move(*own) : body_levels(brake, -1, turned);
        if (!own) mark_gt4_car_glass(m);
        if (!own && mod && mod->fit) gt3r::fit_body(m, *mod->fit);
        if (moving_ && !moving_->weights.empty()) {
            std::vector<scene::Model> ends;
            for (u16 w : moving_->weights) {
                ends.push_back(body_levels(brake, -1, turned, {{w, 1.0f}}));
                if (mod && mod->fit) gt3r::fit_body(ends.back(), *mod->fit);
            }
            split_band(m, ends, moving_->band[size_t(brake)]);
        }
        if (moving_)
            for (Moving::Part& part : moving_->parts) {
                scene::Model pm = body_levels(brake, -1, int(part.cell));
                if (mod && mod->fit) gt3r::fit_body(pm, *mod->fit);
                to_gpu(part.gpu[size_t(brake)], std::move(pm));
            }
        if (m.meshes.empty() && !glb_interior_) throw FormatError("The car's body has nothing to draw.");
        if (brake == 0) {
            m.compute_bounds();
            min_ = {m.bounds_min[0], m.bounds_min[1], m.bounds_min[2]};
            max_ = {m.bounds_max[0], m.bounds_max[1], m.bounds_max[2]};
            std::array<size_t, 4> triangles{};
            for (const scene::Mesh& mesh : m.meshes) {
                lods_ = std::max(lods_, mesh.lod + 1);
                if (mesh.lod >= 0 && mesh.lod < int(triangles.size())) triangles[size_t(mesh.lod)] += mesh.indices.size() / 3;
            }
            for (size_t l = 0; l < triangles.size(); ++l)
                body_shown_[l] = own ? (triangles[l] > 0) : draws_body(int(triangles[l]), int(triangles[0]));
            occluder_.add(m);
            occluder_.build();
        }
        // The band: a model of its own (the body's pictures it draws with), drawn at rest without a Motion.
        if (moving_ && !moving_->band[size_t(brake)].meshes.empty()) {
            Moving::Band& band = moving_->band[size_t(brake)];
            scene::Model bm;
            bm.name = name + "/band";
            bm.textures = m.textures;
            bm.meshes = band.meshes;
            weigh_reflections(bm, reflection_by_draw_, reflection_c0_, reflection_c1_);
            share_textures(bm);
            band.meshes = bm.meshes;
            to_gpu(band.gpu, std::move(bm), true);
        }
        to_gpu(body_[size_t(brake)], std::move(m));
    }
    if (moving_) {
        // The parts at rest: the still registers' turns (the steering wheel straight, the lever as made).
        mdls::ScriptState st(moving_->script);
        st.registers = still_registers[0];
        moving_->still_turns = part_matrices(st, MotionInput{});
    }
    // The brake parts: the shapes the body's program draws in each wheel's frame.
    for (u16 w = 0; w < 4; ++w) {
        mdls::Scene sc = body_scene(false, opt.lamp_level);
        sc.callback_values[u16(11 + w)] = 0;
        sc.only_inside = 11 + w;
        mdls::Converted parts(body, sc, &shared);
        scene::Model m = build_levels(parts, 0, kLevels, 0, name + "/brake");
        // The disc's glow: the added shapes among them, which the program draws under the colour scale
        // (1, 1, 1, glow) callback 11 + w sets (0x453798); an item of its own whose alpha is the glow.
        scene::Model glow = m;
        bool any = false, any_glow = false;
        for (scene::Mesh& mesh : m.meshes) {
            std::erase_if(mesh.primitives, [](const scene::Primitive& p) { return (p.flags & scene::kAdditive) != 0; });
            any |= !mesh.primitives.empty();
        }
        for (scene::Mesh& mesh : glow.meshes) {
            std::erase_if(mesh.primitives, [](const scene::Primitive& p) { return (p.flags & scene::kAdditive) == 0; });
            any_glow |= !mesh.primitives.empty();
        }
        if (any) to_gpu(brakes_[w], std::move(m));
        if (any_glow) to_gpu(glows_[w], std::move(glow));
    }
    // The suspension links' parts: the shapes the body's program draws under callback 20 + link.
    // A custom .glb body defines its own wheel arches and geometry, so skip the donor's CAR4
    // suspension links and tire_top ceiling (which would clamp/crush the mod's wheels at rest).
    if (own) {
        spec_.tire_top[0] = 0, spec_.tire_top[1] = 0;
    } else {
        links_ = car::suspension_links(file, c);
        {
            const car::TireTops tops = car::tire_tops(file, c);
            for (int a = 0; a < 2; ++a) spec_.tire_top[a] = tops.top[a];
        }
        link_parts_.resize(links_.size());
        for (size_t k = 0; k < links_.size(); ++k) {
            mdls::Scene sc = body_scene(false, opt.lamp_level);
            sc.callback_values[u16(20 + k)] = 0;
            sc.only_inside = int(20 + k);
            mdls::Converted parts(body, sc, &shared);
            scene::Model m = build_levels(parts, 0, kLevels, 0, name + "/link");
            bool any = false;
            for (const scene::Mesh& mesh : m.meshes) any |= !mesh.indices.empty();
            if (any) to_gpu(link_parts_[k], std::move(m));
        }
    }
    // Wheels and tires, still and turning. Both sets are in units of the rim's radius, modelled
    // as a left wheel with the outer face at x = 0.
    if (fitted_rim || !wheel_set.empty()) {
        const u32 wheel_models = fitted_rim ? 4 : mdls::read_header(wheel_set).models;
        std::map<u32, mdls::Converted> tires;                                // by the set's place in the file
        std::array<std::optional<mdls::Converted>, 2 * kWheelLevels> wheels; // by level and turning
        for (u32 w = 0; w < 4 && w < wheel_models; ++w) {
            const int axle = int(w / 2), side = int(w & 1);
            const u32 tire_at = c.tire[axle] ? c.tire[axle] : c.tire[0];
            for (int turning = 0; turning < 2; ++turning) {
                scene::Model both;
                both.name = name + "/wheel";
                if (tire_at) {
                    const ByteSpan tire_set = file.subspan(tire_at);
                    const mdls::Header th = mdls::read_header(tire_set);
                    mdls::Scene ts;
                    ts.resolve_callbacks = true;
                    // The turning tire is the set's second list of pictures.
                    mdls::Converted& converted = tires.try_emplace(tire_at, tire_set, ts, &shared).first->second;
                    scene::Model tire = build_levels(converted, th.models > u32(side) ? side : 0, kWheelLevels, th.texture_lists > 1 ? turning : 0, "tire");
                    reshape_tire(tire, spec.tire_width[axle], spec.rim_radius[axle], spec.tire_radius[axle]);
                    gt3r::course::append_model(both, std::move(tire));
                }
                // The face is drawn through outside slot 2: the still picture the level asks for or the
                // one after it, the turning one (sets 3 / 4 for the nearest level, 5 / 6, 7 / 8; on a set
                // with 15, the rear wheels' 9 / 10, 11 / 12, 13 / 14).
                for (int lod = 0; lod < kWheelLevels; ++lod) {
                    mdls::Scene ws;
                    ws.resolve_callbacks = true;
                    ws.outside_sets[mdls::kWheelFaceSlot] = mdls::kWheelFaceSet + 2 * lod + turning;
                    ws.wheel_face = turning; // the set the level asks for (the rear wheels' own on some sets)
                    std::optional<mdls::Converted>& converted = wheels[size_t(2 * lod + turning)];
                    if (!fitted_rim && !converted) converted.emplace(wheel_set, ws, &shared);
                    gt3r::gtm1::Options o = car_options();
                    o.node = int(w);
                    o.run.lod = lod;
                    scene::Model wheel = fitted_rim ? *fitted_rim : converted->build(o, "wheel");
                    for (scene::Mesh& mesh : wheel.meshes) mesh.lod = lod;
                    if (fitted_rim ? (w & 1) != 0 : is_mirror_model(wheel_set, w)) mirror_z(wheel);
                    gt3r::course::append_model(both, std::move(wheel));
                }
                bool any = false;
                for (const scene::Mesh& mesh : both.meshes) any |= !mesh.indices.empty();
                scale_wheel_normals(both, spec.rim_radius[axle]);
                if (any) to_gpu(wheels_[w][size_t(turning)], std::move(both));
            }
        }
    }
    // Showroom wheels (ours): the nearest level's tire and wheel from the showroom model, in the same units and place.
    if ((fitted_rim || !wheel_set.empty()) && car::CarFile::is_car(opt.showroom_car)) try {
            const ByteSpan menu = opt.showroom_car;
            const car::CarFile mc = car::CarFile::parse(menu);
            // A fitted wheel (or mod [model] wheel): its showroom file, else the race's; the car's own: the showroom model's wheel set.
            const ByteSpan eff_showroom_wheel = !opt.showroom_wheel.empty() ? opt.showroom_wheel
                                              : !opt.wheel.empty() ? ByteSpan{}
                                              : (mod && mod->showroom_wheel) ? ByteSpan(*mod->showroom_wheel) : ByteSpan{};
            const auto menu_rim = glb_rim(eff_showroom_wheel);
            const scene::Model* near_rim = menu_rim ? &*menu_rim : fitted_rim ? &*fitted_rim : nullptr;
            const ByteSpan near_set = mdls::is_mdls(eff_showroom_wheel) ? eff_showroom_wheel
                                    : eff_wheel.empty() && mc.wheel ? menu.subspan(mc.wheel) : wheel_set;
            const u32 wheel_models = near_rim ? 4 : near_set.empty() ? 0 : mdls::read_header(near_set).models;
            // (the menus' rim from the disc: the showroom wheel's file or the showroom model's own set; not a mod's GLB rim,
            // whose picture is its own, nor the race's set standing in)
            const bool menu_set = !near_rim && !near_set.empty() && near_set.data() != wheel_set.data();
            std::map<u32, mdls::Converted> tires; // by the set's place in the file
            std::optional<mdls::Converted> wheels;
            if (!near_rim && wheel_models) {
                mdls::Scene ws;
                ws.resolve_callbacks = true;
                ws.outside_sets[mdls::kWheelFaceSlot] = mdls::kWheelFaceSet;
                wheels.emplace(near_set, ws, &shared);
            }
            for (u32 w = 0; w < 4 && w < wheel_models; ++w) {
                const int axle = int(w / 2), side = int(w & 1);
                const u32 tire_at = mc.tire[axle] ? mc.tire[axle] : mc.tire[0];
                scene::Model both, tire, wheel;
                both.name = name + "/showroom_wheel";
                if (tire_at) {
                    const ByteSpan tire_set = menu.subspan(tire_at);
                    const mdls::Header th = mdls::read_header(tire_set);
                    mdls::Scene ts;
                    ts.resolve_callbacks = true;
                    mdls::Converted& converted = tires.try_emplace(tire_at, tire_set, ts, &shared).first->second;
                    tire = build_levels(converted, th.models > u32(side) ? side : 0, 1, 0, "tire");
                    reshape_tire(tire, spec.tire_width[axle], spec.rim_radius[axle], spec.tire_radius[axle]);
                }
                {
                    gt3r::gtm1::Options o = car_options();
                    o.node = int(w);
                    wheel = near_rim ? *near_rim : wheels->build(o, "wheel");
                    for (scene::Mesh& mesh : wheel.meshes) mesh.lod = 0;
                    // A menus' rim whose image is lit from one side (formats/model/rim_light.h: the menus never turn their
                    // rims): that light evened out round the axle (+x), as the rim turns here; an evenly lit one is left.
                    if (menu_set)
                        if (const std::optional<double> lit = gt3r::rim_light_one_sidedness(wheel); lit && *lit > kOneSidedRim) gt3r::even_rim_light(wheel);
                    if (near_rim ? (w & 1) != 0 : is_mirror_model(near_set, w)) mirror_z(wheel);
                }
                // The race wheel's colors on the showroom rim (race/rim_texture_transfer.h): the same wheel's nearest level,
                // its still face, built and placed as the race's.
                if (menu_set && !opt.showroom_rim_own_colors && w < mdls::read_header(wheel_set).models) try {
                        mdls::Scene rs;
                        rs.resolve_callbacks = true;
                        rs.outside_sets[mdls::kWheelFaceSlot] = mdls::kWheelFaceSet;
                        rs.wheel_face = 0;
                        gt3r::gtm1::Options o = car_options();
                        o.node = int(w);
                        o.run.lod = 0;
                        scene::Model race = mdls::build_model(wheel_set, o, rs, "wheel");
                        if (is_mirror_model(wheel_set, w)) mirror_z(race);
                        // (the tire's width in units of the rim's radius)
                        const float width = spec.rim_radius[axle] > 0 ? spec.tire_width[axle] / spec.rim_radius[axle] : 1.0f;
                        const RimTransfer t = take_race_rim_colors(wheel, race, width);
                        if (t.culled)
                            LOG_INFO("Car %s: showroom wheel %u: lined up %.0f degrees as the renderer culls (match %.2f; as modelled %.2f), %zu texels "
                                     "with the race wheel's color",
                                     name.c_str(), w, t.turn, t.culled_match, t.match, t.texels);
                        else
                            LOG_INFO("Car %s: showroom wheel %u: lined up %.0f degrees as modelled (match %.2f), %zu texels with the race wheel's color",
                                     name.c_str(), w, t.turn, t.match, t.texels);
                    } catch (const std::exception& e) {
                        LOG_WARN("Car %s: the race wheel's colors for showroom wheel %u: %s", name.c_str(), w, e.what());
                    }
                // The spin blur's filter masks: the rim's disc a little beyond its farthest vertex (half a centimetre, in
                // units of the rim's radius), with a sidewall to the tire's inner ring.
                const gt3r::race::RimDisc disc = gt3r::race::rim_disc(wheel);
                const gt3r::race::TyreRing ring = gt3r::race::tyre_inner_ring(tire);
                const float out = spec.rim_radius[axle] > 0 ? 0.005f / spec.rim_radius[axle] : 0.0f;
                gt3r::course::append_model(both, std::move(tire));
                gt3r::course::append_model(both, std::move(wheel));
                bool any = false;
                for (const scene::Mesh& mesh : both.meshes) any |= !mesh.indices.empty();
                if (!any) continue;
                to_gpu(showroom_wheels_[w], std::move(both));
                rim_discs_[w] = disc;
                if (disc.radius > 0)
                    for (int face = 0; face < 2; ++face) to_gpu(spin_masks_[w][size_t(face)], gt3r::race::spin_mask_shape(disc, ring, face == 0, out));
            }
        } catch (const std::exception& e) {
            LOG_WARN("Car %s: the showroom wheels: %s", name.c_str(), e.what());
        }
    // The shadows: model 1, the body's shape, which the race throws flat along the light, and
    // model 2, the shadow under the car (flat, at y = 0). Black shapes whose vertex alpha is
    // their strength.
    mdls::Converted shadows(body, body_scene(false, 1), &shared);
    for (u32 k = 0; k < 3 && body_models > k + 1; ++k) {
        gt3r::gtm1::Options o;
        o.node = int(k + 1);
        shadow_src_[k] = shadows.build(o, name + "/shadow");
        if (mod && mod->fit) gt3r::fit_body(shadow_src_[k], *mod->fit);
    }
    mounts_ = read_camera_mounts(file);
    if (own) fit_own_mounts(mounts_, min_, max_, mod_cockpit_);
    else if (mod && mod->fit)
        for (CameraMount& cm : mounts_) cm.pos = fit_point(*mod->fit, cm.pos);
    exhausts_ = read_exhaust_ends(file);
    if (mod && mod->fit)
        for (ExhaustEnd& e : exhausts_) e.pos = fit_point(*mod->fit, e.pos);
    if (!own) build_driver(file, opt, name);
    // The lamps (info +0x18, +0x20, +0x28; car_lamps.h), a stretched body's moved as it is, a body of its own's
    // where its [lamps] puts them (each list written in place of the model's: car_lamp_list.h), in the body's frame
    // (own_body's drop). A lamp of the stock spoiler is out with a wing fitted.
    gt3r::race::LampDefs lamps = read_car_lamps(file, c.info);
    if (mod && mod->fit)
        for (auto& list : lamps)
            for (gt3r::race::LampDef& d : list) d.rec.pos = fit_point(*mod->fit, d.rec.pos), d.rec.test = fit_point(*mod->fit, d.rec.test);
    if (own && mod->lamps.any()) {
        std::vector<std::string> warnings;
        lamps = gt3r::race::resolve_lamps(mod->lamps, lamps, 0.5f * (spec.ride_height[0] + spec.ride_height[1]) + mod->lower, &warnings);
        for (const std::string& w : warnings) LOG_WARN("Car %s: %s", name.c_str(), w.c_str());
        LOG_INFO("Car %s: [lamps] %zu head, %zu tail, %zu brake", name.c_str(), lamps[0].size(), lamps[1].size(), lamps[2].size());
    }
    std::vector<gt3r::race::CarLampRecord>* const lists[3] = {&lamps_.head, &lamps_.tail, &lamps_.brake};
    for (size_t l = 0; l < 3; ++l)
        for (const gt3r::race::LampDef& d : lamps[l]) {
            if (d.spoiler && spoiler != 0) continue;
            gt3r::race::CarLampRecord r = d.rec;
            r.exponent = std::min(r.exponent, 32);
            lists[l]->push_back(r);
            lamp_colors_[l].push_back(r.rgb);
            lamp_powers_[l].push_back(float(d.rec.exponent));
            if (l == 0) lamp_flash_.push_back({d.flash, d.flash_phase});
        }
}

void CarVisual::build_driver(ByteSpan file, const Options& opt, const std::string& name) {
    const car::CarFile c = car::CarFile::parse(file);
    if (!opt.driver) return;
    const ByteSpan set = c.driver ? file.subspan(c.driver) : opt.driver_set;
    if (set.empty() || !mdls::is_mdls(set)) return;
    try {
        const CockpitBytes cockpit = read_cockpit_bytes(file);
        const posture::FigureClass cls = posture::figure_class(cockpit.kind);
        if (cls == posture::FigureClass::None) return;
        for (int seat = 0; seat < (cockpit.co_driver ? 2 : 1); ++seat) cockpits_.push_back(posture::read_posture_cockpit(file, seat == 1));
        driver_models_ = std::make_unique<DriverModels>(*ctx_, set, name, t_unuploaded ? &unuploaded_ : nullptr);
        moving_driver_ = cls != posture::FigureClass::Board;
        if (moving_driver_) return;
        for (const posture::Cockpit& k : cockpits_) {
            still_.push_back(std::make_unique<DriverFigure>(*driver_models_));
            still_.back()->pose(posture::still_posture(k));
        }
    } catch (const std::exception& e) {
        LOG_WARN("Car %s: driver: %s", name.c_str(), e.what());
        still_.clear();
        driver_models_.reset();
        moving_driver_ = false;
    }
}

bool CarVisual::driver_shows(const CarState& s, const render::Vec3& eye, const LodView* view) const {
    const render::Vec3 at = v3(s.position) - eye;
    const float depth = std::max(view && view->k > 0 ? render::dot(at, view->forward) : render::length(at), 0.0001f);
    const float k = view && view->k > 0 ? view->k : 721.2f; // (the chase view's)
    return k / depth / 420.0f >= 0.025f;
}

namespace {
// The flashing patterns (0x391778 fills them once into 0x844348): a period, flashes in it, the time from one to the next, a
// flash's length (seconds). Pattern 1 one flash of 0.25 s every 0.4 s; pattern 2 five of 0.05 s, 0.05 s apart, every 0.9 s.
struct FlashPattern {
    float period;
    int count;
    float interval, length;
};
constexpr FlashPattern kFlashPatterns[2] = {{0.4f, 1, 0.5f, 0.25f}, {0.9f, 5, 0.05f, 0.05f}};
// A pattern's strength at its time `t` and a lamp's `phase` (0x3916E0): wrapped once by the period, 0 after the pattern's
// flashes or between them, inside a flash 1 - x^2 for x from -1 to 1 over its length.
float flash_strength(const FlashPattern& p, float t, float phase) {
    t += phase;
    if (p.period < t) t -= p.period;
    const int k = int(t / p.interval);
    if (k >= p.count) return 0;
    t -= float(k) * p.interval;
    if (p.length < t) return 0;
    const float x = t / (p.length * 0.5f) - 1;
    return 1 - x * x;
}
} // namespace

void CarVisual::set_lamp_strengths(float head, float brake, float tail) {
    // The glow's color is the course's lamp color times the lamp's own (record +0x54) times the list's strength (RaceCarModel::vf36
    // 0x3911D0: Env0 +0x1794 the lights, +0x1798 the brake lamps, +0x179C the tail lamps).
    std::vector<gt3r::race::CarLampRecord>* const lists[3] = {&lamps_.head, &lamps_.tail, &lamps_.brake};
    const float k[3] = {head, tail, brake};
    for (size_t l = 0; l < 3; ++l)
        for (size_t i = 0; i < lists[l]->size() && i < lamp_colors_[l].size(); ++i)
            for (int c = 0; c < 3; ++c) (*lists[l])[i].rgb[size_t(c)] = lamp_colors_[l][i][size_t(c)] * k[l];
}

void CarVisual::set_lamp_type_factor(float factor) {
    // The directional factor's power: the record's (+0x60) x the course's (Env0 +0x17A0, 0 read as 1: 0x397C38), rounded as the EE
    // does (+ 0.5, toward zero), at most 32; a negative one is no directional factor (0x3B8460).
    std::vector<gt3r::race::CarLampRecord>* const lists[3] = {&lamps_.head, &lamps_.tail, &lamps_.brake};
    for (size_t l = 0; l < 3; ++l)
        for (size_t i = 0; i < lists[l]->size() && i < lamp_powers_[l].size(); ++i) (*lists[l])[i].exponent = lamp_power(lamp_powers_[l][i], factor);
}

int lamp_power(float power, float factor) {
    if (factor == 0) factor = 1;
    const float e = power * factor;
    return e < 0 ? 0 : std::min(int(e + 0.5f), 32);
}

CarVisual::~CarVisual() = default;

std::unique_ptr<CarVisual> CarVisual::make_unuploaded(render::GpuContext& ctx, ByteSpan file, ByteSpan pat, const CarSpec& spec, const Options& opt,
                                                      const std::string& name) {
    struct Flag {
        Flag() { t_unuploaded = true; }
        ~Flag() { t_unuploaded = false; }
    } flag;
    return std::make_unique<CarVisual>(ctx, file, pat, spec, opt, name);
}

void CarVisual::to_gpu(std::unique_ptr<render::GpuModel>& slot, scene::Model m, bool prepared) {
    if (!prepared) {
        weigh_reflections(m, reflection_by_draw_, reflection_c0_, reflection_c1_);
        share_textures(m);
    }
    if (t_unuploaded) unuploaded_.emplace_back(&slot, std::move(m));
    else slot = std::make_unique<render::GpuModel>(*ctx_, m);
}

void CarVisual::restart_animation() { flash_time_ = {}; }

void CarVisual::animate(float seconds) {
    // The flashing lamps' patterns (RaceCarModel::vf3 0x390DD8: each pattern's time a frame on, wrapped by its period), and
    // their lamps' strengths (vf36: the pattern's, in place of the course's for the lit list).
    if (lamp_flash_.empty()) return;
    for (size_t k = 0; k < 2; ++k) {
        flash_time_[k] += seconds;
        if (kFlashPatterns[k].period < flash_time_[k]) flash_time_[k] -= kFlashPatterns[k].period;
    }
    for (size_t i = 0; i < lamp_flash_.size() && i < lamps_.head.size() && i < lamp_colors_[0].size(); ++i) {
        const auto [pattern, phase] = lamp_flash_[i];
        if (pattern < 1 || pattern > 2) continue;
        const float k = flash_strength(kFlashPatterns[pattern - 1], flash_time_[size_t(pattern - 1)], phase);
        for (int c = 0; c < 3; ++c) lamps_.head[i].rgb[size_t(c)] = lamp_colors_[0][i][size_t(c)] * k;
    }
}

std::unique_ptr<CarVisual::Motion> CarVisual::make_motion() const {
    if (!moving_ && !glb_wheel_) return nullptr;
    auto m = std::make_unique<Motion>();
    restart_motion(*m);
    return m;
}

void CarVisual::restart_motion(Motion& m) const {
    m.glb_steering_wheel = 0.0f;
    if (!moving_) return;
    m.state = mdls::ScriptState(moving_->script);
    m.time_ms = 0;
    for (const mdls::Script::Entries& e : moving_->script.models)
        if (e.setup >= 0) mdls::run_script(moving_->script, e.setup, m.state);
    m.turns = moving_->still_turns;
    m.shown.assign(moving_->weights.size(), 0.0f);
    for (auto& band : m.band) band.reset();
}

// Each turned part's matrix in the model's frame from the registers: the shapes as decoded stand where the program's matrix
// put them without the turn; taken back into the frame the turn is made in (its matrix there), turned, and put back.
std::vector<render::Mat4> CarVisual::part_matrices(const mdls::ScriptState& st, const MotionInput& in) const {
    std::vector<render::Mat4> out;
    if (!moving_) return out;
    const auto f = [&](u32 cell) { return cell < st.registers.size() ? st.register_f(cell) : 0.0f; };
    for (const Moving::Part& part : moving_->parts) {
        const u32 c = part.cell;
        std::array<float, 16> r{1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
        switch (part.op) {
        case 0x48: r = mdls::register_turn(f(c), f(c + 1), f(c + 2), f(c + 3)); break;
        case 0x49: r = mdls::register_turn(f(c), 1, 0, 0); break;
        case 0x4A: r = mdls::register_turn(f(c), 0, 1, 0); break;
        case 0x4B: r = mdls::register_turn(f(c), 0, 0, 1); break;
        case 0x45: r[12] = f(c), r[13] = f(c + 1), r[14] = f(c + 2); break;
        case 0x46: r[0] = f(c), r[5] = f(c + 1), r[10] = f(c + 2); break;
        case 0x44:
            for (u32 k = 0; k < 16; ++k) r[k] = f(c + k);
            break;
        case 0x06: // (callback 8: about z by CarModel +0x60 x 57.2958 degrees, 0x4A79D8; 9: CarModel +0x578, 0x4A7698)
            if (c == mdls::kSteeringWheelTurn) r = mdls::register_turn(in.steering_wheel * 57.2958f, 0, 0, 1);
            else if (c == mdls::kLeverTurn) r = in.lever;
            break;
        default: break;
        }
        // (Row vectors: v' = v P^-1 R P; a row-vector matrix is the column-vector one in Mat4's column-major order.)
        out.push_back(Mat4::from(row_mul(row_mul(part.pivot_inverse, r), part.pivot)));
    }
    return out;
}

void CarVisual::step_motion(Motion& m, float seconds, const MotionInput& in) const {
    m.glb_steering_wheel = in.steering_wheel;
    if (!moving_) return;
    const Moving& mv = *moving_;
    // The model's time in milliseconds, trunc(1000 x the step) a step (0x451110); the game's values; the per-step and draw
    // scripts.
    m.time_ms += u32(std::max(0.0f, seconds * 1000.0f));
    m.state.set_host(mv.time_cell, m.time_ms);
    m.state.set_host(mv.timezone_cell, u32(lamp_level_));
    m.state.set_host_f(mv.rpm_cell, in.engine_rpm);
    m.state.set_host_f(mv.brake_cell, in.brake);
    m.state.set_host_f(mv.taillamp_cell, in.brake_lamps ? 1.0f : 0.0f);
    m.state.set_host_f(mv.left_cell, in.pedal_left);
    m.state.set_host_f(mv.right_cell, in.pedal_right);
    for (const mdls::Script::Entries& e : mv.script.models)
        if (e.tick >= 0) mdls::run_script(mv.script, e.tick, m.state);
    for (const mdls::Script::Entries& e : mv.script.models)
        if (e.draw >= 0) mdls::run_script(mv.script, e.draw, m.state);
    if (!mv.parts.empty()) m.turns = part_matrices(m.state, in);
    if (mv.weights.empty()) return;
    // The blended shapes, in a small model of this car's own drawn with the band's pictures, when a weight changes.
    bool changed = false;
    for (size_t k = 0; k < mv.weights.size(); ++k) {
        // (A car value callback's, clamped (CarModel::Callback 0x453698, 0x456850): 1-4 0.5 + 0.5 x the slot's flap; 6 and
        // 42-45 the speed part slot's value.)
        const u16 cell = mv.weights[k];
        const float raw = mdls::is_wheel_flap_cell(cell)   ? 0.5f + 0.5f * in.flaps[cell - mdls::kWheelFlapCell]
                          : mdls::is_speed_part_cell(cell) ? in.speed_parts[cell - mdls::kSpeedPartCell]
                                                           : m.state.register_f(cell);
        const float w = std::clamp(raw, 0.0f, 1.0f);
        if (std::isfinite(w) && w != m.shown[k]) m.shown[k] = w, changed = true;
    }
    if (!changed) return;
    for (size_t b = 0; b < 2; ++b) {
        const Moving::Band& band = mv.band[b];
        if (band.meshes.empty() || !band.gpu) continue;
        if (!m.band[b]) m.band[b] = std::make_unique<render::GpuModel>(*ctx_, *band.gpu);
        std::vector<scene::Mesh> meshes = band.meshes;
        for (size_t k = 0; k < mv.weights.size(); ++k) {
            const float w = m.shown[k];
            if (w == 0) continue;
            for (size_t i = 0; i < meshes.size() && i < band.ends[k].size(); ++i)
                for (size_t v = 0; v < meshes[i].vertices.size() && v < band.ends[k][i].size(); ++v) {
                    scene::Vertex& x = meshes[i].vertices[v];
                    const scene::Vertex &from = band.meshes[i].vertices[v], &e = band.ends[k][i][v];
                    for (int j = 0; j < 3; ++j) x.pos[j] += (e.pos[j] - from.pos[j]) * w, x.normal[j] += (e.normal[j] - from.normal[j]) * w;
                    for (int j = 0; j < 2; ++j) x.uv[j] += (e.uv[j] - from.uv[j]) * w;
                }
        }
        m.band[b]->update_geometry(meshes);
    }
}

// The shapes of `m` that the blend weights move (their vertices differ in an end: the body at a weight's 1): their triangles
// taken out of the body into `band`, with each end's vertices beside them.
void CarVisual::split_band(scene::Model& m, const std::vector<scene::Model>& ends, Moving::Band& band) {
    band.ends.assign(ends.size(), {});
    for (size_t mi = 0; mi < m.meshes.size(); ++mi) {
        scene::Mesh& mesh = m.meshes[mi];
        std::vector<bool> moved(mesh.vertices.size(), false);
        bool any = false;
        for (const scene::Model& other : ends) {
            if (mi >= other.meshes.size() || other.meshes[mi].vertices.size() != mesh.vertices.size()) continue;
            const scene::Mesh& end = other.meshes[mi];
            for (size_t i = 0; i < mesh.vertices.size(); ++i) {
                const scene::Vertex &a = mesh.vertices[i], &b = end.vertices[i];
                for (int k = 0; k < 3; ++k) moved[i] = moved[i] || std::fabs(a.pos[k] - b.pos[k]) > 1e-6f;
                for (int k = 0; k < 2; ++k) moved[i] = moved[i] || std::fabs(a.uv[k] - b.uv[k]) > 1e-6f;
                any = any || moved[i];
            }
        }
        if (!any) continue;
        scene::Mesh part;
        part.name = mesh.name + "/band", part.lod = mesh.lod, part.node = mesh.node, part.transform = mesh.transform;
        std::vector<u32> taken; // the band's vertices: their numbers in the mesh
        std::map<u32, u32> renumber;
        const auto take = [&](u32 v) {
            const auto [at, fresh] = renumber.try_emplace(v, u32(part.vertices.size()));
            if (fresh) part.vertices.push_back(mesh.vertices[v]), taken.push_back(v);
            return at->second;
        };
        std::vector<u32> kept;
        for (scene::Primitive& p : mesh.primitives) {
            scene::Primitive q = p;
            q.first_index = u32(part.indices.size()), q.index_count = 0;
            const u32 first = u32(kept.size());
            for (u32 t = p.first_index; t + 2 < p.first_index + p.index_count; t += 3) {
                const u32 a = mesh.indices[t], b = mesh.indices[t + 1], c = mesh.indices[t + 2];
                if (moved[a] || moved[b] || moved[c]) {
                    part.indices.push_back(take(a)), part.indices.push_back(take(b)), part.indices.push_back(take(c));
                    q.index_count += 3;
                } else kept.push_back(a), kept.push_back(b), kept.push_back(c);
            }
            p.first_index = first, p.index_count = u32(kept.size()) - first;
            if (q.index_count) part.primitives.push_back(q);
        }
        mesh.indices = std::move(kept);
        std::erase_if(mesh.primitives, [](const scene::Primitive& p) { return p.index_count == 0; });
        for (size_t k = 0; k < ends.size(); ++k) {
            std::vector<scene::Vertex> e;
            const bool same = mi < ends[k].meshes.size() && ends[k].meshes[mi].vertices.size() == mesh.vertices.size();
            for (u32 v : taken) e.push_back(same ? ends[k].meshes[mi].vertices[v] : mesh.vertices[v]);
            band.ends[k].push_back(std::move(e));
        }
        band.meshes.push_back(std::move(part));
    }
}

void CarVisual::upload() {
    while (upload_one()) {
    }
}

bool CarVisual::upload_one() {
    if (unuploaded_.empty()) return false;
    auto& [slot, m] = unuploaded_.front();
    *slot = std::make_unique<render::GpuModel>(*ctx_, m);
    unuploaded_.erase(unuploaded_.begin());
    return !unuploaded_.empty();
}

void CarVisual::set_shadow(const Shadow& s) {
    shadow_look_ = s;
    shadow_depth_.reset();
    if (s.on && s.depth_pass && !shadow_src_[0].meshes.empty()) {
        scene::Model m = shadow_src_[0];
        for (scene::Mesh& mesh : m.meshes)
            for (scene::Primitive& p : mesh.primitives) {
                p.flags |= scene::kDepthOnly | scene::kDoubleSided;
                p.flags &= ~u32(scene::kNoDepthWrite | scene::kAlphaBlend | scene::kAdditive | scene::kEnvironmentMap | scene::kAlphaTest);
            }
        shadow_depth_ = std::make_unique<render::GpuModel>(*ctx_, m);
    }
    const u32 rgb = u32(std::clamp(s.rgb[0], 0.0f, 1.0f) * 255) | u32(std::clamp(s.rgb[1], 0.0f, 1.0f) * 255) << 8 | u32(std::clamp(s.rgb[2], 0.0f, 1.0f) * 255) << 16;
    for (size_t k = 0; k < 3; ++k) {
        shadow_[k].reset();
        if (!s.on || shadow_src_[k].meshes.empty()) continue;
        if (k == 2) {
            // The headlamps' light on the road: its own colors, added, at the course's strength.
            if (s.headlamps <= 0) continue;
            scene::Model m = shadow_src_[k];
            for (scene::Mesh& mesh : m.meshes) {
                for (scene::Vertex& v : mesh.vertices) {
                    const u32 a = u32(std::clamp(float(v.color >> 24) * s.headlamps, 0.0f, 255.0f));
                    v.color = (v.color & 0x00FFFFFFu) | a << 24;
                }
                for (scene::Primitive& p : mesh.primitives) {
                    p.flags |= scene::kAdditive | scene::kNoDepthWrite | scene::kUnlit | scene::kDoubleSided;
                    p.flags &= ~u32(scene::kAlphaBlend | scene::kEnvironmentMap | scene::kAlphaTest);
                }
            }
            shadow_[k] = std::make_unique<render::GpuModel>(*ctx_, m);
            continue;
        }
        // The shape's own alpha is the shadow's strength; its color is the course's.
        scene::Model m = shadow_src_[k];
        const float factor = s.alpha * (k == 0 ? s.light_factor : 1.0f);
        for (scene::Mesh& mesh : m.meshes) {
            for (scene::Vertex& v : mesh.vertices) {
                const u32 a = u32(std::clamp(float(v.color >> 24) * factor, 0.0f, 255.0f));
                v.color = rgb | a << 24;
            }
            for (scene::Primitive& p : mesh.primitives) {
                p.flags |= scene::kAlphaBlend | scene::kNoDepthWrite | scene::kUnlit | scene::kDoubleSided;
                p.flags &= ~u32(scene::kAdditive | scene::kEnvironmentMap | scene::kAlphaTest);
            }
        }
        shadow_[k] = std::make_unique<render::GpuModel>(*ctx_, m);
    }
}

Mat4 CarVisual::body_matrix(const CarState& s) const { return race::body_matrix(s, spec_); }
void CarVisual::set_still_skeleton(size_t seat, const posture::Skeleton& s) {
    if (seat < still_.size()) still_[seat]->set_skeleton(s);
}

int CarVisual::level(const CarState& s, const render::Vec3& eye, const LodView* view) const {
    const Mat4 body = body_matrix(s);
    const auto shown = [&](int level) { return shown_level(level, lods_, body_shown_.data(), int(body_shown_.size())); };
    if (!view || lod_size_ <= 0) return shown(render::length(v3(s.position) - eye) < 30.0f ? 0 : 1);
    // The program's choice (0x07 with the car's callback, 0x4539A8): v = K x size / depth of the switch's
    // centre; v > T: 0, v > 0.33 T: 1, else 2, T = 200.
    const render::Vec3 c = body.transform_point(lod_centre_);
    const float depth = std::max(render::dot(c - eye, view->forward), 0.0001f);
    const float v = view->k * lod_size_ / depth;
    constexpr float kT = 200;
    return shown(v > kT ? 0 : v > kT * 0.33f ? 1 : 2);
}

void CarVisual::add_items(std::vector<render::DrawItem>& items, const CarState& s, const render::Vec3& eye, float step, const LodView* view, bool wheels,
                          const Motion* motion, bool draw_driver, std::optional<bool> draw_interior) const {
    const Mat4 body = body_matrix(s);
    const int lod = level(s, eye, view);
    const render::Vec3 delta = v3(s.position) - eye;
    const float dist_sq = render::dot(delta, delta);
    const bool show_interior = draw_interior.value_or(lod == 0 && (!draw_driver || dist_sq < 121.0f));
    std::optional<Mat4> to_body; // (for rim_hidden, made when a rim asks)
    if (wing_) {
        render::DrawItem it{wing_.get(), body * render::translate(wing_place_) * render::scale({wing_scale_, wing_scale_, wing_scale_}), std::min(lod, wing_lods_ - 1)};
        it.far_whole = true;
        items.push_back(it);
    }
    // The driver (in the car's frame), before the body and its glass.
    if (draw_driver && !still_.empty() && driver_shows(s, eye, view))
        for (const std::unique_ptr<DriverFigure>& d : still_) d->add_items(items, body);
    if (const render::GpuModel* m = (s.brake_lamps && body_[1]) ? body_[1].get() : body_[0].get()) {
        render::DrawItem it{m, body, lod};
        it.far_whole = true;
        items.push_back(it);
        // (The shapes the body's script moves: a pace car's light bar; the 1886 Benz's flywheel and belts.)
        if (moving_) {
            const size_t b = s.brake_lamps ? 1 : 0;
            const render::GpuModel* band = motion && motion->band[b] ? motion->band[b].get() : moving_->band[b].gpu.get();
            if (band && band->valid()) {
                render::DrawItem it{band, body, lod};
                it.far_whole = true;
                items.push_back(it);
            }
            const std::vector<Mat4>& turns = motion ? motion->turns : moving_->still_turns;
            for (size_t k = 0; k < moving_->parts.size() && k < turns.size(); ++k)
                if (const render::GpuModel* part = moving_->parts[k].gpu[b].get(); part && part->valid()) {
                    render::DrawItem it{part, body * turns[k], lod};
                    it.far_whole = true;
                    items.push_back(it);
                }
        }
        if (show_interior && glb_interior_ && glb_interior_->valid()) {
            render::DrawItem iit{glb_interior_.get(), body, 0};
            iit.far_whole = true;
            items.push_back(iit);
        }
        if (show_interior && glb_wheel_ && glb_wheel_->valid()) {
            float wheel_angle = motion ? motion->glb_steering_wheel : 0.0f;
            if (wheel_angle == 0.0f) {
                constexpr float kMaxRad = 2.3561945f; // 135 deg each way (270 deg lock-to-lock)
                if (s.steer != 0.0f) wheel_angle = std::clamp(-s.steer * kMaxRad, -kMaxRad, kMaxRad);
                else {
                    const float road_steer = 0.5f * (s.wheels[0].steer + s.wheels[1].steer);
                    if (road_steer != 0.0f) wheel_angle = std::clamp(-road_steer * 4.5f, -kMaxRad, kMaxRad);
                }
            }
            render::DrawItem wit{glb_wheel_.get(), body * glb_wheel_rest_ * render::rotate_z(wheel_angle), 0};
            wit.far_whole = true;
            items.push_back(wit);
        }
    }
    if (!link_parts_.empty()) {
        const std::vector<Mat4> frames = link_frames(s, spec_, links_);
        for (size_t k = 0; k < link_parts_.size() && k < frames.size(); ++k)
            if (link_parts_[k]) items.push_back({link_parts_[k].get(), body * frames[k], lod});
    }
    for (int w = 0; w < 4; ++w) {
        // The brake parts in the wheel's frame; the tire and the wheel turned and scaled in it, with
        // their turning pictures when the wheel turns fast enough.
        if (lod >= kWheelLevels && far_wheel_face_) break; // the far level draws its wheels itself
        if (gt3_file_) {
            bool parts = false;
            if (gt3_brakes_shown(s, w, eye, view, parts)) {
                // (behind a showroom rim, the parts moved in for it)
                const bool near = lod == 0 && showroom_wheels_[size_t(w)];
                const render::GpuModel* brake = near && showroom_brakes_[size_t(w)] ? showroom_brakes_[size_t(w)].get() : brakes_[size_t(w)].get();
                const render::GpuModel* hot = near && showroom_glows_[size_t(w)] ? showroom_glows_[size_t(w)].get() : glows_[size_t(w)].get();
                if (parts && brake) {
                    render::DrawItem it{brake, wheel_frame(s, spec_, w), 0};
                    it.in_order = true;
                    items.push_back(it);
                }
                if (const float fix = gt3r::brake_glow_fix(s.wheels[w].brake_heat, glow_gain_); fix > 0 && hot) {
                    render::DrawItem it{hot, wheel_frame(s, spec_, w) * render::rotate_x(-s.wheels[w].spin), 0};
                    it.tint = fix, it.no_fog = true;
                    items.push_back(it);
                }
            }
        } else if (brakes_[size_t(w)]) items.push_back({brakes_[size_t(w)].get(), wheel_frame(s, spec_, w), lod});
        if (const float glow = brake_glow(s.wheels[w].brake_heat); !gt3_file_ && glow > 0 && glows_[size_t(w)]) {
            render::DrawItem it{glows_[size_t(w)].get(), wheel_frame(s, spec_, w), lod};
            it.alpha = glow;
            items.push_back(it);
        }
        if (!wheels || !wheel_drawn_[size_t(w)]) continue;
        const bool turning = wheel_turning(s.wheels[w], step);
        const render::GpuModel* wheel = wheels_[size_t(w)][turning ? 1 : 0] ? wheels_[size_t(w)][turning ? 1 : 0].get() : wheels_[size_t(w)][0].get();
        // (The program's matrix at the wheel's callback is in the body's frame: taken into the course's around the body.)
        Mat4 m = wheel_matrix(s, spec_, w);
        if (wheel_program_[size_t(w)].m != Mat4{}.m) m = body * wheel_program_[size_t(w)] * render::inverse(body) * m;
        if (const render::GpuModel* near = showroom_wheels_[size_t(w)].get(); near && lod == 0) {
            // The showroom wheel, its turning shown by copies of it turned back over the last step's turn about its axle
            // (+x; the right wheels' frame turned half a turn about y, so their turn the other way).
            render::DrawItem it{near, m, 0};
            if (turning && !to_body) to_body = render::inverse(body);
            if (turning && !rim_hidden(occluder_, rim_discs_[size_t(w)], *to_body * m, to_body->transform_point(eye)))
                it.spin_turn = std::clamp(s.wheels[w].spin_rate * step * ((w & 1) ? -1.0f : 1.0f), -6.2831853f, 6.2831853f);
            items.push_back(it);
            // Its filter's mask, for the face towards the eye.
            const float eye_x = render::inverse(m).transform_point(eye).x;
            if (const auto& mask = spin_masks_[size_t(w)][eye_x < 0 ? 0 : 1]; it.spin_turn != 0 && mask) {
                render::DrawItem mi{mask.get(), m, 0};
                mi.spin_mask_shape = true;
                items.push_back(mi);
            }
            continue;
        }
        if (wheel) items.push_back({wheel, m, std::min(lod, kWheelLevels - 1)});
    }
}

bool rim_hidden(const gt3r::race::Occluder& body, const gt3r::race::RimDisc& disc, const Mat4& rim_to_body, const render::Vec3& eye) {
    if (body.empty() || !(disc.radius > 0)) return false;
    const auto seen = [&](float x, float r, float a) {
        return !body.segment_blocked(eye, rim_to_body.transform_point({x, r * std::cos(a), r * std::sin(a)}));
    };
    for (const float x : {disc.min_x, disc.max_x}) {
        if (seen(x, 0, 0)) return false;
        for (int k = 0; k < 12; ++k) {
            const float a = float(k) * (6.2831853f / 12);
            if (seen(x, 0.95f * disc.radius, a) || ((k & 1) == 0 && seen(x, 0.5f * disc.radius, a))) return false;
        }
    }
    return true;
}

void CarVisual::add_loose_wheel(std::vector<render::DrawItem>& items, int wheel, const Mat4& hub) const {
    const size_t w = size_t(wheel) & 3;
    if (!wheels_[w][0]) return;
    const float r = spec_.rim_radius[w / 2];
    items.push_back({wheels_[w][0].get(), hub * render::translate({-0.5f * spec_.tire_width[w / 2], 0, 0}) * render::scale({r, r, r}), 0});
}

void wheel_ground(const CarState& s, const float (&tire_radius)[2], const course::Runway* road, render::Vec3 (&out)[4]) {
    for (int w = 0; w < 4; ++w) {
        const render::Vec3 center = v3(s.wheels[w].center);
        out[w] = center - v3(s.up) * tire_radius[w / 2];
        // The game's shadow frame takes its tilts and height from the wheels' ground heights, not the tires: a wheel off
        // the ground leaves the shadow on the road (docs/formats/model.md, "A car in a race"). The simulation's own
        // heights where it gives them; else the road's under the tire.
        if (s.wheels[w].ground_given) out[w].y = s.wheels[w].ground;
        else if (float y; road && road->height_at(out[w].x, out[w].z, center.y, y)) out[w].y = y;
    }
}

bool CarVisual::road_mirror(const CarState& s, Mat4& out) const {
    render::Vec3 c[4], p{0, 0, 0};
    wheel_ground(s, spec_.tire_radius, road_, c);
    for (int w = 0; w < 4; ++w) p = p + c[w] * 0.25f;
    const render::Vec3 ahead = (c[0] + c[1]) - (c[2] + c[3]), side = (c[1] + c[3]) - (c[0] + c[2]);
    if (!(render::length(ahead) > 0.5f) || !(render::length(side) > 0.5f)) return false;
    const render::Vec3 n = render::normalize(render::cross(side, ahead));
    if (!(n.y > 0.3f)) return false;
    const float pn = render::dot(p, n), N[3] = {n.x, n.y, n.z};
    out = Mat4{};
    for (int r = 0; r < 3; ++r) {
        for (int k = 0; k < 3; ++k) out.at(r, k) = (r == k ? 1.0f : 0.0f) - 2.0f * N[r] * N[k];
        out.at(r, 3) = 2.0f * pn * N[r];
    }
    return true;
}

bool CarVisual::add_mirror_items(std::vector<render::DrawItem>& items, const CarState& s, const render::Vec3& eye, const Motion* motion) const {
    Mat4 m;
    if (!road_mirror(s, m)) return false;
    const size_t first = items.size();
    add_items(items, s, eye, 1.0f / 60, nullptr, true, motion, true, false);
    for (size_t i = first; i < items.size(); ++i) items[i].transform = m * items[i].transform;
    return true;
}

bool CarVisual::ground_matrix(const CarState& s, Mat4& out, float lift) const {
    // On the road under the car: the plane through the ground under the four wheels, lifted `lift`.
    render::Vec3 contact{0, 0, 0};
    render::Vec3 c[4];
    wheel_ground(s, spec_.tire_radius, road_, c);
    for (int w = 0; w < 4; ++w) contact = contact + c[w] * 0.25f;
    const render::Vec3 ahead = render::normalize((c[0] + c[1]) - (c[2] + c[3]));
    render::Vec3 side = render::normalize((c[1] + c[3]) - (c[0] + c[2]));
    const render::Vec3 normal = render::normalize(render::cross(side, ahead));
    if (!(render::length(ahead) > 0.5f) || !(render::length(side) > 0.5f) || !(normal.y > 0.2f)) return false;
    side = render::cross(ahead, normal);
    const render::Vec3 back = ahead * -1.0f;
    out = basis(side, normal, back, contact + normal * lift);
    return true;
}

void CarVisual::add_shadow_items(std::vector<render::DrawItem>& items, const CarState& s, const CarLight* light,
                                 const ShadowView* view) const {
    if (!shadow_[0] && !shadow_[1] && !shadow_[2]) return;
    const size_t first = items.size();
    Mat4 ground;
    if (!ground_matrix(s, ground, shadow_look_.lift)) return;
    const render::Vec3 side{ground.at(0, 0), ground.at(1, 0), ground.at(2, 0)}, back{ground.at(0, 2), ground.at(1, 2), ground.at(2, 2)};
    if (shadow_[0]) {
        // The body's shape flattened onto the road along the light: a point y above the road
        // lands `shear` x y away. (The model's y = 0 is the ride height above the road.)
        const float q = gt3_file_ ? 0.0f : (spec_.ride_height[0] + spec_.ride_height[1]) * 0.5f;
        auto cast = [&](const render::Vec3& shear, float alpha) {
            if (alpha < 0.01f) return;
            const float sx = render::dot(shear, side), sz = render::dot(shear, back);
            Mat4 flat;
            const float drop = shadow_look_.height_drop;
            flat.m = {1, 0, 0, 0, sx, -drop, sz, 0, 0, 0, 1, 0, sx * q, -drop * q, sz * q, 1};
            render::DrawItem it{shadow_[0].get(), ground * flat, 0};
            it.alpha = std::min(alpha, 1.0f);
            items.push_back(it);
        };
        if (light && light->lamps) {
            // The lamps' shadows, one away from each.
            for (const CarLight::Cast& k : light->casts) cast(k.shear, shadow_look_.alpha * shadow_look_.light_factor > 0 ? k.alpha / (shadow_look_.alpha * shadow_look_.light_factor) : k.alpha);
        } else cast(shadow_look_.shear, light ? light->shadow : 1.0f);
    }
    if (shadow_[1]) items.push_back({shadow_[1].get(), ground, 0});
    if (shadow_[2]) items.push_back({shadow_[2].get(), ground, 0});
    if (view && view->near > 0) {
        // The depth bias: scaled toward the eye, which leaves the picture as it is and brings the depth nearer. Drawn at
        // their place in the list, before the cars, which cover them where they stand in front of the shadow's depth.
        const float k = view->near / (view->near + kShadowDepthBias);
        const render::Vec3 o = view->eye * (1 - k);
        Mat4 pull;
        pull.m = {k, 0, 0, 0, 0, k, 0, 0, 0, 0, k, 0, o.x, o.y, o.z, 1};
        for (size_t i = first; i < items.size(); ++i) {
            items[i].transform = pull * items[i].transform;
            items[i].in_order = true;
        }
    }
}

// Judged: on the US disc's 807 race bodies every level has a quarter or more of level 0's triangles but the 1886
// Benz's farther two (level 1 draws nothing, level 2 its wheels alone: 256 of 4520).
bool draws_body(int triangles, int nearest) { return triangles > 0 && 10 * triangles >= nearest; }

int shown_level(int level, int levels, const bool* drawn, int drawn_count) {
    level = std::max(0, std::min(level, levels - 1));
    const int n = std::min(levels, drawn_count);
    for (int l = level; l < n; ++l)
        if (drawn[l]) return l;
    for (int l = std::min(level, n) - 1; l >= 0; --l)
        if (drawn[l]) return l;
    return level;
}

BodyLods body_lods(ByteSpan file) {
    BodyLods out;
    const car::CarFile c = car::CarFile::parse(file);
    const ByteSpan body = file.subspan(c.body);
    const ProgramWalk walk = walk_program(body);
    for (const ProgramWalk::Switch& w : walk.switches) out.switches.push_back(w);
    out.wheel_face = walk.wheel_face;
    const LodSwitch sw = lod_switch(body);
    out.has_switch = sw.at != 0;
    for (int i = 0; i < 3; ++i) out.centre[i] = sw.centre[i];
    out.size = sw.size, out.levels = sw.levels;
    const mdls::Scene sc = body_scene(false, 0);
    for (int k = 0; k < (sw.at ? std::min(sw.levels, 3) : 1); ++k) { // (the callback picks 0 .. 2)
        gt3r::gtm1::Options o = car_options();
        o.node = 0;
        o.run.lod = k;
        scene::Model m = mdls::build_model(body, o, sc, "lods");
        BodyLods::Level l;
        l.index = k;
        bool first = true;
        float lo[3] = {0, 0, 0}, hi[3] = {0, 0, 0};
        for (const scene::Mesh& mesh : m.meshes) {
            l.triangles += int(mesh.indices.size() / 3);
            for (u32 i : mesh.indices) {
                if (i >= mesh.vertices.size()) continue;
                for (int a = 0; a < 3; ++a) {
                    const float v = mesh.vertices[i].pos[a];
                    if (first || v < lo[a]) lo[a] = v;
                    if (first || v > hi[a]) hi[a] = v;
                }
                first = false;
            }
        }
        for (int a = 0; a < 3; ++a) l.extent[a] = hi[a] - lo[a];
        out.level.push_back(l);
    }
    for (BodyLods::Level& l : out.level) l.missing = !draws_body(l.triangles, out.level[0].triangles);
    return out;
}

} // namespace gt4r::race
