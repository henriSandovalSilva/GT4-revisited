// Settings > Display in a VR headset's build (settings_vr.h): the headset's own rows first (the engine's docs/dev/VR.md "Settings"),
// then the display's rows, those a headset decides itself shown as its own.

#include "gt4r/app/settings_vr.h"
#include "gt4r/app/ui_lang.h"

#if GT3R_XR

#include "base/config.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

namespace gt4r {

namespace {

using gt3r::xr::Settings;

std::string metres(float v, const char* format = "%.1f m") {
    char b[16];
    std::snprintf(b, sizeof b, format, double(v));
    return b;
}

} // namespace

void vr_display_rows(App& app, PageRows& rows) {
    App* a = &app;
    gt3r::xr::Session* x = app.xr();
    const bool pt = ui_pt(app.config());
    PageRows vr;
    if (!x) {
        vr.heading(tr(pt, "Headset VR", "VR Headset"));
        // [vr] runtime: a computer with more than one kind of VR software.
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
    } else {
        const Settings s = x->settings();
        const auto set = [a, s](auto&& change) {
            Settings n = s;
            change(n);
            a->set_xr_settings(n);
        };

        vr.heading(tr(pt, "Câmera e Cockpit VR", "VR Camera & Cockpit"));
        vr.choice(tr(pt, "Modo das corridas", "Races"),
                  {tr(pt, "Na tela virtual", "On virtual screen"), tr(pt, "Em 3D (VR)", "In 3D (VR)")}, s.stereo,
                  [set](size_t i) { set([&](Settings& n) { n.stereo = i == 1; }); });
        vr.choice(tr(pt, "Horizonte na cabine", "In-car horizon"),
                  {tr(pt, "Gira com o carro", "Turns with the car"), tr(pt, "Horizonte nivelado", "Level horizon")}, s.level_horizon,
                  [set](size_t i) { set([&](Settings& n) { n.level_horizon = i == 1; }); });
        static constexpr float kGForce[] = {0.0f, 0.5f, 1.0f};
        size_t gfi = 1;
        for (size_t i = 0; i < 3; ++i)
            if (std::fabs(kGForce[i] - s.gforce_camera) < std::fabs(kGForce[gfi] - s.gforce_camera)) gfi = i;
        vr.choice(tr(pt, "Força-G na câmera VR", "VR camera G-force"),
                  {tr(pt, "Desligada", "Off"), tr(pt, "Sutil", "Subtle"), tr(pt, "Forte", "Strong")}, gfi,
                  [set](size_t i) { set([&](Settings& n) { n.gforce_camera = kGForce[i]; }); });
        vr.choice(tr(pt, "Interior do carro", "In-car body"),
                  {tr(pt, "Oculto", "Hidden"), tr(pt, "Carroceria ao redor", "Car body around you")}, s.show_car,
                  [set](size_t i) { set([&](Settings& n) { n.show_car = i == 1; }); });
        vr.choice(tr(pt, "Vidros na câmera interna", "In-car windows"),
                  {tr(pt, "Transparentes", "Clear"), tr(pt, "Escuros", "Tinted")}, s.clear_windows ? 0 : 1,
                  [set](size_t i) { set([&](Settings& n) { n.clear_windows = i == 0; }); });
        vr.choice(tr(pt, "Cockpit 3D padrão", "Default 3D cockpit"),
                  {tr(pt, "Desligado", "Off"), tr(pt, "Ligado", "On")}, s.default_cockpit ? 1 : 0,
                  [set](size_t i) { set([&](Settings& n) { n.default_cockpit = i == 1; }); });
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
        vr.action(tr(pt, "Centralizar visão", "Recenter view"),
                  std::to_string(x->eye(0).width) + " x " + std::to_string(x->eye(0).height) + tr(pt, " por olho", " per eye"),
                  tr(pt, "centralizar onde você olha (F9)", "where you look now (F9)"), [x] { x->recenter(); });

        vr.heading(tr(pt, "Controle Arcade e Volante VR", "Arcade Controls & VR Wheel"));
        vr.choice(tr(pt, "Direção", "Steering"),
                  {tr(pt, "Analógico", "Thumbstick"), tr(pt, "Volante virtual (dois grips)", "Virtual wheel (both grips)")}, s.wheel,
                  [set](size_t i) { set([&](Settings& n) { n.wheel = i == 1; }); });
        static constexpr int kDegrees[] = {180, 270, 360, 540, 900};
        size_t di = 0;
        for (size_t i = 0; i < 5; ++i)
            if (s.wheel_degrees >= kDegrees[i]) di = i;
        vr.choice(tr(pt, "Giro do volante", "Wheel rotation"), {"180°", "270°", "360°", "540°", "900°"}, di,
                  [set](size_t i) { set([&](Settings& n) { n.wheel_degrees = kDegrees[i]; }); })
            .enabled = s.wheel;
        static constexpr int kSteerSmooth[] = {0, 200, 350, 500, 700};
        size_t ssi = 0;
        for (size_t i = 0; i < 5; ++i)
            if (std::abs(kSteerSmooth[i] - s.steer_smooth_ms) < std::abs(kSteerSmooth[ssi] - s.steer_smooth_ms)) ssi = i;
        vr.choice(tr(pt, "Suavização da direção", "Smooth steering (stick)"),
                  {tr(pt, "Desligada", "Off"), tr(pt, "Rápida (0,20 s)", "Fast (0.20s)"), tr(pt, "Média (0,35 s)", "Medium (0.35s)"),
                   tr(pt, "Suave (0,50 s)", "Smooth (0.50s)"), tr(pt, "Pesada (0,70 s)", "Heavy (0.70s)")},
                  ssi, [set](size_t i) { set([&](Settings& n) { n.steer_smooth_ms = kSteerSmooth[i]; }); })
            .enabled = !s.wheel;
        static constexpr int kBrakeSmooth[] = {0, 120, 180, 280};
        size_t bsi = 0;
        for (size_t i = 0; i < 4; ++i)
            if (std::abs(kBrakeSmooth[i] - s.brake_smooth_ms) < std::abs(kBrakeSmooth[bsi] - s.brake_smooth_ms)) bsi = i;
        vr.choice(tr(pt, "Suavização do freio", "Smooth braking (trigger)"),
                  {tr(pt, "Desligada", "Off"), tr(pt, "Leve (0,12 s)", "Light (0.12s)"), tr(pt, "Média (0,18 s)", "Medium (0.18s)"),
                   tr(pt, "Pesada (0,28 s)", "Heavy (0.28s)")},
                  bsi, [set](size_t i) { set([&](Settings& n) { n.brake_smooth_ms = kBrakeSmooth[i]; }); });
        static constexpr int kThrottleSmooth[] = {0, 80, 120, 200};
        size_t tsi = 0;
        for (size_t i = 0; i < 4; ++i)
            if (std::abs(kThrottleSmooth[i] - s.throttle_smooth_ms) < std::abs(kThrottleSmooth[tsi] - s.throttle_smooth_ms)) tsi = i;
        vr.choice(tr(pt, "Suavização do acelerador", "Smooth throttle (trigger)"),
                  {tr(pt, "Desligada", "Off"), tr(pt, "Leve (0,08 s)", "Light (0.08s)"), tr(pt, "Média (0,12 s)", "Medium (0.12s)"),
                   tr(pt, "Pesada (0,20 s)", "Heavy (0.20s)")},
                  tsi, [set](size_t i) { set([&](Settings& n) { n.throttle_smooth_ms = kThrottleSmooth[i]; }); });

        vr.heading(tr(pt, "Qualidade e Tela Virtual VR", "VR Quality & Virtual Screen"));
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
        if (!x->runtime_name().empty()) vr.info(tr(pt, "Runtime ativo", "Active runtime"), x->runtime_name());
        static constexpr int kScreenRes[] = {720, 1080, 1440};
        size_t sri = 2;
        for (size_t i = 0; i < 3; ++i)
            if (std::abs(kScreenRes[i] - s.screen_resolution) < std::abs(kScreenRes[sri] - s.screen_resolution)) sri = i;
        vr.choice(tr(pt, "Qualidade da tela 2D", "2D Screen Quality"), {"720p", "1080p", "1440p"}, sri,
                  [set](size_t i) { set([&](Settings& n) { n.screen_resolution = kScreenRes[i]; }); });
        vr.choice(tr(pt, "Tela 2D curva (cinema)", "Curved 2D screen"),
                  {tr(pt, "Plana", "Flat"), tr(pt, "Curva", "Curved")}, s.curved_screen ? 1 : 0,
                  [set](size_t i) { set([&](Settings& n) { n.curved_screen = i == 1; }); });
        vr.choice(tr(pt, "Sala 3D no modo 2D (Loft)", "2D Loft room"),
                  {tr(pt, "Desligada", "Off"), tr(pt, "Ligada", "On")}, s.loft_room ? 1 : 0,
                  [set](size_t i) { set([&](Settings& n) { n.loft_room = i == 1; }); });
        vr.choice(tr(pt, "Cor cinematográfica (AgX)", "Filmic tone (AgX)"),
                  {tr(pt, "Desligada", "Off"), tr(pt, "Ligada", "On")}, s.filmic_tone ? 1 : 0,
                  [set](size_t i) { set([&](Settings& n) { n.filmic_tone = i == 1; }); });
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
        static constexpr float kScales[] = {0.7f, 0.8f, 0.9f, 1.0f, 1.1f, 1.2f, 1.3f};
        size_t si = 0;
        for (size_t i = 0; i < 7; ++i)
            if (std::fabs(kScales[i] - s.eye_scale) < std::fabs(kScales[si] - s.eye_scale)) si = i;
        vr.choice(tr(pt, "Resolução por olho", "Eye resolution"), {"70%", "80%", "90%", "100%", "110%", "120%", "130%"}, si,
                  [set](size_t i) { set([&](Settings& n) { n.eye_scale = kScales[i]; }); })
            .tag = tr(pt, "ao reiniciar", "after a restart");
        const size_t fi = size_t(std::clamp(s.foveation, 0, 3));
        vr.choice(tr(pt, "Foveated Rendering (FFR)", "Foveated Rendering (FFR)"),
                  {tr(pt, "Desligado", "Off"), tr(pt, "Baixo", "Low"), tr(pt, "Médio", "Medium"), tr(pt, "Alto", "High")}, fi,
                  [set](size_t i) { set([&](Settings& n) { n.foveation = int(i); }); })
            .enabled = x->foveation_supported();
        vr.choice(tr(pt, "Resolução dinâmica VR", "VR dynamic resolution"),
                  {tr(pt, "Desligada", "Off"), tr(pt, "Ligada", "On")}, s.dynamic_resolution ? 1 : 0,
                  [set](size_t i) { set([&](Settings& n) { n.dynamic_resolution = i == 1; }); });
        vr.slider(tr(pt, "Tamanho da tela", "Screen size"), s.screen_width, 1.2f, 6.0f, 0.2f, [](float v) { return metres(v); },
                  [set](float v) { set([&](Settings& n) { n.screen_width = v; }); });
        vr.slider(tr(pt, "Distância da tela", "Screen distance"), s.screen_distance, 1.0f, 6.0f, 0.2f, [](float v) { return metres(v); },
                  [set](float v) { set([&](Settings& n) { n.screen_distance = v; }); });

        vr.heading(tr(pt, "HUD e Time Trial VR", "VR HUD & Time Trial"));
        vr.choice(tr(pt, "Preset do HUD", "HUD preset"),
                  {tr(pt, "Completo", "Full"), "Time Trial", tr(pt, "Minimalista", "Minimal"), tr(pt, "Tela Limpa", "Clean VR")},
                  size_t(std::clamp(s.hud_preset, 0, 3)),
                  [set](size_t i) { set([&](Settings& n) { n.hud_preset = int(i); }); });
        vr.slider(tr(pt, "Tamanho do HUD", "HUD size"), s.hud_width, 0.6f, 3.0f, 0.1f, [](float v) { return metres(v); },
                  [set](float v) { set([&](Settings& n) { n.hud_width = v; }); });
        vr.slider(tr(pt, "Distância do HUD", "HUD distance"), s.hud_distance, 0.6f, 3.0f, 0.1f, [](float v) { return metres(v); },
                  [set](float v) { set([&](Settings& n) { n.hud_distance = v; }); });
        vr.slider(tr(pt, "Altura do HUD", "HUD height"), -s.hud_drop, -1.0f, 1.0f, 0.05f,
                  [](float v) { return metres(v, "%+.2f m"); }, [set](float v) { set([&](Settings& n) { n.hud_drop = -v; }); });
        vr.slider(tr(pt, "Posição lateral do HUD", "HUD horizontal offset"), s.hud_offset_x, -1.0f, 1.0f, 0.05f,
                  [](float v) { return metres(v, "%+.2f m"); }, [set](float v) { set([&](Settings& n) { n.hud_offset_x = v; }); });
        vr.choice(tr(pt, "Ghost transparente de perto", "Ghost proximity fade"),
                  {tr(pt, "Desligado", "Off"), tr(pt, "Ligado", "On")}, s.ghost_fade ? 1 : 0,
                  [set](size_t i) { set([&](Settings& n) { n.ghost_fade = i == 1; }); });
    }
    vr.heading(tr(pt, "Tela e Gráficos", "Display & Graphics"));
    // The rows of a screen the headset decides itself.
    if (x)
        for (PageRow& r : rows.rows)
            if (r.label == tr(pt, "Modo de tela", "Screen") || r.label == "VSync" ||
                r.label == tr(pt, "Taxa de quadros", "Frame rate") || r.label == tr(pt, "Gama", "Gamma") ||
                r.label == tr(pt, "Resolução 3D", "3D resolution") || r.label == tr(pt, "Resolução dinâmica", "Dynamic resolution"))
                r.enabled = false, r.value = tr(pt, "Definido pelo headset", "Managed by headset"), r.tag.clear();
    rows.rows.insert(rows.rows.begin(), vr.rows.begin(), vr.rows.end());
}

} // namespace gt4r

#endif // GT3R_XR
