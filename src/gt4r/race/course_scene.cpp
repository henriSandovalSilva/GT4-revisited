#include "gt4r/race/course_scene.h"
#include "gt4r/race/gadget_bodies.h"
#include "gt4r/race/picture_scale.h"

#include "gt4r/formats/course/gltf_course.h"
#include "gt4r/formats/course/runway_gtrw.h"
#include "gt4r/formats/db/mod_courses.h"

#include "base/file.h"
#include "base/log.h"
#include "formats/model/coplanar_overlays.h"
#include "gt4r/formats/model/mdls.h"
#include "render/deferred_uploads.h"

#include <algorithm>
#include <cstring>
#include <system_error>

namespace gt4r::race {

namespace scene = gt3r::scene;

namespace {

// The backdrop's depth (docs/formats/course.md "The race view's frame" step 3): only the projection's depth term is
// multiplied by 100 (the engine's item depth scale, DrawItem::depth_scale), so its sheen's viewer and its reflections' camera
// stay at the camera.
void backdrop_depth(render::DrawItem& it) { it.depth_scale = 0.01f; }
float rd_float(ByteSpan d, size_t o) {
    const u32 v = gt3r::rd32(d, o);
    float f;
    std::memcpy(&f, &v, 4);
    return f;
}
} // namespace

std::unique_ptr<render::GpuModel> CourseScene::build(render::GpuContext& ctx, int slot, const std::string& label, bool keep,
                                                     bool sheen, scene::Model* out, AnimatedSet* animated, bool cluts) {
    const ByteSpan s = file_.section(data_, slot);
    const bool gtm1 = gt3r::has_magic(s, "GTM1"); // (Prologue's courses in Gran Turismo 3's table)
    if (!mdls::is_mdls(s) && !gtm1) return nullptr;
    // Scenery as the shared engine decodes its own: the programs' render state kept, cut-out
    // textures alpha tested, each packet's own texture for its environment pass, and the second
    // pass over the road and the fences (the sheen) weighted by the frame's alpha.
    mdls::Scene sc;
    sc.color_scale = stored_color_scale(color_scale_);
    const Bytes block = gtm1 ? Bytes(s.begin(), s.end()) : mdls::to_gtm1(s, nullptr, sc);
    if (gtm1) animated = nullptr;
    const gt3r::gtm1::Gtm1 g = gt3r::gtm1::Gtm1::parse(block);
    gt3r::gtm1::Options o;
    o.reflection = sheen;
    o.road_sheen = sheen;
    o.frame_alpha = sheen;
    o.course_env_maps = true;
    o.alpha_test = true;
    o.gs_state = true;
    use_node_fog(o);
    std::vector<gt3r::gtm1::ClutSet> clut_sets;
    if (cluts) o.clut_sets = &clut_sets;
    scene::Model m = gt3r::gtm1::build_model(g, o, label);
    o.clut_sets = nullptr;
    if (!gtm1) {
        // The reflecting shapes' strength: the course's (Env0 +0x34, and by the angle +0x34 x +0x30); no course's
        // program sets its own.
        const ByteSpan env = file_.section(data_, course::kSlotEnv);
        if (env.size() >= 0x38) {
            const float k[2] = {rd_float(env, 0x30), rd_float(env, 0x34)};
            for (scene::Mesh& mesh : m.meshes)
                for (scene::Primitive& p : mesh.primitives)
                    if (p.env_kind)
                        for (int i = 0; i < 3; ++i) p.env_c0[i] = k[1], p.env_c1[i] = k[1] * k[0];
        }
    }
    for (scene::Mesh& mesh : m.meshes) gt3r::gtm1::mark_coplanar_overlays(mesh);
    if (animated) {
        // The set's animated models are drawn apart, posed each frame; a set whose scripts do not
        // read stays whole and still.
        try {
            animated->models = AnimatedModels(s, stored_color_scale(color_scale_), o);
        } catch (const std::exception& e) {
            LOG_WARN("Course %s: its animated models stay still (%s)", label.c_str(), e.what());
            animated->models = {};
        }
        if (render::DeferredUploads* d = render::DeferredUploads::current()) d->add([animated] { animated->models.restart(); });
        const std::vector<u32> moving = animated->models.models();
        std::erase_if(m.meshes, [&](const scene::Mesh& mesh) { return mesh.node >= 0 && std::binary_search(moving.begin(), moving.end(), u32(mesh.node)); });
        if (!animated->models.empty()) {
            scene::Model holder = animated->models.textures();
            holder.name = label + "/animated";
            animated->textures = std::make_unique<render::GpuModel>(ctx, holder);
            animated->gpu = std::make_unique<render::GpuModel>(ctx, *animated->textures);
            animated->gpu->keep_geometry();
        }
    }
    std::unique_ptr<render::GpuModel> gpu;
    if (!m.meshes.empty()) gpu = std::make_unique<render::GpuModel>(ctx, m, keep);
    clut_animations_.add(gpu.get(), std::move(clut_sets));
    if (out) *out = std::move(m);
    return gpu;
}

CourseScene::CourseScene(render::GpuContext& ctx, ByteSpan course_file, const std::string& name, int section)
    : data_(course_file.begin(), course_file.end()), file_(course::CourseFile::parse(data_)) {
    const ByteSpan env = file_.section(data_, course::kSlotEnv);
    env_ = gt3r::race::SunParams::from_env0(env);
    color_scale_ = course::scenery_color_scale(env);
    scenery_fix_ = course::scenery_multiply_fix(env);
    if (std::optional<course::Runway> road = course::course_road(file_, data_)) road_ = std::move(*road); // (RNW4, or Prologue's GTRW)

    scene::Model scenery;
    scenery_ = build(ctx, course::kSlotWorld, name + "/scenery", true, true, &scenery, &animated_, true);
    if (!scenery_) throw FormatError("The course has no scenery.");
    stats_.models = scenery.meshes.size();
    stats_.textures = scenery.textures.size();
    {
        // What a car's sides reflect without a reflection picture: the scenery's mean color.
        double acc[3] = {}, n = 0;
        for (const scene::Mesh& m : scenery.meshes)
            for (const scene::Primitive& p : m.primitives) {
                stats_.triangles += p.index_count / 3;
                if (p.texture < 0 || p.index_count == 0) continue;
                const scene::Texture& t = scenery.textures[size_t(p.texture)];
                if (t.rgba.empty()) continue;
                const scene::Vertex& v = m.vertices[m.indices[p.first_index]];
                const u32 tc = t.rgba[t.rgba.size() / 2];
                const double vs = (p.flags & scene::kVertexColor2x) ? 1.0 / 128.0 : 1.0 / 255.0;
                for (int k = 0; k < 3; ++k)
                    acc[k] += double(p.index_count) * (double((tc >> (8 * k)) & 0xFF) / 255.0) * std::min(1.0, double((v.color >> (8 * k)) & 0xFF) * vs);
                n += double(p.index_count);
            }
        if (n > 0)
            for (int k = 0; k < 3; ++k) ground_[k] = float(acc[k] / n);
    }
    occluder_.add(scenery);
    scenery = {};

    scene::Model backdrop;
    backdrop_ = build(ctx, course::kSlotFar, name + "/backdrop", true, true, &backdrop, nullptr, true);
    occluder_.add(backdrop);
    try {
        occluder_job_ = std::async(std::launch::async, [this] { occluder_.build(); });
    } catch (const std::system_error&) {
        occluder_.build(); // (no thread to be had)
    }

    scene::Model sky;
    sky_ = build(ctx, course::kSlotSky, name + "/sky", false, false, &sky, &animated_sky_, true);
    if (sky_ || animated_sky_.gpu) {
        auto mean_rows = [&](float out[3], bool lower) {
            double acc[3] = {}, n = 0;
            for (const scene::Texture& t : sky.textures) {
                if (t.rgba.size() < size_t(t.width) * t.height) continue;
                for (u32 y = lower ? t.height / 2 : 0; y < (lower ? t.height : t.height / 2); ++y)
                    for (u32 x = 0; x < t.width; ++x) {
                        const u32 c = t.rgba[size_t(y) * t.width + x];
                        for (int k = 0; k < 3; ++k) acc[k] += double((c >> (8 * k)) & 0xFF) / 255.0;
                        n += 1;
                    }
            }
            if (n > 0)
                for (int k = 0; k < 3; ++k) out[k] = float(acc[k] / n);
        };
        mean_rows(horizon_, true);
        mean_rows(sky_rgb_, false);
    }
    mirror_sky_ = build(ctx, course::kSlotMirrorSky, name + "/mirror_sky", false, false);
    after_ = build(ctx, course::kSlotAfter, name + "/after", false, false);
    // The cones and boards: their kinds' shapes, drawn where the road file puts them.
    try {
        ByteSpan road = file_.section(data_, course::kSlotRunway);
        if (road.empty()) road = file_.section(data_, course::kSlotRoadGtrw); // (Prologue's)
        gadgets_ = Gadgets::parse(file_.section(data_, course::kSlotGadgets), road, section);
        if (!gadgets_.models.empty() && !gadgets_.placements.empty() && mdls::is_mdls(gadgets_.models)) {
            mdls::Scene sc;
            sc.color_scale = stored_color_scale(color_scale_);
            const Bytes block = mdls::to_gtm1(gadgets_.models, nullptr, sc); // (the parsed set points into it)
            const gt3r::gtm1::Gtm1 g = gt3r::gtm1::Gtm1::parse(block);
            gt3r::gtm1::Options o;
            o.alpha_test = true;
            o.gs_state = true;
            use_node_fog(o);
            scene::Model m = gt3r::gtm1::build_model(g, o, name + "/gadgets");
            std::string nodes;
            for (const scene::Mesh& mesh : m.meshes) nodes += " " + std::to_string(mesh.node);
            LOG_INFO("Course %s: %zu cones and boards of %zu kinds (%zu the section's); shapes of models%s", name.c_str(), gadgets_.placements.size(), gadgets_.kinds.size(),
                     gadgets_.placements.size() - gadgets_.section_from, nodes.c_str());
            if (!m.meshes.empty()) gadget_model_ = std::make_unique<render::GpuModel>(ctx, m);
            for (const Gadgets::Kind& k : gadgets_.kinds) gadget_nodes_.push_back({u16(2 * k.index)}), gadget_shadow_nodes_.push_back({u16(2 * k.index + 1)});
        }
    } catch (const std::exception& e) {
        LOG_WARN("Course %s: no cones and boards (%s)", name.c_str(), e.what());
        gadgets_ = {};
    }
    env_scenery_ = build(ctx, course::kSlotEnvironment, name + "/env", false, false, nullptr, nullptr, true);
    env_sky_ = build(ctx, course::kSlotEnvSky, name + "/env_sky", false, false);

    vis_[size_t(View::Race)] = gt3r::course::Visibility::parse(file_.section(data_, course::kSlotWorldVis));
    vis_[size_t(View::Mirror)] = gt3r::course::Visibility::parse(file_.section(data_, course::kSlotWorldVis + 1));
    // (The race view's and its mirror's lists where a course has none for the halves.)
    const auto lists = [&](int slot, View otherwise) {
        const ByteSpan s = file_.section(data_, slot);
        return gt3r::course::Visibility::parse(s.empty() ? file_.section(data_, otherwise == View::Race ? course::kSlotWorldVis : course::kSlotWorldVis + 1) : s);
    };
    vis_[size_t(View::Half)] = lists(course::kSlotWorldVis + 2, View::Race);
    vis_[size_t(View::HalfMirror)] = lists(course::kSlotWorldVis + 5, View::Mirror);
    vis_[size_t(View::Photo)] = gt3r::course::Visibility::parse(file_.section(data_, course::kSlotPhotoVis));
    env_vis_ = gt3r::course::Visibility::parse(file_.section(data_, course::kSlotEnvironment + 1));

    // The road reflection: the scenery stored mirrored below the road (slot 9) and the road as its
    // mask (slot 13), handed to the shared engine's pass as a course file of its own layout (48
    // offsets; the sets converted, the lists as they are).
    if (mdls::is_mdls(file_.section(data_, course::kSlotReflection))) {
        try {
            mdls::Scene sc;
            sc.color_scale = stored_color_scale(color_scale_);
            Bytes out(48 * 4, 0);
            auto put = [&](int slot, ByteSpan bytes) {
                if (bytes.empty()) return;
                while (out.size() & 15) out.push_back(0);
                const u32 at = u32(out.size());
                std::memcpy(out.data() + size_t(slot) * 4, &at, 4);
                out.insert(out.end(), bytes.begin(), bytes.end());
            };
            put(course::kSlotReflection, mdls::to_gtm1(file_.section(data_, course::kSlotReflection), nullptr, sc));
            put(course::kSlotReflection + 1, file_.section(data_, course::kSlotReflection + 1));
            if (mdls::is_mdls(file_.section(data_, course::kSlotReflectionMask))) {
                put(course::kSlotReflectionMask, mdls::to_gtm1(file_.section(data_, course::kSlotReflectionMask), nullptr, sc));
                put(course::kSlotReflectionMask + 1, file_.section(data_, course::kSlotReflectionMask + 1));
            }
            reflection_course_ = std::move(out);
            reflection_sky_ = build(ctx, course::kSlotSkyReflection, name + "/reflection_sky", false, false);
            if (env.size() >= 0xC20) {
                float v[4];
                std::memcpy(v, env.data() + 0xC10, 16);
                // (One strength for the three channels: the colors are near white.)
                const float gain = (v[0] + v[1] + v[2]) / 3 * v[3];
                reflection_gain_ = gain > 0 && gain <= 4 ? gain : 1.0f;
            }
        } catch (const std::exception& e) {
            LOG_WARN("Course %s: no road reflection (%s)", name.c_str(), e.what());
            reflection_course_.clear();
        }
    }

    // The lights of the course's own lit shapes: the environment's scene lights.
    if (env_.has_env) {
        env_.course_lights(lights_);
        // (A light color a hair below 0 (Togakushi Kogen's blue, -9e-7) is 0 in the program's whole numbers, rounded
        // toward 0; the shared renderer's, rounded down, would be 255.)
        for (auto& color : lights_.specular)
            for (float& c : color)
                if (c < 0 && c > -1e-3f) c = 0;
        has_lights_ = true;
    }
    LOG_INFO("Course %s: %zu scenery models, %zu triangles, %zu textures; far %.0f m, fog %.0f / %.2f, color scale %.2f", name.c_str(),
             stats_.models, stats_.triangles, stats_.textures, env_.far_clip, env_.fog_a, env_.fog_b, color_scale_);
    if (env_.has_env && env_.grade)
        LOG_INFO("Course %s: its own grade, gammas %.3f %.3f %.3f, black %.3f, white %.3f, saturation %.3f", name.c_str(), env_.grade_g[0],
                 env_.grade_g[1], env_.grade_g[2], env_.grade_black, env_.grade_white, env_.saturation);
}

CourseScene::CourseScene(render::GpuContext& ctx, const db::ModCourseDef& mod_course, const std::string& name)
    : custom_(true) {
    const std::optional<Bytes> glb = gt3r::read_host_file(mod_course.glb_path);
    if (!glb) throw FormatError("Cannot read custom course model: " + mod_course.glb_path);
    course::GltfCourse gc = course::load_gltf_course(*glb, mod_course, name);
    road_ = std::move(gc.road);
    custom_env0_ = std::move(gc.env0);
    ai_data_ = std::move(gc.ai_data);
    env_ = gc.env;
    color_scale_ = 1.0f;
    scenery_fix_ = 128;

    int coplanar_marked = 0;
    for (scene::Mesh& mesh : gc.scenery.meshes) coplanar_marked += gt3r::gtm1::mark_coplanar_overlays(mesh);

    stats_.models = gc.scenery.meshes.size();
    stats_.textures = gc.scenery.textures.size();
    for (const scene::Mesh& m : gc.scenery.meshes)
        for (const scene::Primitive& p : m.primitives) stats_.triangles += p.index_count / 3;

    scenery_ = std::make_unique<render::GpuModel>(ctx, gc.scenery, false);
    occluder_.add(gc.scenery);
    gc.scenery = {};
    try {
        occluder_job_ = std::async(std::launch::async, [this] { occluder_.build(); });
    } catch (const std::system_error&) {
        occluder_.build();
    }

    if (!gc.sky.meshes.empty()) sky_ = std::make_unique<render::GpuModel>(ctx, gc.sky, false);
    for (int k = 0; k < 3; ++k) {
        sky_rgb_[k] = mod_course.sky_color[size_t(k)];
        horizon_[k] = mod_course.horizon_color[size_t(k)];
        ground_[k] = mod_course.ground_color[size_t(k)];
    }

    if (env_.has_env) {
        env_.course_lights(lights_);
        has_lights_ = true;
    }
    LOG_INFO("Custom course %s: %zu scenery nodes, %zu triangles, %zu textures, %d coplanar overlays; far %.0f m",
             name.c_str(), stats_.models, stats_.triangles, stats_.textures, coplanar_marked, env_.far_clip);
}

CourseScene::~CourseScene() = default;

ByteSpan CourseScene::section(int slot) const {
    if (custom_) return slot == course::kSlotEnv ? ByteSpan(custom_env0_) : ByteSpan{};
    return file_.section(data_, slot);
}

void CourseScene::restart_animations() { animated_.models.restart(), animated_sky_.models.restart(); }
void CourseScene::animate(float seconds, std::span<const CarState> cars) { animated_.models.tick(seconds, cars), animated_sky_.models.tick(seconds, cars); }
void CourseScene::restart_colors(float countdown) { clut_animations_.restart(countdown); }
void CourseScene::animate_colors(float seconds) { clut_animations_.animate(seconds); }
CourseScene::AnimationState CourseScene::animation_state() const {
    return {animated_.models.saved(), animated_sky_.models.saved(), clut_animations_.state()};
}
void CourseScene::set_animation_state(const AnimationState& s) {
    animated_.models.restore(s.scenery), animated_sky_.models.restore(s.sky), clut_animations_.set_state(s.colors);
}
void CourseScene::upload_animations(std::span<const CarState> cars) {
    clut_animations_.upload();
    if (animated_.gpu) {
        // Posed now; shaped and uploaded as the frame's views ask for them (add_items).
        animated_.models.pose(cars);
        animated_.made.assign(animated_.made.size(), 0), animated_.all = false;
    }
    if (animated_sky_.gpu) animated_sky_.gpu->update_geometry(animated_sky_.models.meshes(cars));
}

void CourseScene::make_animated(const std::vector<u16>* nodes) const {
    AnimatedSet& a = animated_;
    if (!a.gpu || a.all) return;
    bool more = false;
    if (!nodes) more = a.all = true;
    else
        for (u16 n : *nodes) {
            if (n >= a.made.size()) a.made.resize(size_t(n) + 1, 0);
            if (!a.made[n]) a.made[n] = 1, more = true;
        }
    if (!more) return;
    a.meshes.clear();
    a.models.build(a.meshes, a.all ? std::span<const u8>{} : std::span<const u8>(a.made));
    a.gpu->update_geometry(a.meshes);
}

void CourseScene::add_items(std::vector<render::DrawItem>& items, const render::Vec3& eye, View view,
                            const gt3r::race::SceneryFade* fade) const {
    const render::ItemLights* lights = has_lights_ ? &lights_ : nullptr;
    const bool mirror = view == View::Mirror || view == View::HalfMirror;
    // The sky is drawn round the camera with the view's translation taken off.
    const render::GpuModel* sky = mirror && mirror_sky_ ? mirror_sky_.get() : sky_.get();
    const render::GpuModel* planes = !(mirror && mirror_sky_) && animated_sky_.gpu && animated_sky_.gpu->valid() ? animated_sky_.gpu.get() : nullptr;
    for (const render::GpuModel* model : {sky, planes}) {
        if (!model) continue;
        // With its own depth (the dome's flat top lies behind its upper ring and must not cover
        // it), cleared after it; no fog. Custom .glb skies (procedural or SKY_*) are drawn as
        // background items scaled to fit inside even the split-screen mirror frustum (far = 60 m).
        render::Mat4 xform = render::translate(eye);
        if (custom_ && model == sky) {
            float max_extent = 0.0f;
            for (const render::GpuModel::MeshInfo& m : model->meshes())
                max_extent = std::max(max_extent, render::length(m.center) + m.radius);
            if (max_extent > 30.0f) {
                const float s = 30.0f / max_extent;
                xform = xform * render::scale({s, s, s});
            }
        }
        render::DrawItem it{model, xform, 0};
        if (custom_ && model == sky) {
            it.background = true;
        } else {
            it.in_order = true;
            it.in_order_join = model == planes && sky;
            it.depth_reset = model == planes || !planes;
        }
        it.no_fog = true;
        it.draw_distance = 0;
        it.lights = lights;
        items.push_back(it);
    }
    if (backdrop_ && !mirror) {
        render::DrawItem it{backdrop_.get(), {}, 0};
        it.draw_distance = 0;
        it.lights = lights;
        it.sphere_map = true;
        // Its depth is that of a point a hundred times nearer, so its far plane lies a hundred
        // times as far as the scenery's; the depth is cleared after it.
        backdrop_depth(it);
        it.frame_alpha = true;
        it.guard_band = true;
        it.in_order = true;
        it.depth_reset = true;
        items.push_back(it);
    }
    const std::vector<u16>* nodes = fade ? fade->solid() : visible_nodes(eye, view);
    {
        render::DrawItem it{scenery_.get(), {}, 0};
        it.nodes = nodes;   // the list's models in its order
        it.in_order = !custom_; // (in file order without a list; custom .glb sorts opaque front-to-back)
        it.frame_alpha = !custom_;
        it.lights = lights;
        it.sphere_map = true;
        it.guard_band = !custom_;
        items.push_back(it);
        // The animated models with the scenery they were taken from.
        make_animated(nodes);
        if (animated_.gpu && animated_.gpu->valid()) {
            it.model = animated_.gpu.get();
            it.in_order_join = true;
            items.push_back(it);
        }
    }
    // The cones and boards near the camera (lit by the course's lights, 🔎 scene light 0 in the
    // program), each kind's shape at its place and turn.
    if (gadget_model_ && !mirror)
        for (size_t g = 0; g < gadgets_.placements.size(); ++g) {
            const Gadgets::Placement& p = gadgets_.placements[g];
            if (p.kind < 0 || size_t(p.kind) >= gadget_nodes_.size()) continue;
            // Where the cars have left it, or at its place.
            const GadgetBodies::Body* body = gadget_bodies_ && g < gadget_bodies_->bodies().size() ? &gadget_bodies_->bodies()[g] : nullptr;
            if (body && body->removed) continue;
            const course::Vec3 pos = body ? body->pos : p.position;
            const float dx = pos.x - eye.x, dy = pos.y - eye.y, dz = pos.z - eye.z;
            if (dx * dx + dy * dy + dz * dz > 400.0f * 400.0f) continue;
            const std::array<float, 9> r = body ? body->rot : Gadgets::rotation(p.angles);
            render::Mat4 at;
            for (int i = 0; i < 3; ++i)
                for (int j = 0; j < 3; ++j) at.at(i, j) = r[size_t(i * 3 + j)];
            at.at(0, 3) = pos.x, at.at(1, 3) = pos.y, at.at(2, 3) = pos.z;
            // The light on the road under it, and the road's plane there (0x3E29F8).
            if (gadget_light_.size() != gadgets_.placements.size()) gadget_light_.assign(gadgets_.placements.size(), {});
            GadgetLight& l = gadget_light_[g];
            if (!l.known || l.at.x != pos.x || l.at.y != pos.y || l.at.z != pos.z) {
                l.known = true, l.at = pos;
                road_.light_at(pos.x, pos.z, pos.y + 1.0f, l.sun, l.sky);
                float y;
                int tri = -1;
                l.plane = {0, 1, 0, -pos.y};
                if (road_.height_at(pos.x, pos.z, pos.y + 1.0f, y, &tri) && tri >= 0) {
                    const auto v3 = [&](int k) { const auto& q = road_.vertices[road_.triangles[size_t(tri)].v[size_t(k)]].pos; return render::Vec3{q.x, q.y, q.z}; };
                    const render::Vec3 a = v3(0);
                    render::Vec3 n = render::normalize(render::cross(v3(1) - a, v3(2) - a));
                    if (n.y < 0) n = n * -1.0f;
                    if (n.y > 0.2f) l.plane = {n.x, n.y, n.z, -render::dot(n, a)};
                }
                // (A cone that stands above the road file's surface, Tsukuba's pit lane: on the level it stands on.)
                float low = 0;
                for (const Gadgets::Kind& k : gadgets_.kinds)
                    if (k.index == p.kind)
                        for (const course::Vec3& h : k.hull) low = std::min(low, h.y);
                if (l.plane[0] * pos.x + l.plane[1] * (pos.y + low) + l.plane[2] * pos.z + l.plane[3] > 0.3f) l.plane = {0, 1, 0, -(pos.y + low)};
            }
            if (env_.has_shadow && size_t(p.kind) < gadget_shadow_nodes_.size()) {
                // Its shadow: the kind's second model thrown onto the road's plane along the light (0x3E4968), as strong as the
                // light there makes it (0x3983E0).
                constexpr float kRad = 3.14159265f / 180;
                const float el = -env_.shadow_elev * kRad, az = -env_.shadow_az * kRad;
                const render::Vec3 L{std::sin(az) * std::cos(el) * env_.shadow_len, -1, std::cos(az) * std::cos(el) * env_.shadow_len};
                const float nl = l.plane[0] * L.x + l.plane[1] * L.y + l.plane[2] * L.z;
                if (nl < -0.05f) {
                    // p - L (n . p + d) / (n . L)
                    render::Mat4 flat;
                    const float Lv[3] = {L.x, L.y, L.z};
                    for (int i = 0; i < 3; ++i) {
                        for (int j = 0; j < 3; ++j) flat.at(i, j) = (i == j ? 1.0f : 0.0f) - Lv[i] * l.plane[size_t(j)] / nl;
                        flat.at(i, 3) = -Lv[i] * l.plane[3] / nl;
                    }
                    flat.at(1, 3) += 0.005f;
                    render::DrawItem sh{gadget_model_.get(), flat * at, 0};
                    sh.nodes = &gadget_shadow_nodes_[size_t(p.kind)];
                    sh.alpha = std::min(env_.shadow_factor(l.sun, l.sky) / std::max(color_scale_, 1.0f), 1.0f);
                    items.push_back(sh);
                }
            }
            render::DrawItem it{gadget_model_.get(), at, 0};
            it.nodes = &gadget_nodes_[size_t(p.kind)];
            it.lights = lights;
            if (env_.car_light_mask)
                for (int k = 0; k < 3; ++k) it.light_scale[k] = env_.light_scale(l.sun, l.sky)[size_t(k)];
            items.push_back(it);
        }
    if (fade)
        for (const gt3r::race::SceneryFade::Group& g : fade->faded()) {
            if (g.nodes.empty()) continue;
            render::DrawItem it{scenery_.get(), {}, 0};
            it.nodes = &g.nodes;
            it.fade = g.weight;
            it.in_order = it.in_order_join = !custom_;
            it.frame_alpha = !custom_;
            it.lights = lights;
            it.sphere_map = true;
            it.guard_band = !custom_;
            items.push_back(it);
        }
}

void CourseScene::add_reflection_sky_items(std::vector<render::DrawItem>& items, const render::Vec3& eye) const {
    if (!reflection_sky_) return;
    render::DrawItem it{reflection_sky_.get(), render::translate(eye), 0};
    it.background = true;
    items.push_back(it);
}

void CourseScene::add_after_items(std::vector<render::DrawItem>& items) const {
    if (!after_) return;
    render::DrawItem it{after_.get(), {}, 0};
    it.lights = has_lights_ ? &lights_ : nullptr;
    it.sphere_map = true;
    items.push_back(it);
}

bool CourseScene::add_env_items(std::vector<render::DrawItem>& items, const render::Vec3& eye, const render::Mat4& sky_rotation) const {
    if (!env_scenery_ && !env_sky_) return false;
    if (env_sky_) {
        render::DrawItem it{env_sky_.get(), render::translate(eye) * sky_rotation, 0};
        it.background = true;
        items.push_back(it);
    }
    if (env_scenery_) {
        render::DrawItem it{env_scenery_.get(), {}, 0};
        it.nodes = env_vis_.visible(eye.x, eye.y, eye.z);
        it.in_order = true;
        it.sphere_map = true;
        items.push_back(it);
    }
    return true;
}

} // namespace gt4r::race
