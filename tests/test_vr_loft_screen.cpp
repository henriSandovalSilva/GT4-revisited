// Unit tests for VR Loft thematic rooms (xr_loft_rooms) and spatial 2D screen manipulation (xr_screen_manip).

#include "test_framework.h"

#include "xr/xr_loft_rooms.h"
#include "xr/xr_screen_manip.h"

#include <cmath>

using namespace gt3r;
using namespace gt3r::xr;

TEST(vr_loft_themes_and_geometry) {
    const LoftTheme themes[kLoftThemeCount] = {
        LoftTheme::F1Garage,
        LoftTheme::GtShowroom,
        LoftTheme::ModernLoft,
        LoftTheme::DarkCinema,
    };

    for (LoftTheme theme : themes) {
        const LoftThemeInfo& info = loft_theme_info(theme);
        CHECK(info.id == theme);
        CHECK(info.key && info.key[0] != '\0');
        CHECK(info.name_pt && info.name_pt[0] != '\0');
        CHECK(info.name_en && info.name_en[0] != '\0');
        CHECK(parse_loft_theme(info.key) == theme);

        const scene::Model m = build_loft_room(theme);
        CHECK(m.meshes.size() == 1);
        const scene::Mesh& mesh = m.meshes[0];
        CHECK(!mesh.vertices.empty());
        CHECK(!mesh.indices.empty());
        CHECK(mesh.indices.size() % 3 == 0);
        const size_t tris = mesh.indices.size() / 3;
        // Rich AAA geometry while staying well within Quest 3 (Adreno 740) budget.
        CHECK(tris >= 250 && tris <= 4000);
        CHECK(mesh.primitives.size() >= 3 && mesh.primitives.size() <= 8);

        // Validate procedural textures.
        CHECK(!m.textures.empty());
        for (const scene::Texture& tex : m.textures) {
            CHECK(tex.width >= 32 && tex.height >= 32);
            CHECK(tex.rgba.size() == size_t(tex.width) * size_t(tex.height));
        }

        // Validate indices, finite positions, and normalized normals.
        for (u32 idx : mesh.indices) CHECK(idx < mesh.vertices.size());
        for (const scene::Vertex& v : mesh.vertices) {
            CHECK(std::isfinite(v.pos[0]) && std::isfinite(v.pos[1]) && std::isfinite(v.pos[2]));
            const float nlen = std::sqrt(v.normal[0] * v.normal[0] + v.normal[1] * v.normal[1] + v.normal[2] * v.normal[2]);
            CHECK(std::fabs(nlen - 1.0f) < 0.05f);
        }

        // Room bounds enclose seated player head (0, 0, 0) with floor at y = -1.25 m.
        CHECK(m.bounds_min[0] < -4.0f && m.bounds_max[0] > 4.0f);
        CHECK(m.bounds_min[1] <= -1.24f && m.bounds_max[1] > 2.5f);
        CHECK(m.bounds_min[2] < -5.0f && m.bounds_max[2] > 3.5f);

        // Lighting profile validity.
        const LoftLighting light = loft_room_lighting(theme);
        const float ldir = render::length(light.light_dir);
        CHECK(std::fabs(ldir - 1.0f) < 0.02f);
        CHECK(light.fill_count >= 1 && light.fill_count <= 3);
        CHECK(light.fog && light.fog_end > light.fog_start);
    }

    CHECK(parse_loft_theme("unknown_room", LoftTheme::DarkCinema) == LoftTheme::DarkCinema);
    CHECK(parse_loft_theme("SHOWROOM") == LoftTheme::GtShowroom);
    CHECK(parse_loft_theme("cinema") == LoftTheme::DarkCinema);
}

TEST(vr_screen_transform_curved_flat_and_ray_roundtrip) {
    const float aspect = 9.0f / 16.0f;

    // Toggling curved <-> flat or changing curvature keeps the screen center anchored at the exact same 3D point.
    ScreenTransform base;
    base.distance = 2.8f;
    base.width = 3.2f;
    base.offset_y = 0.25f;
    base.yaw = 0.42f;
    base.curved = false;
    render::Vec3 flat_center{}, flat_n{};
    base.surface_point(0.5f, 0.5f, aspect, flat_center, flat_n);

    for (float curv : {0.4f, 0.8f, 1.0f, 1.35f}) {
        ScreenTransform c = base;
        c.curved = true;
        c.curvature = curv;
        render::Vec3 curv_center{}, curv_n{};
        c.surface_point(0.5f, 0.5f, aspect, curv_center, curv_n);
        CHECK(render::length(curv_center - flat_center) < 1e-4f);
        CHECK(render::length(curv_n - flat_n) < 1e-4f);
        CHECK(c.central_angle() >= 0.1f && c.central_angle() <= 5.5f);
    }

    // Ray intersection round-trip on both curved and flat screens across interior and handle coordinates.
    const float samples[][2] = {{0.5f, 0.5f}, {0.15f, 0.25f}, {0.85f, 0.80f}, {0.50f, 1.06f}, {0.74f, 1.06f}};
    for (bool curved : {false, true}) {
        ScreenTransform st = base;
        st.curved = curved;
        st.curvature = 0.75f;
        const render::Vec3 origin{0.12f, -0.05f, 0.08f};
        for (const auto& uv : samples) {
            render::Vec3 pt{}, n{};
            st.surface_point(uv[0], uv[1], aspect, pt, n);
            const render::Vec3 dir = render::normalize(pt - origin);
            float hu = 0, hv = 0, ht = 0;
            CHECK(st.intersect_ray(origin, dir, aspect, hu, hv, ht));
            CHECK(ht > 0.5f);
            CHECK(std::fabs(hu - uv[0]) < 1e-3f);
            CHECK(std::fabs(hv - uv[1]) < 1e-3f);
        }
    }
}

