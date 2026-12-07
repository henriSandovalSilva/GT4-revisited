// Settings > VR & Display in a VR headset's build (settings_vr.h): one-click AAA graphics profile at the top,
// followed by clean scannable sections (HUD & Time Trial, Cockpit & Comfort, Advanced) preserving every raw control.

#include "gt4r/app/settings_vr.h"
#include "gt4r/app/ui_lang.h"

#if GT3R_XR

#include "base/config.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <iterator>
#include <optional>
#include <string>
#include <vector>

namespace gt4r {

namespace {

using gt3r::xr::Settings;

struct VrProfile {
    int refresh_hz;
    int msaa;
    float eye_scale;
    int screen_resolution;
    bool dynamic_resolution;
};

// Curated VR graphics profiles. Compositor sharpening (XR_FB_composition_layer_settings)
// stays active on the 3D projection layer in xr_session.cpp.
constexpr VrProfile kProfiles[] = {
    {72, 4, 1.15f, 1440, false}, // Ultra (72 Hz, Time Trial / maximum sharpness)
    {72, 4, 1.00f, 1080, false}, // High (72 Hz, balanced for 6-car races)
    {90, 2, 1.00f, 1080, false}, // Performance (90 Hz, maximum fluidity)
};

std::string metres(float v, const char* format = "%.1f m") {
    char b[16];
    std::snprintf(b, sizeof b, format, double(v));
    return b;
}

int resolve_refresh_hz(const std::vector<float>& rates, int target_hz) {
    if (rates.empty()) return target_hz;
    size_t best = 0;
    for (size_t i = 1; i < rates.size(); ++i)
        if (std::fabs(rates[i] - float(target_hz)) < std::fabs(rates[best] - float(target_hz))) best = i;
    return int(std::lround(rates[best]));
}

int resolve_msaa(App& app, int target_msaa) {
    if (!app.gpu()) return target_msaa;
    const std::vector<int> levels = app.gpu()->msaa_levels();
    if (levels.empty()) return target_msaa;
    int chosen = *std::min_element(levels.begin(), levels.end());
    for (int level : levels)
        if (level <= target_msaa && level > chosen) chosen = level;
    return chosen;
}

int detect_profile(App& app, const gt3r::xr::Session& session) {
    const Settings& s = session.settings();
    const std::vector<float>& rates = session.refresh_rates();
    const int active_msaa = app.gpu() ? app.gpu()->msaa() : app.video().msaa;
    for (size_t i = 0; i < std::size(kProfiles); ++i) {
        const VrProfile& p = kProfiles[i];
        const bool hz_ok = rates.empty() || s.refresh_hz == resolve_refresh_hz(rates, p.refresh_hz);
        const bool msaa_ok = active_msaa == resolve_msaa(app, p.msaa);
        const bool scale_ok = std::fabs(s.eye_scale - p.eye_scale) < 0.015f;
        const bool screen_ok = s.screen_resolution == p.screen_resolution;
        const bool dyn_ok = s.dynamic_resolution == p.dynamic_resolution;
        if (hz_ok && msaa_ok && scale_ok && screen_ok && dyn_ok) return int(i);
    }
    return -1;
}

std::optional<PageRow> take_row(PageRows& from, const char* label) {
    for (auto it = from.rows.begin(); it != from.rows.end(); ++it) {
        if (it->label == label) {
            PageRow moved = std::move(*it);
            from.rows.erase(it);
            return moved;
        }
    }
    return std::nullopt;
}

bool is_headset_managed_row(const PageRow& r, bool pt) {
    return r.label == tr(pt, "Modo de tela", "Screen") || r.label == "VSync" ||
           r.label == tr(pt, "Taxa de quadros", "Frame rate") || r.label == tr(pt, "Gama", "Gamma") ||
           r.label == tr(pt, "Resolução 3D", "3D resolution") || r.label == tr(pt, "Resolução dinâmica", "Dynamic resolution");
}

} // namespace

void vr_display_rows(App& app, PageRows& rows) {
    App* a = &app;
    gt3r::xr::Session* x = app.xr();
    const bool pt = ui_pt(app.config());
    PageRows vr;

    if (!x) {
        vr.heading(tr(pt, "Headset VR", "VR Headset"));
        const std::vector<std::pair<std::string, std::string>> runtimes = gt3r::xr::Session::runtime_choices();
        if (!runtimes.empty()) {
            std::vector<std::pair<std::string, std::string>> options{{"auto", tr(pt, "Automático", "Automatic")}};
            options.insert(options.end(), runtimes.begin(), runtimes.end());
            vr.pick(tr(pt, "Software do headset", "Headset software"), options,
                    gt3r::to_lower(app.config().get("vr", "runtime").value_or("auto")), [a](const std::string& key) {
                        a->config().set("vr", "runtime", key);
                        a->save_config();
                    })
                .tag = tr(pt, "ao reiniciar", "after a restart");
        }
        vr.info("Headset", tr(pt, "Nenhum encontrado ao abrir (modo janela)", "None found at startup (windowed)"));
        vr.heading(tr(pt, "Tela e Gráficos", "Display & Graphics"));
        rows.rows.insert(rows.rows.begin(), vr.rows.begin(), vr.rows.end());
        return;
    }

    // Track the eye scale active when this VR session opened so we only show a restart tag when it actually differs.
    static const gt3r::xr::Session* s_seen_session = nullptr;
    static float s_started_eye_scale = 1.0f;
    const Settings s = x->settings();
    if (s_seen_session != x) {
        s_seen_session = x;
        s_started_eye_scale = s.eye_scale;
    }

    const auto set = [a](auto&& change) {
        gt3r::xr::Session* session = a->xr();
        if (!session) return;
        Settings n = session->settings();
        change(n);
        a->set_xr_settings(n);
    };

    const auto apply_profile = [a](size_t idx) {
        if (idx >= std::size(kProfiles)) return;
        gt3r::xr::Session* session = a->xr();
        if (!session) return;
        const VrProfile& p = kProfiles[idx];

        settings::Video v = a->video();
        v.msaa = resolve_msaa(*a, p.msaa);
        a->set_video(v);

        Settings n = session->settings();
        n.refresh_hz = resolve_refresh_hz(session->refresh_rates(), p.refresh_hz);
        n.eye_scale = p.eye_scale;
        n.screen_resolution = p.screen_resolution;
        n.dynamic_resolution = p.dynamic_resolution;
        a->set_xr_settings(n);
    };

    // --- 1. Graphics Profile (top-level 1-click AAA presets) ---
    vr.heading(tr(pt, "Perfil Gráfico", "Graphics Profile"));
    const int active_profile = detect_profile(app, *x);
    const std::vector<std::string> profile_names = {
        tr(pt, "Ultra 72 Hz (Time Trial)", "Ultra 72 Hz (Time Trial)"),
        tr(pt, "Alto 72 Hz (6 carros)", "High 72 Hz (6 cars)"),
        tr(pt, "Performance 90 Hz", "Performance 90 Hz"),
    };
    PageRow& profile_row =
        active_profile >= 0
            ? vr.choice(tr(pt, "Qualidade VR", "VR quality"), profile_names, size_t(active_profile), apply_profile)
            : vr.choice(tr(pt, "Qualidade VR", "VR quality"), {tr(pt, "Personalizado", "Custom")}, 0, [](size_t) {});
    if (active_profile < 0) {
        profile_row.change = [apply_profile](int d) {
            apply_profile(d < 0 ? std::size(kProfiles) - 1 : 0);
        };
    }
    if (std::fabs(s.eye_scale - s_started_eye_scale) > 0.01f) {
        profile_row.tag = tr(pt, "ao reiniciar", "after a restart");
    }
    if (active_profile != 0) {
        profile_row.other = [apply_profile] { apply_profile(0); };
        profile_row.other_hint = tr(pt, "recomendado", "recommended");
    }

    // --- 2. VR HUD & Time Trial ---
    vr.heading(tr(pt, "HUD e Time Trial VR", "VR HUD & Time Trial"));
    vr.choice(tr(pt, "Preset do HUD", "HUD preset"),
              {tr(pt, "Completo", "Full"), "Time Trial", tr(pt, "Minimalista", "Minimal"), tr(pt, "Tela Limpa", "Clean VR")},
              size_t(std::clamp(s.hud_preset, 0, 3)),
              [set](size_t i) { set([&](Settings& n) { n.hud_preset = int(i); }); });
    vr.choice(tr(pt, "Ghost transparente de perto", "Ghost proximity fade"),
              {tr(pt, "Desligado", "Off"), tr(pt, "Ligado", "On")}, s.ghost_fade ? 1 : 0,
              [set](size_t i) { set([&](Settings& n) { n.ghost_fade = i == 1; }); });
    vr.slider(tr(pt, "Tamanho do HUD", "HUD size"), s.hud_width, 0.6f, 3.0f, 0.1f, [](float v) { return metres(v); },
              [set](float v) { set([&](Settings& n) { n.hud_width = v; }); });
    vr.slider(tr(pt, "Distância do HUD", "HUD distance"), s.hud_distance, 0.6f, 3.0f, 0.1f, [](float v) { return metres(v); },
              [set](float v) { set([&](Settings& n) { n.hud_distance = v; }); });
    vr.slider(tr(pt, "Altura do HUD", "HUD height"), -s.hud_drop, -1.0f, 1.0f, 0.05f,
              [](float v) { return metres(v, "%+.2f m"); }, [set](float v) { set([&](Settings& n) { n.hud_drop = -v; }); });
    vr.slider(tr(pt, "Posição lateral do HUD", "HUD horizontal offset"), s.hud_offset_x, -1.0f, 1.0f, 0.05f,
              [](float v) { return metres(v, "%+.2f m"); }, [set](float v) { set([&](Settings& n) { n.hud_offset_x = v; }); });

    // --- 3. Cockpit & Comfort ---
    vr.heading(tr(pt, "Cockpit e Conforto", "Cockpit & Comfort"));
    vr.action(tr(pt, "Centralizar visão", "Recenter view"), "",
              tr(pt, "onde você olha agora (F9)", "where you look now (F9)"), [x] { x->recenter(); });
    vr.choice(tr(pt, "Modo das corridas", "Races"),
              {tr(pt, "Na tela virtual", "On virtual screen"), tr(pt, "Em 3D (VR)", "In 3D (VR)")}, s.stereo,
              [set](size_t i) { set([&](Settings& n) { n.stereo = i == 1; }); });
    vr.choice(tr(pt, "Cockpit 3D padrão", "Default 3D cockpit"),
              {tr(pt, "Desligado", "Off"), tr(pt, "Ligado", "On")}, s.default_cockpit ? 1 : 0,
              [set](size_t i) { set([&](Settings& n) { n.default_cockpit = i == 1; }); });
    vr.choice(tr(pt, "Horizonte na cabine", "In-car horizon"),
              {tr(pt, "Gira com o carro", "Turns with the car"), tr(pt, "Horizonte nivelado", "Level horizon")}, s.level_horizon,
              [set](size_t i) { set([&](Settings& n) { n.level_horizon = i == 1; }); });
    static constexpr float kGForce[] = {0.0f, 0.5f, 1.0f};
    size_t gfi = 1;
    for (size_t i = 0; i < std::size(kGForce); ++i)
        if (std::fabs(kGForce[i] - s.gforce_camera) < std::fabs(kGForce[gfi] - s.gforce_camera)) gfi = i;
    vr.choice(tr(pt, "Força-G na câmera", "Camera G-force"),
              {tr(pt, "Desligada", "Off"), tr(pt, "Sutil", "Subtle"), tr(pt, "Forte", "Strong")}, gfi,
              [set](size_t i) { set([&](Settings& n) { n.gforce_camera = kGForce[i]; }); });
    vr.choice(tr(pt, "Interior do carro", "In-car body"),
              {tr(pt, "Oculto", "Hidden"), tr(pt, "Carroceria ao redor", "Car body around you")}, s.show_car,
              [set](size_t i) { set([&](Settings& n) { n.show_car = i == 1; }); });
    vr.choice(tr(pt, "Vidros na câmera interna", "In-car windows"),
              {tr(pt, "Transparentes", "Clear"), tr(pt, "Escuros", "Tinted")}, s.clear_windows ? 0 : 1,
              [set](size_t i) { set([&](Settings& n) { n.clear_windows = i == 0; }); });
    vr.choice(tr(pt, "Conversíveis", "Open-top convertibles"),
              {tr(pt, "Regra original", "Original rule"), tr(pt, "Sempre aberto", "Always open")}, s.always_open_top,
              [set](size_t i) { set([&](Settings& n) { n.always_open_top = i == 1; }); });
    // (The in-car view's camera is on the car's centre line.)
    vr.choice(tr(pt, "Posição do banco", "In-car seat"),
              {tr(pt, "Centralizado", "Center"), tr(pt, "Esquerda", "Left"), tr(pt, "Direita", "Right"),
               tr(pt, "Lado do motorista", "Driver's side")},
              size_t(s.seat_side), [set](size_t i) { set([&](Settings& n) { n.seat_side = gt3r::xr::SeatSide(i); }); });
    vr.slider(tr(pt, "Deslocamento lateral", "Seat side offset"), s.seat_offset, 0.1f, 0.6f, 0.02f,
              [](float v) { return metres(v, "%.2f m"); }, [set](float v) { set([&](Settings& n) { n.seat_offset = v; }); })
        .enabled = s.seat_side == gt3r::xr::SeatSide::Left || s.seat_side == gt3r::xr::SeatSide::Right;
    vr.slider(tr(pt, "Altura do banco", "Seat height"), s.seat_height, -0.6f, 0.6f, 0.02f,
              [](float v) { return metres(v, "%+.2f m"); }, [set](float v) { set([&](Settings& n) { n.seat_height = v; }); });
    vr.slider(tr(pt, "Distância do banco", "Seat forward"), s.seat_forward, -0.6f, 0.6f, 0.02f,
              [](float v) { return metres(v, "%+.2f m"); }, [set](float v) { set([&](Settings& n) { n.seat_forward = v; }); });
    vr.choice(tr(pt, "Direção", "Steering"),
              {tr(pt, "Analógico", "Thumbstick"), tr(pt, "Volante virtual (dois grips)", "Virtual wheel (both grips)")}, s.wheel,
              [set](size_t i) { set([&](Settings& n) { n.wheel = i == 1; }); });
    static constexpr int kDegrees[] = {180, 270, 360, 540, 900};
    size_t di = 0;
    for (size_t i = 0; i < std::size(kDegrees); ++i)
        if (s.wheel_degrees >= kDegrees[i]) di = i;
    vr.choice(tr(pt, "Giro do volante", "Wheel rotation"), {"180°", "270°", "360°", "540°", "900°"}, di,
              [set](size_t i) { set([&](Settings& n) { n.wheel_degrees = kDegrees[i]; }); })
        .enabled = s.wheel;
    static constexpr int kSteerSmooth[] = {0, 200, 350, 500, 700};
    size_t ssi = 0;
    for (size_t i = 0; i < std::size(kSteerSmooth); ++i)
        if (std::abs(kSteerSmooth[i] - s.steer_smooth_ms) < std::abs(kSteerSmooth[ssi] - s.steer_smooth_ms)) ssi = i;
    vr.choice(tr(pt, "Suavização da direção", "Smooth steering (stick)"),
              {tr(pt, "Desligada", "Off"), tr(pt, "Rápida (0,20 s)", "Fast (0.20s)"), tr(pt, "Média (0,35 s)", "Medium (0.35s)"),
               tr(pt, "Suave (0,50 s)", "Smooth (0.50s)"), tr(pt, "Pesada (0,70 s)", "Heavy (0.70s)")},
              ssi, [set](size_t i) { set([&](Settings& n) { n.steer_smooth_ms = kSteerSmooth[i]; }); })
        .enabled = !s.wheel;
    static constexpr int kBrakeSmooth[] = {0, 120, 180, 280};
    size_t bsi = 0;
    for (size_t i = 0; i < std::size(kBrakeSmooth); ++i)
        if (std::abs(kBrakeSmooth[i] - s.brake_smooth_ms) < std::abs(kBrakeSmooth[bsi] - s.brake_smooth_ms)) bsi = i;
    vr.choice(tr(pt, "Suavização do freio", "Smooth braking (trigger)"),
              {tr(pt, "Desligada", "Off"), tr(pt, "Leve (0,12 s)", "Light (0.12s)"), tr(pt, "Média (0,18 s)", "Medium (0.18s)"),
               tr(pt, "Pesada (0,28 s)", "Heavy (0.28s)")},
              bsi, [set](size_t i) { set([&](Settings& n) { n.brake_smooth_ms = kBrakeSmooth[i]; }); });
    static constexpr int kThrottleSmooth[] = {0, 80, 120, 200};
    size_t tsi = 0;
    for (size_t i = 0; i < std::size(kThrottleSmooth); ++i)
        if (std::abs(kThrottleSmooth[i] - s.throttle_smooth_ms) < std::abs(kThrottleSmooth[tsi] - s.throttle_smooth_ms)) tsi = i;
    vr.choice(tr(pt, "Suavização do acelerador", "Smooth throttle (trigger)"),
              {tr(pt, "Desligada", "Off"), tr(pt, "Leve (0,08 s)", "Light (0.08s)"), tr(pt, "Média (0,12 s)", "Medium (0.12s)"),
               tr(pt, "Pesada (0,20 s)", "Heavy (0.20s)")},
              tsi, [set](size_t i) { set([&](Settings& n) { n.throttle_smooth_ms = kThrottleSmooth[i]; }); });
    vr.choice(tr(pt, "Tela virtual curva", "Curved virtual screen"),
              {tr(pt, "Plana", "Flat"), tr(pt, "Curva", "Curved")}, s.curved_screen ? 1 : 0,
              [set](size_t i) { set([&](Settings& n) { n.curved_screen = i == 1; }); });
    vr.choice(tr(pt, "Garagem 3D nos menus", "3D menu garage"),
              {tr(pt, "Desligada", "Off"), tr(pt, "Ligada", "On")}, s.loft_room ? 1 : 0,
              [set](size_t i) { set([&](Settings& n) { n.loft_room = i == 1; }); });
    vr.slider(tr(pt, "Tamanho da tela virtual", "Virtual screen size"), s.screen_width, 1.2f, 6.0f, 0.2f,
              [](float v) { return metres(v); }, [set](float v) { set([&](Settings& n) { n.screen_width = v; }); });
    vr.slider(tr(pt, "Distância da tela virtual", "Virtual screen distance"), s.screen_distance, 1.0f, 6.0f, 0.2f,
              [](float v) { return metres(v); }, [set](float v) { set([&](Settings& n) { n.screen_distance = v; }); });

    // --- 4. Advanced (all raw VR & display graphics controls preserved) ---
    // Strip desktop-only rows managed by the headset and pull key 3D quality rows next to the VR profile controls.
    rows.rows.erase(std::remove_if(rows.rows.begin(), rows.rows.end(),
                                   [pt](const PageRow& r) { return is_headset_managed_row(r, pt); }),
                    rows.rows.end());
    std::optional<PageRow> msaa_row = take_row(rows, tr(pt, "Antisserrilhamento", "Anti-aliasing"));
    std::optional<PageRow> aniso_row = take_row(rows, tr(pt, "Filtro anisotrópico", "Anisotropic filtering"));
    std::optional<PageRow> driver_row = take_row(rows, tr(pt, "Driver gráfico", "Graphics driver"));

    vr.heading(tr(pt, "Avançado", "Advanced"));
    const std::vector<float>& rates = x->refresh_rates();
    if (!rates.empty()) {
        std::vector<std::string> names;
        size_t at = 0;
        for (size_t i = 0; i < rates.size(); ++i) {
            const int hz = int(std::lround(rates[i]));
            std::string label = std::to_string(hz) + " Hz";
            if (hz == 72) label += tr(pt, " (Qualidade)", " (Quality)");
            else if (hz == 90) label += tr(pt, " (Desempenho)", " (Performance)");
            names.push_back(std::move(label));
            if (std::fabs(rates[i] - float(s.refresh_hz)) < std::fabs(rates[at] - float(s.refresh_hz))) at = i;
        }
        vr.choice(tr(pt, "Taxa de atualização", "Refresh rate"), names, at,
                  [set, rates](size_t i) { set([&](Settings& n) { n.refresh_hz = int(std::lround(rates[i])); }); });
    }
    static constexpr float kScales[] = {0.7f, 0.8f, 0.9f, 1.0f, 1.1f, 1.15f, 1.2f, 1.3f};
    size_t si = 0;
    for (size_t i = 0; i < std::size(kScales); ++i)
        if (std::fabs(kScales[i] - s.eye_scale) < std::fabs(kScales[si] - s.eye_scale)) si = i;
    vr.choice(tr(pt, "Resolução por olho", "Eye resolution"),
              {"70%", "80%", "90%", "100%", "110%", "115%", "120%", "130%"}, si,
              [set](size_t i) { set([&](Settings& n) { n.eye_scale = kScales[i]; }); })
        .tag = tr(pt, "ao reiniciar", "after a restart");
    if (msaa_row) vr.rows.push_back(std::move(*msaa_row));
    static constexpr int kScreenRes[] = {720, 1080, 1440};
    size_t sri = 1;
    for (size_t i = 0; i < std::size(kScreenRes); ++i)
        if (std::abs(kScreenRes[i] - s.screen_resolution) < std::abs(kScreenRes[sri] - s.screen_resolution)) sri = i;
    vr.choice(tr(pt, "Qualidade da tela 2D", "2D screen quality"), {"720p", "1080p", "1440p"}, sri,
              [set](size_t i) { set([&](Settings& n) { n.screen_resolution = kScreenRes[i]; }); });
    vr.choice(tr(pt, "Resolução dinâmica VR", "VR dynamic resolution"),
              {tr(pt, "Desligada", "Off"), tr(pt, "Ligada", "On")}, s.dynamic_resolution ? 1 : 0,
              [set](size_t i) { set([&](Settings& n) { n.dynamic_resolution = i == 1; }); });
    const size_t fi = size_t(std::clamp(s.foveation, 0, 3));
    vr.choice(tr(pt, "Renderização foveada (FFR)", "Foveated rendering (FFR)"),
              {tr(pt, "Desligado", "Off"), tr(pt, "Baixo", "Low"), tr(pt, "Médio", "Medium"), tr(pt, "Alto", "High")}, fi,
              [set](size_t i) { set([&](Settings& n) { n.foveation = int(i); }); })
        .enabled = x->foveation_supported();
    if (aniso_row) vr.rows.push_back(std::move(*aniso_row));
    vr.choice(tr(pt, "Tom cinematográfico (AgX)", "Filmic tone (AgX)"),
              {tr(pt, "Desligado", "Off"), tr(pt, "Ligado", "On")}, s.filmic_tone ? 1 : 0,
              [set](size_t i) { set([&](Settings& n) { n.filmic_tone = i == 1; }); });
    const std::vector<std::pair<std::string, std::string>> runtimes = gt3r::xr::Session::runtime_choices();
    if (!runtimes.empty()) {
        std::vector<std::pair<std::string, std::string>> options{{"auto", tr(pt, "Automático", "Automatic")}};
        options.insert(options.end(), runtimes.begin(), runtimes.end());
        vr.pick(tr(pt, "Software do headset", "Headset software"), options,
                gt3r::to_lower(app.config().get("vr", "runtime").value_or("auto")), [a](const std::string& key) {
                    a->config().set("vr", "runtime", key);
                    a->save_config();
                })
            .tag = tr(pt, "ao reiniciar", "after a restart");
    }

    // Remaining functional display rows stay under Advanced, followed by technical diagnostics at the bottom.
    for (PageRow& r : rows.rows) vr.rows.push_back(std::move(r));
    rows.rows.clear();

    if (x->eye(0).width > 0 && x->eye(0).height > 0) {
        vr.info(tr(pt, "Resolução ativa por olho", "Active eye resolution"),
                std::to_string(x->eye(0).width) + " x " + std::to_string(x->eye(0).height));
    }
    if (!x->runtime_name().empty()) vr.info(tr(pt, "Runtime ativo", "Active runtime"), x->runtime_name());
    if (driver_row) vr.rows.push_back(std::move(*driver_row));

    rows.rows = std::move(vr.rows);
}

} // namespace gt4r

#endif // GT3R_XR
