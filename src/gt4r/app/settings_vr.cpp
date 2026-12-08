// Settings > VR & Display in a VR headset's build (settings_vr.h): AAA graphics profile cards at the top,
// clean scannable sections (HUD & Time Trial, Cockpit & Comfort) in the primary list, and raw technical
// graphics/hardware controls tucked cleanly inside the collapsible Advanced drawer.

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
    int foveation;
};

// Curated VR graphics profiles. Compositor sharpening (XR_FB_composition_layer_settings)
// stays active on the 3D projection layer in xr_session.cpp.
// High matches the Wave 15.2 Quest 3 default (72 Hz, 1.00x eye scale, 4x MSAA, 1440p 2D, FFR 1).
constexpr VrProfile kProfiles[] = {
    {72, 4, 1.15f, 1440, false, 1}, // Ultra (72 Hz, Time Trial / maximum sharpness)
    {72, 4, 1.00f, 1440, false, 1}, // High (72 Hz, balanced default for 6-car races)
    {90, 2, 1.00f, 1080, false, 1}, // Performance (90 Hz, maximum fluidity)
};

// Track the eye scale active when this VR session opened so we only show a restart notice when it actually differs.
const gt3r::xr::Session* g_seen_session = nullptr;
float g_started_eye_scale = 1.0f;

void track_session_eye_scale(const gt3r::xr::Session* x) {
    if (!x) return;
    if (g_seen_session != x) {
        g_seen_session = x;
        g_started_eye_scale = x->settings().eye_scale;
    }
}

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
        const bool ffr_ok = !session.foveation_supported() || s.foveation == p.foveation;
        if (hz_ok && msaa_ok && scale_ok && screen_ok && dyn_ok && ffr_ok) return int(i);
    }
    return -1;
}

std::optional<SettingsRow> take_row(SettingsList& from, const char* label) {
    for (auto it = from.rows.begin(); it != from.rows.end(); ++it) {
        if (it->label == label) {
            SettingsRow moved = std::move(*it);
            from.rows.erase(it);
            return moved;
        }
    }
    return std::nullopt;
}

bool is_headset_managed_row(const SettingsRow& r, bool pt) {
    return r.label == tr(pt, "Modo de tela", "Screen") || r.label == "VSync" ||
           r.label == tr(pt, "Taxa de quadros", "Frame rate") || r.label == tr(pt, "Gama", "Gamma") ||
           r.label == tr(pt, "Resolução 3D", "3D resolution") || r.label == tr(pt, "Resolução dinâmica", "Dynamic resolution");
}

} // namespace

VrProfileState vr_profile_state(App& app, bool pt) {
    VrProfileState out;
    gt3r::xr::Session* x = app.xr();
    if (!x) return out;

    track_session_eye_scale(x);
    out.vr_active = true;
    const Settings& s = x->settings();
    out.needs_restart = std::fabs(s.eye_scale - g_started_eye_scale) > 0.01f;

    const int detected = detect_profile(app, *x);
    out.active_index = detected >= 0 ? detected : 3;

    const int active_msaa = app.gpu() ? app.gpu()->msaa() : app.video().msaa;
    const int scale_pct = int(std::lround(s.eye_scale * 100.0f));
    out.status_chip = std::to_string(s.refresh_hz) + " Hz · " + std::to_string(scale_pct) + "% · " +
                      (active_msaa > 1 ? std::to_string(active_msaa) + "x MSAA" : tr(pt, "Sem MSAA", "No MSAA"));

    out.cards = {
        {
            "Ultra",
            "72 Hz",
            "115% · 4x",
            tr(pt, "Máxima nitidez para Time Trial: 72 Hz, resolução 115% por olho, MSAA 4x e tela 2D em 1440p.",
               "Maximum sharpness for Time Trial: 72 Hz, 115% eye resolution, 4x MSAA and 1440p 2D screen."),
            out.active_index == 0,
        },
        {
            tr(pt, "Alto", "High"),
            "72 Hz",
            "100% · 4x",
            tr(pt, "Equilíbrio ideal para corridas com 6 carros: 72 Hz estáveis, resolução 100% e MSAA 4x.",
               "Balanced for 6-car races: steady 72 Hz, 100% eye resolution and 4x MSAA."),
            out.active_index == 1,
        },
        {
            "Performance",
            "90 Hz",
            "100% · 2x",
            tr(pt, "Máxima fluidez de movimento no Quest 3: 90 Hz nativos, resolução 100% e MSAA 2x.",
               "Maximum motion smoothness on Quest 3: native 90 Hz, 100% eye resolution and 2x MSAA."),
            out.active_index == 2,
        },
        {
            "Manual",
            out.active_index == 3 ? (std::to_string(s.refresh_hz) + " Hz") : std::string(),
            out.active_index == 3
                ? (std::to_string(scale_pct) + "% · " + (active_msaa > 1 ? std::to_string(active_msaa) + "x" : "Off"))
                : tr(pt, "Ajuste fino", "Fine-tune"),
            tr(pt, "Ajuste fino no bloco Avançado abaixo (taxa de atualização, resolução por olho, MSAA e FFR).",
               "Fine-tune individual knobs in the Advanced section below (refresh rate, eye scale, MSAA and FFR)."),
            out.active_index == 3,
        },
    };
    return out;
}