TEST(vr_screen_manipulator_drag_resize_and_curve_toggle) {
    ScreenTransform st = ScreenTransform::defaults();
    ScreenManipulator manip;
    manip.reset(st);
    const float aspect = 9.0f / 16.0f;

    auto aim_at = [&](float u, float v) {
        render::Vec3 pt{}, n{};
        st.surface_point(u, v, aspect, pt, n);
        return render::normalize(pt);
    };

    // 1. Hit-zone classification never steals clicks inside [0, 1] x [0, 1].
    CHECK(ScreenManipulator::hit_zone(0.5f, 0.5f, true) == ScreenZone::Screen);
    CHECK(ScreenManipulator::hit_zone(0.01f, 0.01f, true) == ScreenZone::Screen);
    CHECK(ScreenManipulator::hit_zone(0.50f, 1.06f, true) == ScreenZone::MoveBar);
    CHECK(ScreenManipulator::hit_zone(0.74f, 1.06f, true) == ScreenZone::CurveToggle);
    CHECK(ScreenManipulator::hit_zone(0.25f, 1.06f, true) == ScreenZone::ResetPose);
    CHECK(ScreenManipulator::hit_zone(1.03f, 1.04f, true) == ScreenZone::CornerBR);
    CHECK(ScreenManipulator::hit_zone(-0.03f, -0.04f, true) == ScreenZone::CornerTL);

    // 2. Click CurveToggle -> toggles curved to flat immediately with haptic + dirty flag.
    ManipInput in{};
    in.live = true;
    in.allowed = true;
    in.aspect = aspect;
    in.cylinder_supported = true;
    in.aim_valid[1] = true;
    in.aim_pos[1] = {0, 0, 0};
    in.aim_dir[1] = aim_at(0.74f, 1.06f);
    in.trigger[1] = 0.0f;
    ManipOutput out = manip.update(in, 0.016f, st);
    CHECK(out.consuming_pointer);
    CHECK(out.haptic.active()); // hover tick

    in.trigger[1] = 0.9f;
    out = manip.update(in, 0.016f, st);
    CHECK(!st.curved);
    CHECK(out.settings_dirty);
    CHECK(out.haptic.active());

    // Release trigger
    in.trigger[1] = 0.0f;
    manip.update(in, 0.016f, st);

    // 3. Grab MoveBar with trigger, pan right & up, push distance with stick Y, then release.
    in.aim_dir[1] = aim_at(0.50f, 1.06f);
    manip.update(in, 0.016f, st);
    in.trigger[1] = 0.9f;
    out = manip.update(in, 0.016f, st);
    CHECK(manip.mode() == ManipMode::MoveBar);

    in.aim_dir[1] = render::normalize({0.35f, 0.15f, -0.92f});
    in.stick_y[1] = 1.0f;
    for (int i = 0; i < 20; ++i) out = manip.update(in, 0.016f, st);
    CHECK(std::fabs(st.yaw) > 0.15f);
    CHECK(st.offset_y > 0.10f);
    CHECK(st.distance > 2.65f);

    // Build 3D overlay during active drag and verify valid geometry + aim ray.
    const scene::Model overlay = build_screen_manip_overlay(out.visual);
    CHECK(overlay.meshes.size() == 1);
    CHECK(!overlay.meshes[0].indices.empty());
    CHECK(out.visual.show_ray);

    in.trigger[1] = 0.0f;
    in.stick_y[1] = 0.0f;
    out = manip.update(in, 0.016f, st);
    CHECK(manip.mode() == ManipMode::None);
    CHECK(out.settings_dirty);

    // 4. Two-hand grip spread scales width up.
    const float w_before = st.width;
    in.grip_valid[0] = in.grip_valid[1] = true;
    in.squeeze[0] = in.squeeze[1] = 0.9f;
    in.grip_pos[0] = {-0.20f, -0.2f, -0.3f};
    in.grip_pos[1] = {0.20f, -0.2f, -0.3f};
    manip.update(in, 0.016f, st);
    CHECK(manip.mode() == ManipMode::TwoHandScale);
    in.grip_pos[0] = {-0.32f, -0.2f, -0.3f};
    in.grip_pos[1] = {0.32f, -0.2f, -0.3f};
    for (int i = 0; i < 20; ++i) manip.update(in, 0.016f, st);
    CHECK(st.width > w_before + 0.5f);
}
