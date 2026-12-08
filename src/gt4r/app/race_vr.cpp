// The race in a VR headset (race_vr.h). The headset's seated space (its origin at the player's head when centred, -z ahead, y up)
// is placed in the course at the race camera's eye: in the in-car view with the car's attitude (or its heading alone, [vr]
// level_horizon) and the seat moved from there by [vr] seat_side, seat_forward and seat_height; on the car's body the same
// without the seat; in the chase views level, along the camera's lagged heading. Each eye is that place times the eye's tracked
// pose, with its own off-centre lens.

#include "gt4r/app/race_vr.h"

#if GT3R_XR

#include "gt4r/race/vr_seat.h"

#include <algorithm>
#include <cmath>

namespace gt4r::vr {

namespace render = gt3r::render;

namespace {

struct GForceState {
    bool valid = false;
    race::VrSeat last_seat = race::VrSeat::Chase;
    Uint64 last_ns = 0;
    float last_speed = 0.0f;
    render::Vec3 last_pos{};
    float ema_long = 0.0f; // m/s^2
    float ema_lat = 0.0f;  // m/s^2
};

GForceState g_gforce;

} // namespace

bool head_looks(App& app) {
    const gt3r::xr::Session* x = app.xr();
    return x && x->settings().stereo;
}

bool race_eyes(App& app, const race::ViewPose& flat, race::VrSeat seat, const race::CarState& car, bool look_back, std::optional<float> driver_x, RaceEyes& out,
               const race::CarVisual::ModCockpit* cockpit, std::optional<gt3r::render::Vec3> body_origin) {
    gt3r::xr::Session* x = app.xr();
    if (!x || !x->settings().stereo || !x->eyes_valid()) return false;
    const gt3r::xr::Settings& st = x->settings();
    // The seated space's place in the course; the in-car view's seat from the car's camera point on its centre line ([vr]
    // seat_side = center), to its left or right, or the car's driver's: its figure's seat (or a mod car's [cockpit] seat).
    race::VrSeatOptions place;
    place.level_horizon = st.level_horizon;
    if (cockpit && cockpit->seat) {
        const bool use_car_x = (st.seat_side == gt3r::xr::SeatSide::Car) ||
                               (st.seat_side == gt3r::xr::SeatSide::Center && cockpit->has_interior);
        const float seat_x = use_car_x ? (*cockpit->seat)[0] : st.seat(0).x;
        place.seat = render::Vec3{seat_x, (*cockpit->seat)[1] + st.seat_height, (*cockpit->seat)[2] - st.seat_forward};
        if (cockpit->seat_in_body_frame)
            place.seat_origin = body_origin.value_or(render::Vec3{car.position.x, car.position.y, car.position.z});
    } else {
        place.seat = st.seat(0);
        if (st.seat_side == gt3r::xr::SeatSide::Car && driver_x) place.seat.x = *driver_x;
    }

    // Subtle G-force camera motion (VrSeat::InCar only, 120 ms EMA, reset on camera/car change).
    // With gforce_camera == 0.0, horizon stays 100% locked.
    {
        const Uint64 now_ns = App::frame_time_ns();
        const render::Vec3 cur_pos{car.position.x, car.position.y, car.position.z};
        const float dt = (g_gforce.valid && now_ns > g_gforce.last_ns) ? float(double(now_ns - g_gforce.last_ns) / 1e9) : 0.0f;
        const float jump = g_gforce.valid ? render::length(cur_pos - g_gforce.last_pos) : 0.0f;
        const float strength = std::isfinite(st.gforce_camera) ? std::clamp(st.gforce_camera, 0.0f, 1.0f) : 0.0f;
        if (!g_gforce.valid || g_gforce.last_seat != seat || seat != race::VrSeat::InCar || dt <= 0.0f || dt > 0.25f ||
            jump > 25.0f || strength <= 0.001f) {
            g_gforce.ema_long = 0.0f;
            g_gforce.ema_lat = 0.0f;
        } else {
            const float raw_long = std::clamp((car.speed - g_gforce.last_speed) / std::max(dt, 0.004f), -25.0f, 25.0f);
            const float raw_lat = std::isfinite(car.accel_side) ? std::clamp(car.accel_side, -25.0f, 25.0f) : 0.0f;
            const float alpha = 1.0f - std::exp(-dt / 0.120f);
            g_gforce.ema_long += (raw_long - g_gforce.ema_long) * alpha;
            g_gforce.ema_lat += (raw_lat - g_gforce.ema_lat) * alpha;
            const float nl = std::clamp(g_gforce.ema_long / 12.0f, -1.0f, 1.0f) * strength;
            const float ns = std::clamp(g_gforce.ema_lat / 12.0f, -1.0f, 1.0f) * strength;
            constexpr float kDeg = 3.14159265f / 180.0f;
            place.gforce_pitch = std::clamp(nl * 2.5f * kDeg, -2.5f * kDeg, 2.5f * kDeg);
            place.gforce_roll = std::clamp(ns * 3.0f * kDeg, -3.0f * kDeg, 3.0f * kDeg);
            place.gforce_shift = {std::clamp(-ns * 0.025f, -0.025f, 0.025f), 0.0f, std::clamp(nl * 0.035f, -0.035f, 0.035f)};
        }
        g_gforce.valid = true;
        g_gforce.last_seat = seat;
        g_gforce.last_ns = now_ns;
        g_gforce.last_speed = car.speed;
        g_gforce.last_pos = cur_pos;
    }

    const render::Mat4 base = race::vr_seat_place(flat, seat, car, look_back, place);

    const render::Mat4 head = base * x->head().matrix();
    out.head = flat;
    out.head.eye = head.transform_point({0, 0, 0});
    out.head.view = render::inverse(head);
    const gt3r::xr::Eye& e0 = x->eye(0);
    // (ViewPose::fov is across a 4:3 picture's width: the one whose height is the eyes'.)
    const float half_tall = std::max((e0.tan_up - e0.tan_down) * 0.5f, 0.05f);
    out.head.fov = 2 * std::atan(half_tall / 0.75f);
    out.reflection_view = flat.view;
    out.own_car = seat == race::VrSeat::InCar && (st.show_car || (cockpit && cockpit->has_interior));
    out.hide_driver = out.own_car || (seat == race::VrSeat::InCar && cockpit && cockpit->hide_driver_in_vr);
    for (int i = 0; i < 2; ++i) {
        const gt3r::xr::Eye& e = x->eye(i);
        const render::Mat4 world = base * e.pose.matrix();
        RaceWorld::Eye& o = out.eyes[size_t(i)];
        o.view = render::inverse(world);
        o.eye = world.transform_point({0, 0, 0});
        o.frustum = {e.tan_left, e.tan_right, e.tan_down, e.tan_up};
        o.canvas = e.canvas, o.w = e.width, o.h = e.height;
    }
    return true;
}

void race_panel(App& app, Ui& ui) {
    gt3r::xr::Session* x = app.xr();
    if (!x) return;
    SDL_Renderer* r = ui.renderer();
    SDL_Texture* target = x->hud_canvas();
    const bool separate_hud = target != x->canvas();
    int lw = 0, lh = 0;
    SDL_RendererLogicalPresentation mode = SDL_LOGICAL_PRESENTATION_DISABLED;
    if (separate_hud) {
        // SDL3 stores logical presentation per render target; read it from the main
        // canvas configured by App::layout_ui() rather than the last eye render target.
        SDL_SetRenderTarget(r, x->canvas());
        SDL_GetRenderLogicalPresentation(r, &lw, &lh, &mode);
        if (lw <= 0 || lh <= 0 || mode == SDL_LOGICAL_PRESENTATION_DISABLED) {
            lw = int(std::lround(ui.width()));
            lh = int(std::lround(ui.height()));
            mode = SDL_LOGICAL_PRESENTATION_LETTERBOX;
        }
    }
    SDL_SetRenderTarget(r, target);
    if (separate_hud && lw > 0 && lh > 0 && mode != SDL_LOGICAL_PRESENTATION_DISABLED) {
        int cur_w = 0, cur_h = 0;
        SDL_RendererLogicalPresentation cur_mode = SDL_LOGICAL_PRESENTATION_DISABLED;
        SDL_GetRenderLogicalPresentation(r, &cur_w, &cur_h, &cur_mode);
        if (cur_w != lw || cur_h != lh || cur_mode != mode)
            SDL_SetRenderLogicalPresentation(r, lw, lh, mode);
    }
    SDL_SetRenderDrawColor(r, 0, 0, 0, 0);
    SDL_RenderClear(r);
    x->submit_stereo(separate_hud);
}

} // namespace gt4r::vr

#endif // GT3R_XR