void vr_apply_profile(App& app, int index) {
    if (index < 0 || size_t(index) >= std::size(kProfiles)) return;
    gt3r::xr::Session* session = app.xr();
    if (!session) return;
    const VrProfile& p = kProfiles[size_t(index)];

    settings::Video v = app.video();
    v.msaa = resolve_msaa(app, p.msaa);
    app.set_video(v);

    Settings n = session->settings();
    n.refresh_hz = resolve_refresh_hz(session->refresh_rates(), p.refresh_hz);
    n.eye_scale = p.eye_scale;
    n.screen_resolution = p.screen_resolution;
    n.dynamic_resolution = p.dynamic_resolution;
    if (session->foveation_supported()) n.foveation = p.foveation;
    app.set_xr_settings(n);
}

std::string vr_active_profile_label(App& app, bool pt) {
    gt3r::xr::Session* x = app.xr();
    if (!x) return {};
    const int p = detect_profile(app, *x);
    if (p == 0) return "Ultra 72 Hz";
    if (p == 1) return tr(pt, "Alto 72 Hz", "High 72 Hz");
    if (p == 2) return "Performance 90 Hz";
    return std::to_string(x->settings().refresh_hz) + " Hz (Manual)";
}

void vr_display_rows(App& app, SettingsList& primary, SettingsList& advanced) {
    App* a = &app;
    gt3r::xr::Session* x = app.xr();
    const bool pt = ui_pt(app.config());

    if (!x) {
        SettingsList vr_head;
        vr_head.heading(tr(pt, "Headset VR", "VR Headset"));
        vr_head.info("Headset",
                     tr(pt, "Nenhum conectado ao iniciar (modo janela)", "None detected at startup (windowed)"),
                     tr(pt, "Conecte o headset antes de abrir o app para ativar o modo VR.",
                        "Connect your headset before launching to enable VR mode."));
        const std::vector<std::pair<std::string, std::string>> runtimes = gt3r::xr::Session::runtime_choices();
        if (!runtimes.empty()) {
            std::vector<std::pair<std::string, std::string>> options{{"auto", tr(pt, "Automático", "Automatic")}};
            options.insert(options.end(), runtimes.begin(), runtimes.end());
            advanced.pick(tr(pt, "Software do headset", "Headset software"), options,
                          gt3r::to_lower(app.config().get("vr", "runtime").value_or("auto")),
                          tr(pt, "Escolhe qual runtime OpenXR será usado ao abrir o jogo em VR.",
                             "Selects which OpenXR runtime is used when launching in VR."),
                          [a](const std::string& key) {
                              a->config().set("vr", "runtime", key);
                              a->save_config();
                          })
                .tag = tr(pt, "ao reiniciar", "after restart");
        }
        vr_head.heading(tr(pt, "Tela e Gráficos", "Display & Graphics"));
        primary.rows.insert(primary.rows.begin(), vr_head.rows.begin(), vr_head.rows.end());
        return;
    }

    track_session_eye_scale(x);
    const Settings s = x->settings();

    const auto set = [a](auto&& change) {
        gt3r::xr::Session* session = a->xr();
        if (!session) return;
        Settings n = session->settings();
        change(n);
        a->set_xr_settings(n);
    };

    // Strip desktop-only rows managed by the headset and extract key 3D quality controls into Advanced.
    auto strip_managed = [pt](SettingsList& list) {
        list.rows.erase(std::remove_if(list.rows.begin(), list.rows.end(),
                                       [pt](const SettingsRow& r) { return is_headset_managed_row(r, pt); }),
                        list.rows.end());
    };
    strip_managed(primary);
    strip_managed(advanced);

    std::optional<SettingsRow> msaa_row = take_row(primary, tr(pt, "Antisserrilhamento", "Anti-aliasing"));
    if (!msaa_row) msaa_row = take_row(advanced, tr(pt, "Antisserrilhamento", "Anti-aliasing"));
    std::optional<SettingsRow> aniso_row = take_row(primary, tr(pt, "Filtro anisotrópico", "Anisotropic filtering"));
    if (!aniso_row) aniso_row = take_row(advanced, tr(pt, "Filtro anisotrópico", "Anisotropic filtering"));
    std::optional<SettingsRow> driver_row = take_row(advanced, tr(pt, "Driver gráfico", "Graphics driver"));
    if (!driver_row) driver_row = take_row(primary, tr(pt, "Driver gráfico", "Graphics driver"));

    SettingsList vr;

    // --- 1. VR Room & Track HUD (LoftTheme promoted to row #1 so room swaps preview live) ---
    vr.heading(tr(pt, "Ambiente VR e HUD de Pista", "VR Room & Track HUD"));
    {
        std::vector<std::string> theme_names;
        theme_names.reserve(gt3r::xr::kLoftThemeCount);
        for (int ti = 0; ti < gt3r::xr::kLoftThemeCount; ++ti) {
            const auto theme = static_cast<gt3r::xr::LoftTheme>(ti);
            if (pt && theme == gt3r::xr::LoftTheme::F1Garage) {
                theme_names.emplace_back("Box F1");
            } else {
                const auto& info = gt3r::xr::loft_theme_info(theme);
                theme_names.emplace_back(pt ? info.name_pt : info.name_en);
            }
        }
        const size_t cur_theme = std::min(size_t(s.loft_theme), size_t(gt3r::xr::kLoftThemeCount - 1));
        vr.choice(tr(pt, "Ambiente VR dos menus", "VR menu room"), theme_names, cur_theme,
                  tr(pt, "Troca instantaneamente a sala 3D ao redor da tela de menus (Box F1, Showroom GT, Loft ou Cinema).",
                     "Instantly swaps the 3D room around the menu screen (F1 Garage, GT Showroom, Modern Loft, or Dark Cinema)."),
                  [set](size_t i) {
                      set([&](Settings& n) { n.loft_theme = static_cast<gt3r::xr::LoftTheme>(i); });
                  })
            .enabled = s.loft_room;
    }
    vr.choice(tr(pt, "Preset do HUD", "HUD preset"),
              {tr(pt, "Completo", "Full"), "Time Trial", tr(pt, "Minimalista", "Minimal"), tr(pt, "Tela Limpa", "Clean VR")},
              size_t(std::clamp(s.hud_preset, 0, 3)),
              tr(pt, "Define quais informações aparecem na pista durante a corrida (também ajustável na pausa).",
                 "Chooses which HUD elements stay visible on track (also adjustable from the pause panel)."),
              [set](size_t i) { set([&](Settings& n) { n.hud_preset = int(i); }); });
    vr.toggle(tr(pt, "Ghost transparente de perto", "Ghost proximity fade"), s.ghost_fade,
              tr(pt, "Ligado", "On"), tr(pt, "Desligado", "Off"),
              tr(pt, "Deixa o carro fantasma translúcido quando você se aproxima para não tampar a curva.",
                 "Fades the Time Trial ghost car as you get close so it never blocks your view of the apex."),
              [set](bool on) { set([&](Settings& n) { n.ghost_fade = on; }); });
    vr.slider(tr(pt, "Tamanho do HUD", "HUD size"), s.hud_width, 0.6f, 3.0f, 0.1f,
              [](float v) { return metres(v); },
              tr(pt, "Largura do painel flutuante de instrumentos na sua frente em VR.",
                 "Width of the floating HUD overlay in front of you in VR."),
              [set](float v) { set([&](Settings& n) { n.hud_width = v; }); });
    vr.slider(tr(pt, "Distância do HUD", "HUD distance"), s.hud_distance, 0.6f, 3.0f, 0.1f,
              [](float v) { return metres(v); },
              tr(pt, "Aproxima ou afasta o HUD para focar confortavelmente junto com a pista.",
                 "Moves the HUD closer or further away for comfortable eye focus with the track."),
              [set](float v) { set([&](Settings& n) { n.hud_distance = v; }); });
    vr.slider(tr(pt, "Altura do HUD", "HUD height"), -s.hud_drop, -1.0f, 1.0f, 0.05f,
              [](float v) { return metres(v, "%+.2f m"); },
              tr(pt, "Sobe ou desce o HUD para não cobrir o para-brisa nem o volante.",
                 "Raises or lowers the HUD so it stays clear of the windshield and steering wheel."),
              [set](float v) { set([&](Settings& n) { n.hud_drop = -v; }); });
    vr.slider(tr(pt, "Posição lateral do HUD", "HUD horizontal offset"), s.hud_offset_x, -1.0f, 1.0f, 0.05f,
              [](float v) { return metres(v, "%+.2f m"); },
              tr(pt, "Desloca o HUD para a esquerda ou direita do seu campo de visão.",
                 "Shifts the HUD left or right in your field of view."),
              [set](float v) { set([&](Settings& n) { n.hud_offset_x = v; }); });

    // --- 2. Cockpit & Comfort ---
    vr.heading(tr(pt, "Cockpit e Conforto", "Cockpit & Comfort"));
    vr.action(tr(pt, "Centralizar visão", "Recenter view"),
#if defined(__ANDROID__)
              tr(pt, "Botão Meta", "Meta button"),
#else
              "F9",
#endif
              tr(pt, "centralizar agora", "recenter now"),
              tr(pt, "Alinha a câmera e o banco exatamente para onde você está olhando agora.",
                 "Aligns the camera and cockpit seat to where you are looking right now."),
              [x] { x->recenter(); });
    vr.choice(tr(pt, "Modo das corridas", "Race view mode"),
              {tr(pt, "Tela virtual 2D", "Virtual 2D screen"), tr(pt, "Imersão 3D (VR)", "Full 3D (VR)")}, s.stereo,
              tr(pt, "Em 3D (VR) você dirige dentro da pista em escala real; tela virtual projeta o jogo plano.",
                 "Full 3D (VR) puts you inside the track at real scale; virtual screen renders flat."),
              [set](size_t i) { set([&](Settings& n) { n.stereo = i == 1; }); });
    vr.toggle(tr(pt, "Cockpit 3D padrão", "Default 3D cockpit"), s.default_cockpit,
              tr(pt, "Ligado", "On"), tr(pt, "Desligado", "Off"),
              tr(pt, "Mostra um painel e volante 3D genéricos na câmera interna para carros sem interior próprio.",
                 "Shows a generic 3D dashboard and steering wheel in the in-car view for cars without their own interior."),
              [set](bool on) { set([&](Settings& n) { n.default_cockpit = on; }); });
    vr.choice(tr(pt, "Horizonte na cabine", "In-car horizon"),
              {tr(pt, "Inclina com o carro", "Tilts with car"), tr(pt, "Horizonte nivelado", "Level horizon")}, s.level_horizon,
              tr(pt, "Horizonte nivelado reduz enjoo em curvas inclinadas, lombadas e zebras.",
                 "Level horizon reduces motion sickness on banked turns, crests and kerbs."),
              [set](size_t i) { set([&](Settings& n) { n.level_horizon = i == 1; }); });
    static constexpr float kGForce[] = {0.0f, 0.5f, 1.0f};
    size_t gfi = 1;
    for (size_t i = 0; i < std::size(kGForce); ++i)
        if (std::fabs(kGForce[i] - s.gforce_camera) < std::fabs(kGForce[gfi] - s.gforce_camera)) gfi = i;
    vr.choice(tr(pt, "Força-G na câmera", "Camera G-force"),
              {tr(pt, "Desligada", "Off"), tr(pt, "Sutil", "Subtle"), tr(pt, "Forte", "Strong")}, gfi,
              tr(pt, "Adiciona leve balanço da cabeça nas freadas e curvas para aumentar a sensação de velocidade.",
                 "Adds subtle head pitch and roll under braking and cornering for speed sensation."),
              [set](size_t i) { set([&](Settings& n) { n.gforce_camera = kGForce[i]; }); });
    vr.toggle(tr(pt, "Carroceria ao redor", "In-car body"), s.show_car,
              tr(pt, "Visível", "Shown"), tr(pt, "Oculta", "Hidden"),
              tr(pt, "Mostra capô, colunas e interior do carro ao redor do piloto na câmera interna.",
                 "Shows the hood, pillars and interior around you in the cockpit camera."),
              [set](bool on) { set([&](Settings& n) { n.show_car = on; }); });
    vr.choice(tr(pt, "Vidros internos", "In-car windows"),
              {tr(pt, "Transparentes", "Clear"), tr(pt, "Escuros", "Tinted")}, s.clear_windows ? 0 : 1,
              tr(pt, "Mantém o para-brisa limpo para máxima visibilidade da pista em VR.",
                 "Keeps the windshield clear for maximum track visibility in VR."),
              [set](size_t i) { set([&](Settings& n) { n.clear_windows = i == 0; }); });
    vr.choice(tr(pt, "Conversíveis", "Open-top convertibles"),
              {tr(pt, "Regra original", "Original rule"), tr(pt, "Sempre aberto", "Always open")}, s.always_open_top,
              tr(pt, "Mantém a capota sempre aberta em carros conversíveis mesmo em corridas com vários carros.",
                 "Keeps convertible tops down even in multi-car races."),
              [set](size_t i) { set([&](Settings& n) { n.always_open_top = i == 1; }); });
    vr.choice(tr(pt, "Posição do banco", "In-car seat"),
              {tr(pt, "Centralizado", "Center"), tr(pt, "Esquerda", "Left"), tr(pt, "Direita", "Right"),
               tr(pt, "Lado do motorista", "Driver's side")},
              size_t(s.seat_side),
              tr(pt, "Alinha o piloto no lado real do motorista ou centralizado no carro.",
                 "Places your head on the car's actual driver side or centered."),
              [set](size_t i) { set([&](Settings& n) { n.seat_side = gt3r::xr::SeatSide(i); }); });
    vr.slider(tr(pt, "Deslocamento lateral", "Seat side offset"), s.seat_offset, 0.1f, 0.6f, 0.02f,
              [](float v) { return metres(v, "%.2f m"); },
              tr(pt, "Distância do centro quando o banco está fixo à esquerda ou à direita.",
                 "Distance from centerline when seat is set to Left or Right."),
              [set](float v) { set([&](Settings& n) { n.seat_offset = v; }); })
        .enabled = s.seat_side == gt3r::xr::SeatSide::Left || s.seat_side == gt3r::xr::SeatSide::Right;
    vr.slider(tr(pt, "Altura do banco", "Seat height"), s.seat_height, -0.6f, 0.6f, 0.02f,
              [](float v) { return metres(v, "%+.2f m"); },
              tr(pt, "Ajusta a altura dos seus olhos em relação ao painel e ao capô.",
                 "Adjusts your eye height relative to the dashboard and hood."),
              [set](float v) { set([&](Settings& n) { n.seat_height = v; }); });
    vr.slider(tr(pt, "Distância do banco", "Seat forward"), s.seat_forward, -0.6f, 0.6f, 0.02f,
              [](float v) { return metres(v, "%+.2f m"); },
              tr(pt, "Aproxima ou afasta o banco do volante e do para-brisa.",
                 "Moves the seat closer to or further from the steering wheel."),
              [set](float v) { set([&](Settings& n) { n.seat_forward = v; }); });
    vr.choice(tr(pt, "Direção em VR", "VR steering"),
              {tr(pt, "Analógico", "Thumbstick"), tr(pt, "Volante virtual (grips)", "Virtual wheel (grips)")}, s.wheel,
              tr(pt, "Dirija pelo analógico ou segurando o volante no ar com os dois controles do Quest.",
                 "Steer with the thumbstick or grab the virtual wheel with both VR grips."),
              [set](size_t i) { set([&](Settings& n) { n.wheel = i == 1; }); });
    static constexpr int kDegrees[] = {180, 270, 360, 540, 900};
    size_t di = 0;
    for (size_t i = 0; i < std::size(kDegrees); ++i)
        if (s.wheel_degrees >= kDegrees[i]) di = i;
    vr.choice(tr(pt, "Giro do volante", "Wheel rotation"), {"180°", "270°", "360°", "540°", "900°"}, di,
              tr(pt, "Ângulo total de batente a batente ao usar o volante virtual.",
                 "Lock-to-lock angle when driving with the virtual VR wheel."),
              [set](size_t i) { set([&](Settings& n) { n.wheel_degrees = kDegrees[i]; }); })
        .enabled = s.wheel;
    static constexpr int kSteerSmooth[] = {0, 200, 350, 500, 700};
    size_t ssi = 0;
    for (size_t i = 0; i < std::size(kSteerSmooth); ++i)
        if (std::abs(kSteerSmooth[i] - s.steer_smooth_ms) < std::abs(kSteerSmooth[ssi] - s.steer_smooth_ms)) ssi = i;
    vr.choice(tr(pt, "Suavização da direção", "Smooth steering"),
              {tr(pt, "Desligada", "Off"), tr(pt, "Rápida (0,20 s)", "Fast (0.20s)"), tr(pt, "Média (0,35 s)", "Medium (0.35s)"),
               tr(pt, "Suave (0,50 s)", "Smooth (0.50s)"), tr(pt, "Pesada (0,70 s)", "Heavy (0.70s)")},
              ssi,
              tr(pt, "Amortece movimentos bruscos do analógico para curvas mais precisas em alta velocidade.",
                 "Smooths thumbstick inputs for steadier high-speed cornering."),
              [set](size_t i) { set([&](Settings& n) { n.steer_smooth_ms = kSteerSmooth[i]; }); })
        .enabled = !s.wheel;
    static constexpr int kBrakeSmooth[] = {0, 120, 180, 280};
    size_t bsi = 0;
    for (size_t i = 0; i < std::size(kBrakeSmooth); ++i)
        if (std::abs(kBrakeSmooth[i] - s.brake_smooth_ms) < std::abs(kBrakeSmooth[bsi] - s.brake_smooth_ms)) bsi = i;
    vr.choice(tr(pt, "Suavização do freio", "Smooth braking"),
              {tr(pt, "Desligada", "Off"), tr(pt, "Leve (0,12 s)", "Light (0.12s)"), tr(pt, "Média (0,18 s)", "Medium (0.18s)"),
               tr(pt, "Pesada (0,28 s)", "Heavy (0.28s)")},
              bsi,
              tr(pt, "Evita travar as rodas de uma vez ao apertar o gatilho de freio.",
                 "Prevents sudden wheel lockups when squeezing the brake trigger."),
              [set](size_t i) { set([&](Settings& n) { n.brake_smooth_ms = kBrakeSmooth[i]; }); });
    static constexpr int kThrottleSmooth[] = {0, 80, 120, 200};
    size_t tsi = 0;
    for (size_t i = 0; i < std::size(kThrottleSmooth); ++i)
        if (std::abs(kThrottleSmooth[i] - s.throttle_smooth_ms) < std::abs(kThrottleSmooth[tsi] - s.throttle_smooth_ms)) tsi = i;
    vr.choice(tr(pt, "Suavização do acelerador", "Smooth throttle"),
              {tr(pt, "Desligada", "Off"), tr(pt, "Leve (0,08 s)", "Light (0.08s)"), tr(pt, "Média (0,12 s)", "Medium (0.12s)"),
               tr(pt, "Pesada (0,20 s)", "Heavy (0.20s)")},
              tsi,
              tr(pt, "Dosagem mais progressiva ao acelerar saindo de curvas lentas.",
                 "Progressive throttle ramp when accelerating out of slow corners."),
              [set](size_t i) { set([&](Settings& n) { n.throttle_smooth_ms = kThrottleSmooth[i]; }); });
    vr.toggle(tr(pt, "Garagem 3D nos menus", "3D menu garage"), s.loft_room,
              tr(pt, "Ligada", "On"), tr(pt, "Desligada", "Off"),
              tr(pt, "Renderiza o ambiente da garagem 3D ao redor dos menus em VR.",
                 "Renders the 3D garage showroom around the menus in VR."),
              [set](bool on) { set([&](Settings& n) { n.loft_room = on; }); });
    vr.toggle(tr(pt, "Tela virtual curva", "Curved virtual screen"), s.curved_screen,
              tr(pt, "Curva", "Curved"), tr(pt, "Plana", "Flat"),
              tr(pt, "Curva a tela dos menus em torno da visão para leitura mais confortável.",
                 "Curves the menu screen around your view for easier reading."),
              [set](bool on) { set([&](Settings& n) { n.curved_screen = on; }); });
    vr.slider(tr(pt, "Curvatura da tela", "Screen curvature"), s.screen_curvature,
              gt3r::xr::ScreenTransform::kMinCurvature, gt3r::xr::ScreenTransform::kMaxCurvature, 0.05f,
              [](float v) {
                  char b[16];
                  std::snprintf(b, sizeof b, "%d%%", int(std::lround(v * 100.0f)));
                  return std::string(b);
              },
              tr(pt, "Intensidade da curvatura da tela virtual (100% acompanha a distância dos seus olhos).",
                 "Curvature strength of the virtual cinema screen (100% matches your eye distance)."),
              [set](float v) { set([&](Settings& n) { n.screen_curvature = v; }); })
        .enabled = s.curved_screen;
    vr.slider(tr(pt, "Tamanho da tela de menu", "Menu screen size"), s.screen_width, 1.2f, 6.0f, 0.2f,
              [](float v) { return metres(v); },
              tr(pt, "Largura física da tela virtual onde os menus aparecem no Quest.",
                 "Physical width of the virtual screen where menus appear."),
              [set](float v) { set([&](Settings& n) { n.screen_width = v; }); });
    vr.slider(tr(pt, "Distância da tela de menu", "Menu screen distance"), s.screen_distance, 1.0f, 6.0f, 0.2f,
              [](float v) { return metres(v); },
              tr(pt, "Distância entre seus olhos e a tela virtual de menus.",
                 "Distance between your eyes and the virtual menu screen."),
              [set](float v) { set([&](Settings& n) { n.screen_distance = v; }); });

    // --- 3. Advanced (technical VR & GPU knobs tucked cleanly into the collapsible drawer) ---
    SettingsList vr_adv;
    const std::vector<float>& rates = x->refresh_rates();
    if (!rates.empty()) {
        std::vector<std::string> names;
        size_t at = 0;
        for (size_t i = 0; i < rates.size(); ++i) {
            const int hz = int(std::lround(rates[i]));
            std::string label = std::to_string(hz) + " Hz";
            if (hz == 72) label += tr(pt, " (Qualidade)", " (Quality)");
            else if (hz == 90) label += tr(pt, " (Fluidez)", " (Smooth)");
            names.push_back(std::move(label));
            if (std::fabs(rates[i] - float(s.refresh_hz)) < std::fabs(rates[at] - float(s.refresh_hz))) at = i;
        }
        vr_adv.choice(tr(pt, "Taxa de atualização", "Refresh rate"), names, at,
                      tr(pt, "72 Hz dá mais folga de GPU para nitidez; 90 Hz prioriza fluidez de movimento.",
                         "72 Hz leaves GPU headroom for sharpness; 90 Hz maximizes motion fluidity."),
                      [set, rates](size_t i) { set([&](Settings& n) { n.refresh_hz = int(std::lround(rates[i])); }); });
    }
    static constexpr float kScales[] = {0.7f, 0.8f, 0.9f, 1.0f, 1.1f, 1.15f, 1.2f, 1.3f};
    size_t si = 0;
    for (size_t i = 0; i < std::size(kScales); ++i)
        if (std::fabs(kScales[i] - s.eye_scale) < std::fabs(kScales[si] - s.eye_scale)) si = i;
    vr_adv.choice(tr(pt, "Resolução por olho", "Eye resolution"),
                  {"70%", "80%", "90%", "100%", "110%", "115%", "120%", "130%"}, si,
                  tr(pt, "Multiplica a nitidez nativa das lentes do Quest. Valores acima de 100% exigem mais GPU.",
                     "Supersamples the headset lenses. Above 100% increases sharpness and GPU load."),
                  [set](size_t i) { set([&](Settings& n) { n.eye_scale = kScales[i]; }); })
        .tag = tr(pt, "ao reiniciar", "after restart");
    if (msaa_row) vr_adv.rows.push_back(std::move(*msaa_row));
    static constexpr int kScreenRes[] = {720, 1080, 1440};
    size_t sri = 1;
    for (size_t i = 0; i < std::size(kScreenRes); ++i)
        if (std::abs(kScreenRes[i] - s.screen_resolution) < std::abs(kScreenRes[sri] - s.screen_resolution)) sri = i;
    vr_adv.choice(tr(pt, "Qualidade da tela 2D", "2D screen quality"), {"720p", "1080p", "1440p"}, sri,
                  tr(pt, "Resolução da camada 2D dos menus e do painel de configurações no headset.",
                     "Resolution of the 2D menu and settings layer inside the headset."),
                  [set](size_t i) { set([&](Settings& n) { n.screen_resolution = kScreenRes[i]; }); });
    vr_adv.toggle(tr(pt, "Resolução dinâmica VR", "VR dynamic resolution"), s.dynamic_resolution,
                  tr(pt, "Ligada", "On"), tr(pt, "Desligada", "Off"),
                  tr(pt, "Reduz a escala 3D automaticamente se a GPU apertar em largadas cheias.",
                     "Automatically lowers 3D render scale if GPU load spikes on busy grids."),
                  [set](bool on) { set([&](Settings& n) { n.dynamic_resolution = on; }); });
    const size_t fi = size_t(std::clamp(s.foveation, 0, 3));
    vr_adv.choice(tr(pt, "Renderização foveada (FFR)", "Foveated rendering (FFR)"),
                  {tr(pt, "Desligado", "Off"), tr(pt, "Baixo", "Low"), tr(pt, "Médio", "Medium"), tr(pt, "Alto", "High")}, fi,
                  tr(pt, "Economiza GPU reduzindo resolução nas bordas da lente sem perda no centro da visão.",
                     "Saves GPU by lowering peripheral resolution while keeping the center sharp."),
                  [set](size_t i) { set([&](Settings& n) { n.foveation = int(i); }); })
        .enabled = x->foveation_supported();
    if (aniso_row) vr_adv.rows.push_back(std::move(*aniso_row));
    vr_adv.toggle(tr(pt, "Tom cinematográfico (AgX)", "Filmic tone (AgX)"), s.filmic_tone,
                  tr(pt, "Ligado", "On"), tr(pt, "Desligado", "Off"),
                  tr(pt, "Curva de cores moderna que evita estourar o céu e os reflexos do sol no asfalto.",
                     "Modern filmic tone curve that preserves sky and sun highlight detail."),
                  [set](bool on) { set([&](Settings& n) { n.filmic_tone = on; }); });
    const std::vector<std::pair<std::string, std::string>> runtimes = gt3r::xr::Session::runtime_choices();
    if (!runtimes.empty()) {
        std::vector<std::pair<std::string, std::string>> options{{"auto", tr(pt, "Automático", "Automatic")}};
        options.insert(options.end(), runtimes.begin(), runtimes.end());
        vr_adv.pick(tr(pt, "Software do headset", "Headset software"), options,
                    gt3r::to_lower(app.config().get("vr", "runtime").value_or("auto")),
                    tr(pt, "Escolhe o runtime OpenXR usado ao abrir o jogo no PC.",
                       "Selects the OpenXR runtime used on desktop VR."),
                    [a](const std::string& key) {
                        a->config().set("vr", "runtime", key);
                        a->save_config();
                    })
            .tag = tr(pt, "ao reiniciar", "after restart");
    }

    // Move any remaining non-VR display rows into Advanced so primary stays crisp and focused on VR.
    for (SettingsRow& r : primary.rows) vr_adv.rows.push_back(std::move(r));
    primary.rows = std::move(vr.rows);

    for (SettingsRow& r : advanced.rows) vr_adv.rows.push_back(std::move(r));
    if (x->eye(0).width > 0 && x->eye(0).height > 0) {
        vr_adv.info(tr(pt, "Resolução ativa por olho", "Active eye resolution"),
                    std::to_string(x->eye(0).width) + " x " + std::to_string(x->eye(0).height),
                    tr(pt, "Resolução real alocada para cada lente nesta sessão VR.",
                       "Actual render target resolution per eye in this VR session."));
    }
    if (!x->runtime_name().empty()) {
        vr_adv.info(tr(pt, "Runtime ativo", "Active runtime"), x->runtime_name(),
                    tr(pt, "Camada OpenXR ativa no headset.", "Active OpenXR runtime."));
    }
    if (driver_row) vr_adv.rows.push_back(std::move(*driver_row));
    advanced.rows = std::move(vr_adv.rows);
}

} // namespace gt4r

#endif // GT3R_XR
