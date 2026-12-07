// The app's settings: the display, the sound, the controls, the discs and saved games, the mods. The game's own Options keep the
// game's own settings (volumes, units, the race display, the picture, the aids, the button configurations). Kept in config.ini and
// applied at once, except where a row says when.

#include "gt4r/app/app.h"
#include "gt4r/formats/db/mod_cars.h"
#include "gt4r/formats/db/mod_makers.h"
#include "gt4r/app/app_identity.h"
#include "gt4r/app/online.h"
#include "gt4r/app/screen_saves.h"
#include "gt4r/app/settings_vr.h"
#include "gt4r/app/ui_lang.h"
#include "gt4r/app/page.h"
#include "gt4r/app/presence.h"
#include "gt4r/app/updates.h"
#include "gt4r/app/texture_dump.h"
#include "gt4r/input/player_controls.h"
#include "gt4r/settings/mod_files.h"
#include "formats/pcsx2_textures.h"

#include "base/file.h"
#include "base/log.h"
#include "base/log_file.h"
#include "gt3r_version.h"
#include "gt4r_version.h"
#include "platform/music_folder.h"
#include "platform/render_scale.h"
#include "platform/user_files.h"
#include "vfs/mod_archive.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <filesystem>
#include <thread>

namespace gt4r {

namespace detail {
bool is_race_active(const App* app);
} // namespace detail

namespace {

namespace fs = std::filesystem;
using gt3r::UiRect;
using Pointer = gt3r::PointerInput::Action;

constexpr SDL_DialogFileFilter kZipFilters[] = {{"Mods (.zip)", "zip"}, {"Todos os arquivos", "*"}};

std::string count_text(size_t n, const char* one, const char* many) { return std::to_string(n) + " " + (n == 1 ? one : many); }

// Reading a mod's archive and unpacking it, off the app's thread.
class InstallJob {
public:
    enum class Stage { Reading, Planned, Installing, Done, Failed };
    InstallJob(std::string path, std::string mods_dir, std::string staging) : mods_dir_(std::move(mods_dir)), staging_(std::move(staging)) {
        thread_ = std::thread([this, path = std::move(path)] {
            zip_ = gt3r::ZipArchive::open(path, &error_);
            if (zip_) plan_ = gt3r::plan_mod_install(*zip_, gt3r::platform::picked_file_name(path), mods_dir_, &error_);
            stage_.store(plan_ ? Stage::Planned : Stage::Failed, std::memory_order_release);
        });
    }
    ~InstallJob() {
        if (thread_.joinable()) thread_.join();
    }
    void install() {
        thread_.join();
        stage_ = Stage::Installing;
        thread_ = std::thread([this] {
            const bool ok = gt3r::install_mod_archive(*zip_, *plan_, mods_dir_, staging_, &progress_, &error_);
            stage_.store(ok ? Stage::Done : Stage::Failed, std::memory_order_release);
        });
    }
    Stage stage() const { return stage_.load(std::memory_order_acquire); }
    const gt3r::ModArchivePlan& plan() const { return *plan_; } // from Planned on
    const std::string& error() const { return error_; }         // once Failed
    float progress() const {
        const u64 total = progress_.total;
        return total ? float(double(progress_.done) / double(total)) : 0.0f;
    }

private:
    std::string mods_dir_, staging_, error_;
    std::atomic<Stage> stage_{Stage::Reading};
    std::thread thread_;
    std::unique_ptr<gt3r::ZipArchive> zip_;
    std::optional<gt3r::ModArchivePlan> plan_;
    gt3r::ModInstallProgress progress_;
};

class SettingsScreen : public Screen {
public:
    enum Page { kDisplay, kAudio, kControls, kViews, kDisc, kMods, kPages };
    static_assert(int(kDisplay) == kDisplayPage && int(kMods) == kModsPage && int(kDisc) == kDiscPage);

    SettingsScreen(App& app, int page, std::string install) : scripted_(app.scripted()), page_(std::clamp(page, 0, int(kPages) - 1)), install_(std::move(install)) {}

    bool menu_input_any_device() const override { return true; }
    // (nothing is taken in while a job reads the disc or the mods)
    bool takes_dropped_file(const std::string& path) const override { return dump_.running() || job_ || is_zip(path); }
    static bool is_zip(const std::string& path) { return path.size() > 4 && gt3r::to_lower(path.substr(path.size() - 4)) == ".zip"; }

    void on_event(App& app, const SDL_Event& e) override {
        if (e.type == SDL_EVENT_DROP_FILE && e.drop.data && is_zip(e.drop.data)) install(app, e.drop.data);
        // (back from a file manager: what was copied in or taken away)
        if (e.type == SDL_EVENT_WINDOW_FOCUS_GAINED) look_again_ = true;
    }

    void update(App& app, double) override {
        if (!install_.empty()) {
            const std::string path = std::move(install_);
            install_.clear();
            install(app, path);
        }
        poll(app);
        poll_music_pick(app);
        if (look_again_ && !job_ && !dump_.running()) {
            look_again_ = false;
            discs_known_ = false;
            // Avoid tearing down db_/sound_/vfs_ while a race screen is active underneath Settings.
            if (page_ == kMods && !detail::is_race_active(&app)) app.rescan_mods();
            if (page_ == kAudio) app.follow_music_folder(true); // (songs copied in meanwhile)
        }
        if (question_.open()) return question_.update(app);
        if (job_ && job_->stage() != InstallJob::Stage::Planned) return; // (unpacking: it waits)
        const MenuInput& m = app.menu();
        if (dump_.running()) {
            if (m.pressed(PadButton::Triangle)) dump_.cancel();
            return;
        }
        build(app);
        for (const Pointer& a : app.pointer()) {
            if (a.kind != Pointer::Kind::Click) continue;
            for (int i = 0; i < kPages; ++i)
                if (tabs_[i].contains(a.x, a.y)) return turn_to(app, i);
        }
        if (m.pressed(PadButton::Triangle)) return back(app);
        if (m.pressed(PadButton::L1) || m.pressed(PadButton::R1)) return turn_to(app, (page_ + (m.pressed(PadButton::R1) ? 1 : kPages - 1)) % kPages);
        if (on_tabs_) {
            if (m.horizontal()) return turn_to(app, (page_ + m.horizontal() + kPages) % kPages, true);
            if (m.vertical() > 0 || m.pressed(PadButton::Cross)) on_tabs_ = false;
            return;
        }
        const PageRows::Done done = rows_.update(app);
        if (done.above) on_tabs_ = true;
        build(app);
    }

    void render(App& app, Ui& ui) override {
        const bool pt = ui_pt(app.config());
        page_header(app, ui, tr(pt, "CONFIGURAÇÕES", "SETTINGS"), "GT4 Revisited " GT4R_VERSION, tr(pt, "< Voltar", "< Back"));
        const char* names[kPages] = {
#if GT3R_XR
            tr(pt, "VR e Vídeo", "VR & Display"),
#else
            tr(pt, "Vídeo", "Display"),
#endif
            tr(pt, "Áudio", "Audio"),
            tr(pt, "Controles", "Controls"),
            tr(pt, "Câmeras", "Views"),
            tr(pt, "Disco e Saves", "Disc & Saves"),
            "Mods",
        };
        float x = 20;
        for (int i = 0; i < kPages; ++i) {
            tabs_[i] = {x, 25, ui.tab_width(names[i]), 17};
            ui.tab(x, 25, 17, names[i], i == page_, on_tabs_ && i == page_);
            x += tabs_[i].w + 6;
        }
        ui.fill(20, 43, 600, 1, Color{56, 62, 84, 155});
        if (page_ == kMods && mod_.empty() && app.vfs() && app.vfs()->mods().empty())
            ui.text(30, 150, tr(pt, "Nenhum mod instalado.", "No mods are installed."), colors::kDim);
        rows_.render(ui, {20, 48, 600, 17 * 16 + 1}, !on_tabs_);
        if (!message_.empty()) ui.text(24, 327, Ui::elide(message_, 590), message_bad_ ? colors::kBad : colors::kGood);
        std::string hint = on_tabs_ ? std::string(tr(pt, "{Left/Right}: aba", "{Left/Right}: tab")) : rows_.hint(pt);
        hint += (hint.empty() ? "" : "  ") + std::string(on_tabs_ ? "" : tr(pt, "{L1} {R1}: abas  ", "{L1} {R1}: tabs  ")) +
                (mod_.empty() ? tr(pt, "{Triangle}: voltar", "{Triangle}: back") : tr(pt, "{Triangle}: lista", "{Triangle}: list"));
        ui.fill(0, ui.safe().bottom() - 17, ui.width(), 1, Color{56, 62, 84, 155});
        ui.footer(hint);
        if (job_ && (job_->stage() == InstallJob::Stage::Reading || job_->stage() == InstallJob::Stage::Installing))
            work(ui, job_->stage() == InstallJob::Stage::Reading ? tr(pt, "Lendo o pacote", "Reading archive") : tr(pt, "Instalando", "Installing"), job_->progress());
        if (dump_.running()) work(ui, std::string(tr(pt, "Salvando texturas (", "Saving textures (")) + std::to_string(dump_.saved()) + ")", dump_.progress(), tr(pt, "{Triangle}: parar", "{Triangle}: stop"));
        if (question_.open()) question_.render(ui);
    }

private:
    void turn_to(App& app, int page, bool keep_tabs = false) {
        if (page == page_) return;
        stop_preview(app);
        page_ = page, mod_.clear(), message_.clear(), song_list_ = false;
        rows_.selected = 0, rows_.scroll.first = 0;
        on_tabs_ = keep_tabs;
        look_again_ = (page == kMods && !detail::is_race_active(&app)) || page == kDisc;
    }
    void back(App& app) {
        if (song_list_) {
            song_list_ = false, rows_.selected = 0, rows_.scroll.first = 0;
            return;
        }
        if (!mod_.empty()) {
            mod_.clear(), message_.clear();
            rows_.selected = list_row_, rows_.scroll.first = list_first_;
            return;
        }
        stop_preview(app);
        app.pop();
    }
    void say(std::string text, bool bad = false) { message_ = std::move(text), message_bad_ = bad; }

    static void work(Ui& ui, const std::string& what, float done, const char* hint = nullptr) {
        ui.fill(0, 0, ui.width(), ui.height(), Color{0, 0, 0, 170});
        ui.fill_round(170, 150, 300, 60, 6, colors::kPanel);
        ui.text_center(162, what, colors::kText);
        ui.bar(190, 182, 260, 6, done, colors::kAccent);
        if (hint) ui.text_center(194, hint, colors::kDim);
    }

    void build(App& app) {
        rows_.rows.clear();
        switch (page_) {
        case kDisplay: {
            display(app);
            vr_display_rows(app, rows_); // (a headset's build: its rows first)
            PageRows lang;
            App* a = &app;
            lang.choice("Idioma / Language", {"Português (BR)", "English"}, ui_pt(app.config()) ? 0 : 1, [a](size_t i) {
                a->config().set("ui", "language", i == 1 ? "en" : "pt-br");
                a->save_config();
            });
            rows_.rows.insert(rows_.rows.begin(), lang.rows.begin(), lang.rows.end());
            return;
        }
        case kAudio: return song_list_ ? song_list(app) : audio(app);
        case kControls: return controls(app);
        case kViews: return views(app);
        case kDisc: return disc(app);
        default: return mod_.empty() ? mods(app) : mod(app);
        }
    }

    // --- Display ---

    void display(App& app) {
        App* a = &app;
        const bool pt = ui_pt(app.config());
        const settings::Video v = app.video();
        const auto set = [a](auto&& change) {
            settings::Video n = a->video();
            change(n);
            a->set_video(n);
        };
        if (!gt3r::platform::is_mobile()) // (phones and tablets: always the whole screen)
            rows_.choice(tr(pt, "Modo de tela", "Screen"), {tr(pt, "Janela", "Window"), tr(pt, "Tela cheia", "Full screen")}, v.fullscreen,
                         [set](size_t i) { set([&](auto& n) { n.fullscreen = i == 1; }); });
        {
            using gt3r::platform::Aspect;
            static constexpr Aspect kShapes[] = {Aspect::Fill, Aspect::Wide, Aspect::Classic};
            const size_t at = v.aspect == Aspect::Wide ? 1 : v.aspect == Aspect::Classic ? 2 : 0;
            rows_.choice(tr(pt, "Proporção", "Aspect ratio"), {tr(pt, "Preencher tela", "Fill screen"), "16:9", "4:3"}, at,
                         [set](size_t i) { set([&](auto& n) { n.aspect = kShapes[std::min<size_t>(i, 2)]; }); });
            // (Side by side needs a picture of 16:9 or wider: at 4:3 the halves are one above the other.)
            PageRow& r = rows_.choice(tr(pt, "Tela dividida (2P)", "Two-player split"),
                                      {tr(pt, "Horizontal", "Top and bottom"), tr(pt, "Lado a lado", "Side by side")}, v.split_side_by_side,
                                      [set](size_t i) { set([&](auto& n) { n.split_side_by_side = i == 1; }); });
            if (v.split_side_by_side && v.aspect == Aspect::Classic) r.tag = tr(pt, "horizontal em 4:3", "top and bottom at 4:3");
        }
        // (for mods drawn for a TV that stretches the console's 4:3 picture to 16:9: their pictures drawn narrow, each drawn wider)
        {
            using settings::Stretch;
            static constexpr Stretch kWays[] = {Stretch::Automatic, Stretch::On, Stretch::Off};
            const size_t at = v.stretch_16_9 == Stretch::On ? 1 : v.stretch_16_9 == Stretch::Off ? 2 : 0;
            // (Automatic: on while an enabled mod has pictures drawn narrow for a TV that stretches the console's picture)
            const std::string automatic = app.stretches_16_9() && v.stretch_16_9 == Stretch::Automatic
                                              ? tr(pt, "Automático (ativo para mods)", "Automatic (on for mods)")
                                              : tr(pt, "Automático", "Automatic");
            rows_.choice(tr(pt, "Esticar imagens para 16:9", "Stretch images to 16:9"),
                         {automatic, tr(pt, "Ligado", "On"), tr(pt, "Desligado", "Off")}, at,
                         [set](size_t i) { set([&](auto& n) { n.stretch_16_9 = kWays[std::min<size_t>(i, 2)]; }); });
        }
        rows_.choice("VSync", {tr(pt, "Menor atraso", "Lowest input delay"), tr(pt, "Sem rasgos", "No tearing")}, v.vsync,
                     [set](size_t i) { set([&](auto& n) { n.vsync = i == 1; }); });
        {
            const double hz = app.refresh_rate(), rate = settings::limited_rate(hz, true);
            const std::string all = hz > 0 ? std::string(tr(pt, "Do monitor (", "Display's (")) + std::to_string(int(std::lround(hz))) + " fps)"
                                           : tr(pt, "Do monitor", "Display's");
            const std::string less = rate > 0 ? std::to_string(int(std::lround(rate))) + " fps" : hz > 0 ? all : "60 fps";
            PageRow& r = rows_.choice(tr(pt, "Taxa de quadros", "Frame rate"), {all, less}, v.limit_60fps,
                                      [set](size_t i) { set([&](auto& n) { n.limit_60fps = i == 1; }); });
            if (hz > 0 && rate <= 0) r.enabled = false, r.value = all;
        }
        rows_.choice(tr(pt, "Contador de FPS", "Frame rate counter"), {tr(pt, "Oculto", "Hidden"), tr(pt, "Visível", "Shown")}, v.show_fps,
                     [set](size_t i) { set([&](auto& n) { n.show_fps = i == 1; }); });
        rows_.slider(tr(pt, "Gama", "Gamma"), v.gamma, gt3r::render::kGammaMin, gt3r::render::kGammaMax, gt3r::render::kGammaStep,
                     [pt](float g) {
                         char b[32];
                         std::snprintf(b, sizeof b, gt3r::render::gamma_changes(g) ? "%.2f" : tr(pt, "%.2f (padrão)", "%.2f (default)"), double(g));
                         return std::string(b);
                     },
                     [set](float g) { set([&](auto& n) { n.gamma = gt3r::render::gamma_changes(g) ? g : 1.0f; }); });
        PageRow& gamma = rows_.rows.back();
        gamma.other = [set] { set([](auto& n) { n.gamma = 1.0f; }); }, gamma.other_hint = tr(pt, "padrão", "default");
        gamma.enabled = app.gpu() != nullptr;

        const std::vector<int> levels = app.gpu() ? app.gpu()->msaa_levels() : std::vector<int>{1, 2, 4, 8};
        const int in_use = app.gpu() ? app.gpu()->msaa() : v.msaa;
        std::vector<std::string> names;
        size_t at = 0;
        for (size_t i = 0; i < levels.size(); ++i) {
            names.push_back(levels[i] > 1 ? std::to_string(levels[i]) + "x MSAA" : tr(pt, "Desligado", "None"));
            if (in_use >= levels[i]) at = i;
        }
        rows_.choice(tr(pt, "Antisserrilhamento", "Anti-aliasing"), names, at,
                     [set, levels](size_t i) { set([&](auto& n) { n.msaa = levels[i]; }); })
            .enabled = app.gpu() != nullptr;
        static constexpr int kAniso[] = {1, 2, 4, 8, 16};
        const int aniso = app.gpu() ? app.gpu()->anisotropy() : v.anisotropy;
        at = 0;
        for (size_t i = 0; i < 5; ++i)
            if (aniso >= kAniso[i]) at = i;
        rows_.choice(tr(pt, "Filtro anisotrópico", "Anisotropic filtering"), {tr(pt, "Desligado", "None"), "2x", "4x", "8x", "16x"}, at,
                     [set](size_t i) { set([&](auto& n) { n.anisotropy = kAniso[i]; }); })
            .enabled = app.gpu() && app.gpu()->anisotropy_supported();
        int pw = 0, ph = 0;
        SDL_GetWindowSizeInPixels(app.window(), &pw, &ph);
        const float automatic = gt3r::platform::auto_render_scale(pw, ph, gt3r::platform::is_mobile());
        const std::vector<settings::Resolution> sizes = settings::resolutions(automatic, v.dynamic_resolution ? std::max(automatic, gt3r::platform::dynamic_ceiling(pw, ph)) : automatic,
                                                                              gt3r::platform::supersample_limit(float(pw), float(ph)));
        names.clear();
        for (const settings::Resolution& r : sizes) {
            std::string label = r.name;
            if (pt) {
                if (label.rfind("Automatic (up to ", 0) == 0) label = "Automática (até " + label.substr(17);
                else if (label.rfind("Automatic (", 0) == 0) label = "Automática (" + label.substr(11);
            }
            names.push_back(std::move(label));
        }
        rows_.choice(tr(pt, "Resolução 3D", "3D resolution"), names, settings::resolution_index(sizes, v.render_scale),
                     [set, sizes](size_t i) { set([&](auto& n) { n.render_scale = sizes[i].scale; }); })
            .enabled = app.gpu() != nullptr;
        std::string lowered = tr(pt, "Reduz se a GPU pesar", "Lowered if GPU is slow");
        if (const auto* d = app.dynamic_scale()) lowered += std::string(tr(pt, " (agora ", " (now ")) + settings::percent(d->scale()) + ")";
        rows_.choice(tr(pt, "Resolução dinâmica", "Dynamic resolution"), {tr(pt, "Fixa", "Never lowered"), lowered}, v.dynamic_resolution,
                     [set](size_t i) { set([&](auto& n) { n.dynamic_resolution = i == 1; }); })
            .enabled = app.gpu() != nullptr;
        rows_.choice(tr(pt, "Carros nos menus", "Cars in menus"),
                     {tr(pt, "640x448 (original)", "640x448 (console)"), tr(pt, "Resolução 3D", "3D resolution")}, v.sharp_menu_models,
                     [set](size_t i) { set([&](auto& n) { n.sharp_menu_models = i == 1; }); })
            .enabled = app.gpu() != nullptr;

        rows_.choice(tr(pt, "Rodas de showroom na corrida", "Showroom wheels in races"),
                     {tr(pt, "Desligado", "Off"), tr(pt, "Ligado", "On")}, v.showroom_wheels,
                     [set](size_t i) { set([&](auto& n) { n.showroom_wheels = i == 1; }); });
        rows_.choice(tr(pt, "Telas de carregamento", "Loading screens"),
                     {tr(pt, "Rápidas", "Quick"), tr(pt, "Originais", "Original")}, !v.quick_loading,
                     [set](size_t i) { set([&](auto& n) { n.quick_loading = i == 0; }); });

        std::vector<std::pair<std::string, std::string>> gpus{{"0", tr(pt, "Automático", "Automatic")}};
#if GT3R_GLES
#ifdef SDL_PLATFORM_WINDOWS
        gpus.emplace_back("1", "OpenGL ES (ANGLE)"), gpus.emplace_back("2", tr(pt, "OpenGL ES (driver)", "OpenGL ES (driver)"));
#else
        gpus.emplace_back("1", "OpenGL ES");
#endif
#endif
        gpus.emplace_back("3", tr(pt, "Nenhum (somente 2D)", "None (2D only)"));
        PageRow& gpu = rows_.pick(tr(pt, "Renderizador 3D", "3D renderer"), gpus, std::to_string(int(v.gpu)),
                                  [set](const std::string& s) { set([&](auto& n) { n.gpu = settings::Gpu(std::atoi(s.c_str())); }); });
        if (app.renderer_needs_restart()) gpu.tag = tr(pt, "ao reiniciar", "after a restart");
#if GT3R_GLES
        if (app.gpu() && app.gpu()->gles()) rows_.info(tr(pt, "Driver gráfico", "Graphics driver"), gt3r::render::gles::description());
        else
#endif
            rows_.info(tr(pt, "Driver gráfico", "Graphics driver"), driver_name(app));
    }

    static std::string driver_name(App& app) {
        std::string d = app.gpu() ? app.gpu()->driver_name() : SDL_GetRendererName(app.renderer());
        return d == "metal" ? "Metal" : d == "vulkan" ? "Vulkan" : d == "direct3d12" ? "Direct3D 12" : d;
    }

    // --- Audio ---

    void audio(App& app) {
        App* a = &app;
        const bool pt = ui_pt(app.config());
        const App::Sound s = app.sound_settings();
        const auto set = [a](auto&& change) {
            App::Sound n = a->sound_settings();
            change(n);
            a->set_sound(n);
        };
        std::vector<std::pair<std::string, std::string>> devices{{"", tr(pt, "Padrão do sistema", "System default")}};
        for (const std::string& d : gt3r::AudioEngine::playback_devices()) devices.emplace_back(d, d);
        if (std::none_of(devices.begin(), devices.end(), [&](const auto& d) { return d.first == s.device; }))
            devices.emplace_back(s.device, s.device + tr(pt, " (desconectado)", " (not connected)"));
        rows_.pick(tr(pt, "Dispositivo de saída", "Output device"), devices, s.device,
                   [set](const std::string& d) { set([&](auto& n) { n.device = d; }); });
        rows_.slider(tr(pt, "Volume da música", "Music volume"), s.music, 0, 1, 0.05f, settings::percent, [this, set, a](float v) {
            set([&](auto& n) { n.music = v; });
            preview(*a);
        });
        rows_.slider(tr(pt, "Volume dos efeitos", "Effects volume"), s.effects, 0, 1, 0.05f, settings::percent, [set, a](float v) {
            set([&](auto& n) { n.effects = v; });
            if (audio::AppSound* sound = a->sound()) sound->menu().play("ok");
        });
        rows_.choice(tr(pt, "Áudio traseiro", "Sounds behind you"),
                     {tr(pt, "Estéreo simples", "Plain stereo"), tr(pt, "Original do console (surround)", "Console surround cue")}, s.rear_cue,
                     [set](size_t i) { set([&](auto& n) { n.rear_cue = i == 1; }); });
        {
            const std::string dsp_cfg = app.config().get("audio", "engine_dsp").value_or("on");
            const bool engine_dsp = dsp_cfg != "off" && dsp_cfg != "0" && dsp_cfg != "false";
            rows_.choice(tr(pt, "Ronco encorpado (DSP)", "Enhanced engine DSP"),
                         {tr(pt, "Desligado", "Off"), tr(pt, "Ligado", "On")}, engine_dsp,
                         [a](size_t i) {
                             const bool on = i == 1;
                             a->config().set("audio", "engine_dsp", on ? "on" : "off");
                             a->save_config();
                             a->audio().voices().set_engine_dsp(on);
                         });
            const std::optional<std::string> hrtf_cfg = app.config().get("audio", "hrtf");
#if GT3R_XR
            const bool hrtf_default = app.xr() != nullptr;
#else
            const bool hrtf_default = false;
#endif
            const bool hrtf_on = hrtf_cfg ? (*hrtf_cfg != "off" && *hrtf_cfg != "0" && *hrtf_cfg != "false") : hrtf_default;
            rows_.choice(tr(pt, "Áudio espacial 3D (HRTF)", "3D spatial audio (HRTF)"),
                         {tr(pt, "Desligado", "Off"), tr(pt, "Ligado", "On")}, hrtf_on,
                         [a](size_t i) {
                             const bool on = i == 1;
                             a->config().set("audio", "hrtf", on ? "on" : "off");
                             a->save_config();
                             a->audio().voices().set_hrtf(on);
                         });
        }
        your_music(app);
    }

    // Your music (audio/your_music.h): the songs' source, the next race's first song, the folder, what is in it, the pause's song.
    void your_music(App& app) {
        App* a = &app;
        const bool pt = ui_pt(app.config());
        audio::YourMusic& music = app.your_music();
        const gt3r::race::MusicLibrary& lib = music.library();
        const auto keep = [a](const char* key, const char* value) {
            a->config().set("music", key, value);
            a->save_config();
        };
        rows_.heading(tr(pt, "Suas músicas (MP3, FLAC, WAV e Ogg)", "Your music (MP3, FLAC, WAV and Ogg)"));
        static constexpr audio::SongSource kSources[] = {audio::SongSource::Game, audio::SongSource::Yours, audio::SongSource::Both};
        const size_t source = music.source() == audio::SongSource::Game ? 0 : music.source() == audio::SongSource::Yours ? 1 : 2;
        PageRow& src = rows_.choice(tr(pt, "Músicas nas corridas", "Race songs"),
                                    {tr(pt, "Trilha do jogo", "Game soundtrack"), tr(pt, "Suas músicas", "Your songs"),
                                     tr(pt, "Ambas misturadas", "Both, mixed")},
                                    source, [a, keep](size_t i) {
                                        a->your_music().set_source(kSources[std::min<size_t>(i, 2)]);
                                        keep("source", std::string(audio::song_source_name(kSources[std::min<size_t>(i, 2)])).c_str());
                                    });
        if (source != 0 && !lib.has_songs()) src.tag = tr(pt, "usa a do jogo sem faixas", "game list until songs found");
        rows_.choice(tr(pt, "Próxima corrida começa com", "Next race starts with"),
                     {tr(pt, "Próxima música", "Next song"), tr(pt, "Mesma música", "Same song")}, music.same_song(),
                     [a, keep](size_t i) {
                         a->your_music().set_same_song(i == 1);
                         keep("next_race", i == 1 ? "same" : "next");
                     });
        // Phones and tablets: a chosen folder by its name (its path is long), the game's as the Files app shows it.
        const bool mobile = gt3r::platform::is_mobile(), chosen = app.music_folder_chosen();
        std::string shown = app.music_folder();
        while (shown.size() > 1 && (shown.back() == '/' || shown.back() == '\\')) shown.pop_back();
        if (mobile) shown = shown.substr(shown.find_last_of("/\\") + 1);
        PageRow& folder = rows_.action(tr(pt, "Pasta de músicas", "Music folder"),
                                       chosen ? shown : mobile ? "GT4 Revisited > music" : tr(pt, "pasta music nos dados", "music in data folder"),
                                       tr(pt, "escolher outra", "choose another"), [this, a] { choose_music_folder(*a); });
        if (chosen) folder.other = [a] { a->set_music_folder(""); }, folder.other_hint = tr(pt, "pasta padrão", "default folder");
        if (!mobile || !chosen)
            rows_.action(tr(pt, "Abrir pasta de músicas", "Open music folder"), "",
                         mobile ? tr(pt, "no app Arquivos", "in Files app") : tr(pt, "copiar músicas", "copy songs in"),
                         [this, a] { show(*a, a->music_folder()); });
        // Android: reading audio files not allowed (refused, or turned off in its settings).
        if (music_refused_ || (chosen && !app.music_access()))
            rows_.action(tr(pt, "Permitir acesso a músicas", "Allow music access"),
                         tr(pt, "Permissões > Música e áudio", "Permissions > Music and audio"),
                         tr(pt, "abrir ajustes do Android", "open Android settings"), [this, pt] {
                             if (!gt3r::platform::open_app_settings())
                                 say(tr(pt, "Não foi possível abrir os ajustes do Android", "Could not open Android settings"), true);
                         });
        std::string songs = lib.scanning() ? tr(pt, "procurando músicas...", "scanning...")
                          : lib.has_songs() ? count_text(lib.songs().size(), tr(pt, "faixa", "song"), tr(pt, "faixas", "songs"))
                                            : tr(pt, "nenhuma ainda", "none yet");
        if (!lib.scanning()) {
            if (chosen && !app.music_access()) songs = tr(pt, "acesso a músicas bloqueado", "music access is off");
            else if (!lib.folder_found() && !app.music_folder().empty() && !lib.has_songs()) songs = tr(pt, "pasta não encontrada", "folder not found");
            else if (lib.capped()) songs += tr(pt, " (limite atingido)", " (first ones kept)");
            // Files in other formats (AAC, Opus...) and damaged ones are skipped: said, as they are missing.
            if (const size_t skipped = lib.unplayable() + lib.broken())
                songs += ", " + count_text(skipped, tr(pt, "arquivo ignorado", "file skipped"), tr(pt, "arquivos ignorados", "files skipped")) + " (" +
                         (lib.broken() ? tr(pt, "corrompido ou formato não suportado)", "damaged or unsupported format)")
                                       : tr(pt, "use MP3, FLAC, WAV ou Ogg)", "not MP3, FLAC, WAV or Ogg)"));
        }
        rows_.action(tr(pt, "Faixas", "Songs"), songs, tr(pt, "procurar novas músicas", "rescan folder"), [a] { a->your_music().rescan(); });
        if (lib.has_songs()) {
            const std::string checked = std::to_string(music.playlist().checked_count()) + tr(pt, " de ", " of ") +
                                        std::to_string(lib.songs().size()) + tr(pt, " na lista", " on list");
            rows_.action(tr(pt, "Lista de músicas", "Your song list"), checked, tr(pt, "marcar ou desmarcar", "check or uncheck"),
                         [this] { song_list_ = true, rows_.selected = 0, rows_.scroll.first = 0; });
        }
        rows_.choice(tr(pt, "Música na pausa da corrida", "Song on race pause"),
                     {tr(pt, "Oculta", "Hidden"), tr(pt, "Mostrar título e pular com {L1} {R1}", "Show title and {L1} {R1} to skip")},
                     app.show_song(), [keep](size_t i) { keep("show_song", i ? "on" : "off"); });
    }

    // The player's songs, each checked (on the list) or not.
    void song_list(App& app) {
        App* a = &app;
        const bool pt = ui_pt(app.config());
        audio::YourMusic& music = app.your_music();
        rows_.heading(tr(pt, "Suas músicas (as marcadas tocam nas corridas)", "Your songs (checked songs play in races)"));
        for (const gt3r::race::CustomSong& song : music.library().songs()) {
            const bool on = music.playlist().checked(song.id);
            std::string label = song.title.empty() ? song.rel : song.title;
            if (!song.artist.empty()) label += " / " + song.artist;
            PageRow& r = rows_.action(Ui::elide(label, 420), on ? tr(pt, "na lista", "on list") : tr(pt, "fora", "off"),
                                      on ? tr(pt, "remover da lista", "remove") : tr(pt, "colocar na lista", "add"),
                                      [a, id = song.id, on] { a->your_music().set_checked(id, !on); });
            r.bad = !on;
        }
    }

    void choose_music_folder(App& app) {
        if (music_picking_) return;
        const bool pt = ui_pt(app.config());
        if (app.scripted()) { // (a scripted run's answer: GT4R_DIALOG)
            if (const char* path = SDL_getenv("GT4R_DIALOG")) app.set_music_folder(path);
            return;
        }
        if (!gt3r::platform::start_folder_pick(app.window(), app.music_folder(), gt3r::platform::FolderUse::Music))
            return say(tr(pt, "Não foi possível abrir o seletor de pastas", "Could not open folder picker"), true);
        music_picking_ = true;
    }

    void poll_music_pick(App& app) {
        if (pack_picking_) return;
        // (also a picker left open by an earlier Settings page: answered here)
        const std::optional<gt3r::platform::FolderAnswer> answer = gt3r::platform::take_folder_pick();
        if (!answer) return;
        const bool pt = ui_pt(app.config());
        music_picking_ = false;
        using Kind = gt3r::platform::FolderAnswer::Kind;
        music_refused_ = answer->kind == Kind::NoAccess;
        switch (answer->kind) {
        case Kind::Picked: app.set_music_folder(answer->path); return;
        case Kind::Cancelled: break;
        case Kind::NoAccess: say(tr(pt, "Acesso a músicas negado: use 'Permitir acesso a músicas' para abrir os ajustes", "Music access denied: use 'Allow music access' to open settings"), true); break;
        case Kind::Elsewhere: say(tr(pt, "Escolha uma pasta local do aparelho ou cartão de memória (não na nuvem)", "Choose a local folder on this device or SD card (not cloud drive)"), true); break;
        default: say(tr(pt, "Não foi possível abrir o seletor de pastas", "Could not open folder picker"), true); break;
        }
        app.follow_music_folder(false); // (access may have been allowed before a cancel)
    }
    // The menus' music while its volume is changed.
    void preview(App& app) {
        if (previewing_) return;
        if (audio::AppSound* sound = app.sound(); sound && sound->menu().start_music("arcade")) previewing_ = true;
    }
    void stop_preview(App& app) {
        if (!previewing_) return;
        previewing_ = false;
        if (audio::AppSound* sound = app.sound()) sound->menu().stop_music();
    }

    // --- Controls ---

    void controls(App& app) {
        App* a = &app;
        const bool pt = ui_pt(app.config());
        gt3r::InputManager& in = app.input();
        // (a touch screen's on-screen controls are player 1's whenever no controller is)
        const std::string first = in.device_name(0);
        rows_.action(tr(pt, "Controles do Jogador 1", "Player 1 controls"),
                     app.touch_ui() && first == "Keyboard" ? std::string(tr(pt, "Tela sensível ao toque", "Touch screen")) : first,
                     tr(pt, "abrir", "open"), [a] { a->push(make_controls_screen(*a, 0)); });
        rows_.action(tr(pt, "Controles do Jogador 2", "Player 2 controls"), in.device_name(1),
                     tr(pt, "abrir", "open"), [a] { a->push(make_controls_screen(*a, 1)); });
        const auto keep = [a] {
            input::save_config(a->input(), a->config());
            a->save_config();
        };
        if (!gt3r::platform::is_mobile()) // (a phone's app in the background stops)
            rows_.choice(tr(pt, "Outra janela na frente", "Another window in front"),
                         {tr(pt, "Pausa a corrida", "Race pauses"), tr(pt, "Controles seguem ativos", "Controllers keep driving")},
                         in.background(), [&in, keep](size_t i) { in.set_background(i == 1), keep(); });
#ifdef SDL_PLATFORM_WINDOWS
        PageRow& xbox = rows_.choice(tr(pt, "Controles Xbox", "Xbox controllers"),
                                     {"XInput", tr(pt, "Raw Input (vibração nos gatilhos)", "Raw Input (trigger motors)")},
                                     in.xbox_rawinput(), [&in, keep](size_t i) { in.set_xbox_rawinput(i == 1), keep(); });
        if (const char* started = SDL_GetHint(SDL_HINT_JOYSTICK_RAWINPUT); started && in.xbox_rawinput() != (*started == '1'))
            xbox.tag = tr(pt, "ao reiniciar", "after a restart");
#endif
        if (app.touch_ui()) touch(app);
        rows_.heading(tr(pt, "Conectados", "Connected"));
        const std::vector<std::string> names = in.device_names();
        for (const std::string& n : names) rows_.info(n, "");
        if (names.empty()) rows_.info(app.touch_ui() ? tr(pt, "Somente tela sensível ao toque", "Touch screen only") : tr(pt, "Somente teclado", "Keyboard only"), "");
    }

    // Phones and tablets: the on-screen controls (the shared engine's, input/touch_controls.h) and the phone's own vibration.
    void touch(App& app) {
        App* a = &app;
        const bool pt = ui_pt(app.config());
        const gt3r::TouchConfig c = app.touch_config();
        using TC = gt3r::TouchConfig;
        const auto set = [a, c](const std::function<void(TC&)>& change) {
            TC n = c;
            change(n);
            a->set_touch_config(n);
        };
        const auto percent = [](float v) { return std::to_string(int(std::lround(v * 100))) + "%"; };
        rows_.heading(tr(pt, "Tela sensível ao toque", "Touch screen"));
        rows_.action(tr(pt, "Layout dos botões", "Layout"), "", tr(pt, "posicionar, redimensionar e ocultar", "place, size and hide"),
                     [a] { a->push(make_touch_editor_screen()); });
        rows_.choice(tr(pt, "Controles na tela", "On-screen controls"),
                     {tr(pt, "Ao tocar", "Shown on touch"), tr(pt, "Sempre visíveis", "Always shown"), tr(pt, "Ocultos", "Never shown")},
                     size_t(c.mode), [set](size_t i) { set([&](TC& n) { n.mode = TC::Mode(i); }); });
        rows_.choice(tr(pt, "Direção", "Steering"),
                     {tr(pt, "Arrastar na metade esquerda", "Drag left half"), tr(pt, "Inclinar o aparelho", "Tilt device"),
                      tr(pt, "Botões esquerda e direita", "Left & right buttons")},
                     size_t(c.steering), [set](size_t i) { set([&](TC& n) { n.steering = TC::Steering(i); }); });
        rows_.choice(tr(pt, "Pedais", "Pedals"),
                     {tr(pt, "Mais alto, mais força", "Higher = harder"), tr(pt, "Conforme pressão do toque", "Touch pressure"),
                      tr(pt, "Sempre no máximo", "Always full")},
                     size_t(c.pedals), [set](size_t i) { set([&](TC& n) { n.pedals = TC::Pedals(i); }); });
        rows_.slider(tr(pt, "Arrasto para esterço total", "Steering drag range"), c.steer_range, 0.03f, 0.5f, 0.01f,
                     [percent, pt](float v) { return percent(v) + tr(pt, " da tela", " of screen"); },
                     [set](float v) { set([&](TC& n) { n.steer_range = v; }); });
        rows_.slider(tr(pt, "Inclinação para esterço total", "Tilt for full lock"), c.tilt_range, 10, 90, 1,
                     [](float v) { return std::to_string(int(std::lround(v))) + "°"; },
                     [set](float v) { set([&](TC& n) { n.tilt_range = v; }); });
        rows_.choice(tr(pt, "Olhar ao redor", "Look around"),
                     {tr(pt, "Desligado", "Off"), tr(pt, "Arrastar na área livre", "Drag open screen")}, c.look,
                     [set](size_t i) { set([&](TC& n) { n.look = i == 1; }); });
        rows_.slider(tr(pt, "Opacidade dos controles", "Controls opacity"), c.opacity, 0.05f, 1, 0.05f, percent,
                     [set](float v) { set([&](TC& n) { n.opacity = v; }); });
        rows_.slider(tr(pt, "Tamanho dos controles", "Controls size"), c.size, 0.6f, 1.6f, 0.05f, percent,
                     [set](float v) { set([&](TC& n) { n.size = v; }); });
        rows_.choice(tr(pt, "Lado dos pedais", "Pedals side"),
                     {tr(pt, "Direita (direção à esquerda)", "Right (steering left)"),
                      tr(pt, "Esquerda (direção à direita)", "Left (steering right)")},
                     c.left_handed, [set](size_t i) { set([&](TC& n) { n.left_handed = i == 1; }); });
        if (gt3r::InputManager::phone_vibration_available()) {
            gt3r::InputManager& in = app.input();
            rows_.choice(tr(pt, "Vibração do aparelho", "Phone vibration"),
                         {tr(pt, "Desligada", "Off"), tr(pt, "Quando o controle não vibra", "When controller has no motor")},
                         in.phone_vibration(), [a, &in](size_t i) {
                             in.set_phone_vibration(i == 1);
                             input::save_config(a->input(), a->config());
                             a->save_config();
                         });
        }
    }

    // --- Views & replays ---

    // The race reads these from the config as it starts and as its pause closes (race/replay_effects.h). `otherwise`:
    // the value while the config has none of `options`.
    void config_row(App& app, const char* label, const char* section, const char* key, const std::vector<std::pair<std::string, std::string>>& options, const char* otherwise) {
        App* a = &app;
        std::string now = gt3r::to_lower(app.config().get(section, key).value_or(otherwise));
        if (std::none_of(options.begin(), options.end(), [&](const auto& o) { return o.first == now; })) now = otherwise;
        rows_.pick(label, options, now, [a, section, key](const std::string& v) {
            a->config().set(section, key, v);
            a->save_config();
            a->log_display(); // (the replays' passes are among its settings)
        });
    }

    void views(App& app) {
        const bool pt = ui_pt(app.config());
        rows_.heading(tr(pt, "Corridas", "Races"));
        config_row(app, tr(pt, "Câmeras disponíveis", "Views"), "cameras", "race_views",
                   {{"original", tr(pt, "As três do jogo", "Game's three")}, {"all", tr(pt, "Todas", "All")}}, "original");
        config_row(app, tr(pt, "Câmera interna", "In-car camera"), "cameras", "in_car_shake",
                   {{"off", tr(pt, "Estável", "Steady")}, {"on", tr(pt, "Tremer como no jogo", "Original shake")}}, "on");
        rows_.heading("Replays");
        const std::vector<std::pair<std::string, std::string>> drawn{{"off", tr(pt, "Desligado", "Off")},
                                                                     {"on", tr(pt, "Original do jogo", "Original")}};
        config_row(app, tr(pt, "Distorção de calor", "Heat haze"), "video", "heat_haze", drawn, "off");
        config_row(app, tr(pt, "Vinheta", "Vignette"), "video", "replay_vignette", drawn, "on");
        config_row(app, tr(pt, "Rastro de movimento", "Motion trail"), "video", "replay_trail", drawn, "on");
        config_row(app, tr(pt, "Profundidade de campo", "Depth of field"), "video", "depth_of_field",
                   {{"off", tr(pt, "Desligado", "Off")}, {"standard", tr(pt, "Padrão", "Standard")}, {"high", tr(pt, "Alta", "High")}}, "high");
        if (!app.gpu())
            for (PageRow& r : rows_.rows) r.enabled = false;
    }

    // --- Disc & saves ---

    void disc(App& app) {
        App* a = &app;
        const bool pt = ui_pt(app.config());
        if (!discs_known_) {
            discs_known_ = true;
            discs_.clear();
            for (const std::string& p : app.recent_discs()) discs_.push_back({p, p.find("://") != std::string::npos || gt3r::host_path_exists(p), app.disc_record(p)});
        }
        const std::string current = app.disc() ? app.config().get("game", "disc").value_or("") : "";
        if (app.disc()) {
            const DiscInfo& d = app.disc()->info();
            rows_.info(tr(pt, "Disco", "Disc"), d.description + (d.serial.empty() ? std::string() : ", " + d.key + " v" + d.version));
            rows_.info(tr(pt, "Arquivos", "Files"),
                       d.verified ? tr(pt, "versão verificada", "verified release")
                       : d.modified ? tr(pt, "cópia modificada de versão verificada", "modified copy of verified release")
                                    : tr(pt, "versão não verificada", "unverified release"));
            if (d.problem.empty()) rows_.info(tr(pt, "Imagem", "Image"), tr(pt, "completa", "complete"));
            else {
                PageRow& r = rows_.info(tr(pt, "Imagem", "Image"), tr(pt, "incompleta", "incomplete"));
                r.bad = true;
                for (const std::string& line : Ui::wrap(d.problem, 560)) rows_.info(line, "");
            }
        }
        rows_.action(tr(pt, "Abrir imagem de disco", "Open disc image"), tr(pt, ".iso ou .chd", ".iso or .chd"),
                     tr(pt, "escolher arquivo", "choose file"), [a] { a->show_open_dialog(); });
        if (!app.last_error().empty()) {
            rows_.info(tr(pt, "Não foi possível abrir o último disco", "Last disc could not be opened"), "").bad = true;
            for (const std::string& line : Ui::wrap(app.last_error(), 560)) rows_.info(line, "");
        }
        if (!discs_.empty()) rows_.heading(tr(pt, "Discos recentes", "Recent discs"));
        for (const Known& k : discs_) {
            const bool open = !current.empty() && gt3r::platform::same_disc_path(k.path, current);
            const std::string what = k.record ? k.record->description + (k.record->modified ? tr(pt, ", modificado", ", modified") : "") : std::string();
            PageRow& r = rows_.action(gt3r::platform::disc_file_name(k.path),
                                      open ? tr(pt, "em uso", "in use") : !k.there ? tr(pt, "não encontrado", "not found") : what,
                                      open || !k.there ? "" : tr(pt, "abrir", "open"), [a, open, k] {
                                          if (!open && k.there) a->request_disc(k.path);
                                      });
            r.bad = !k.there;
            r.other = [this, a, path = k.path] { a->forget_disc(path), discs_known_ = false; }, r.other_hint = tr(pt, "tirar da lista", "remove");
        }
        rows_.heading("Saves");
        PageRow& saves = rows_.action(tr(pt, "Pasta de saves", "Save folder"),
                                      app.save_dir_chosen() ? app.save_dir() : std::string(tr(pt, "pasta de dados", "data folder")),
                                      tr(pt, "escolher outra", "choose another"), [this, a] { folder_.open_folder(*a); });
        if (app.save_dir_chosen()) saves.other = [this, a] { use_save_folder(*a, ""); }, saves.other_hint = tr(pt, "pasta de dados", "data folder");
        rows_.action(tr(pt, "Jogos salvos", "Saved games"), "", tr(pt, "abrir lista", "open list"), [a] { a->push(make_saves_screen(*a)); });
        // The server the races over the internet meet through (the offered one until another or none is chosen; the Multi-LAN
        // Race's page takes a name typed).
        rows_.heading(tr(pt, "Corridas online", "Online races"));
        {
            const std::string now = online_server(app.config());
            std::vector<std::pair<std::string, std::string>> servers{{"", tr(pt, "nenhum", "none")}, {kOfferedServer, kOfferedServer}};
            if (!now.empty() && now != kOfferedServer) servers.emplace_back(now, now);
            rows_.pick(tr(pt, "Servidor online", "Internet server"), servers, now, [a](const std::string& v) {
                a->config().set("online", "server", v);
                a->save_config();
            });
        }
        updates_rows(app);
        rows_.heading(tr(pt, "Aplicativo", "This app"));
        rows_.choice(tr(pt, "Iniciar em", "Starts in"),
                     {tr(pt, "No jogo", "The game"), tr(pt, "Tela inicial", "Home screen")},
                     app.config().get("game", "start").value_or("game") == "hub", [a](size_t i) {
                         a->config().set("game", "start", i ? "hub" : "game");
                         a->save_config();
                     });
        rows_.action(tr(pt, "Pasta de dados", "Data folder"), app.data_dir(), tr(pt, "abrir pasta", "open"), [this, a] { show(*a, a->data_dir()); });
        rows_.action(tr(pt, "Capturas de tela (F12)", "Screenshots (F12)"), "", tr(pt, "abrir pasta", "open folder"), [this, a] {
            SDL_CreateDirectory((a->data_dir() + "screenshots").c_str());
            show(*a, a->data_dir() + "screenshots");
        });
        const std::string log = gt3r::log_file::path();
        if (!log.empty()) {
            rows_.action(tr(pt, "Log desta sessão", "Session log"), "", tr(pt, "abrir", "open"), [this, a, log] { show(*a, log); });
            const std::string before = app.data_dir() + log_file_name(true);
            if (gt3r::host_path_exists(before))
                rows_.action(tr(pt, "Log da sessão anterior", "Previous session log"), "", tr(pt, "abrir", "open"), [this, a, before] { show(*a, before); });
            rows_.action(tr(pt, "Copiar ambos os logs", "Copy both logs"), tr(pt, "para a área de transferência", "to clipboard"),
                         tr(pt, "copiar", "copy"), [this, log, before, pt] { copy_logs(log, before, pt); });
        }
        rows_.info(tr(pt, "Versão", "Version"), "GT4 Revisited " GT4R_VERSION ", engine " GT3R_VERSION);
        rows_.info(tr(pt, "Arquivo de configuração", "Settings file"), app.config_path());
    }

    // The update check (app/updates.h) and the Discord status (app/presence.h).
    void updates_rows(App& app) {
        App* a = &app;
        const bool pt = ui_pt(app.config());
        Updates& up = updates();
        rows_.heading(tr(pt, "Atualizações", "Updates"));
        const bool launcher = started_by_launcher(); // (it installs every release: only online play's minimum here, no download)
        rows_.choice(launcher ? tr(pt, "Verificar versão online", "Online version check") : tr(pt, "Buscar atualizações", "Check for updates"),
                     {tr(pt, "Somente quando pedir", "Manual only"), tr(pt, "Ao iniciar", "At startup")}, Updates::enabled(app),
                     [a](size_t i) { Updates::set_enabled(*a, i == 1); });
        rows_.action(tr(pt, "Verificar agora", "Check now"), up.status_text(),
                     std::string(tr(pt, "consultar ", "check ")) + Updates::server(app), [a] { updates().check_now(*a); });
        rows_.info(tr(pt, "Versão instalada", "Installed version"), net::this_version().to_string());
        rows_.info(tr(pt, "Última versão", "Latest release"),
                   (up.latest().known() ? up.latest().number() : std::string(tr(pt, "desconhecida", "unknown"))) +
                       (up.checked().empty() ? "" : std::string(tr(pt, "  (em ", "  (as of ")) + up.checked() + ")"));
        // (races through the relay server need it; the local network and addresses never do)
        rows_.info(tr(pt, "Mínimo para jogar online", "Online play requires"),
                   up.min_online().known() ? std::string(tr(pt, "versão ", "version ")) + up.min_online().number() + tr(pt, " ou superior", "+")
                                           : tr(pt, "qualquer versão", "any version"));
        const gt3r::net::UpdateLinks links = up.links();
        const bool due = up.prompt() != gt3r::net::UpdatePrompt::None;
        if (!launcher)
            rows_.action(tr(pt, "Baixar atualização", "Download update"),
                         due ? std::string(tr(pt, "versão ", "version ")) + up.latest().number()
                             : up.known() ? std::string(tr(pt, "atualizado", "up to date")) : std::string(tr(pt, "nenhuma versão conhecida", "unknown")),
                         tr(pt, "abrir atualização", "open update"), [] { updates().open_dialog(); })
                .enabled = due;
        rows_.action(tr(pt, "Notas da versão", "Release notes"), links.notes.empty() ? std::string(tr(pt, "indisponível", "unavailable")) : links.notes,
                     tr(pt, "abrir página", "open page"), [] { updates().open_notes(); })
            .enabled = !links.notes.empty();
        if (Presence::supported() && !Presence::app_id(app).empty()) {
            rows_.heading("Discord");
            rows_.choice(tr(pt, "Mostrar o que você está jogando", "Show what you're playing"),
                         {tr(pt, "Não", "No"), tr(pt, "Sim", "Yes")}, Presence::enabled(app),
                         [a](size_t i) { discord_status().set_enabled(*a, i == 1); });
            rows_.info("Status", discord_status().status_text(app));
        }
    }

    void use_save_folder(App& app, const std::string& path) {
        const bool pt = ui_pt(app.config());
        bool its_own = false;
        const std::string why = app.set_save_dir(path, &its_own);
        if (!why.empty()) return say(why, true);
        say(std::string(its_own ? tr(pt, "Usando os saves já existentes em: ", "Using existing saves in: ")
                                : tr(pt, "Saves, replays e fotos agora ficam em: ", "Saves, replays and photos stored in: ")) +
            (app.save_dir_chosen() ? app.save_dir() : std::string(tr(pt, "pasta de dados", "data folder"))));
    }

    void show(App& app, const std::string& path) {
        const bool pt = ui_pt(app.config());
        if (app.scripted()) return say(std::string(tr(pt, "(não aberto em execução automatizada) ", "(not opened in scripted run) ")) + path);
        if (!gt3r::platform::open_user_folder(path, app.data_dir()))
            say(std::string(tr(pt, "Não foi possível abrir: ", "Could not open: ")) + path, true);
    }

    void copy_logs(const std::string& now, const std::string& before, bool pt) {
        std::string text;
        for (const std::string& p : {before, now})
            if (const auto b = gt3r::read_host_file(p)) text += "--- " + fs::path(p).filename().string() + "\n" + std::string(b->begin(), b->end()) + "\n";
        // (the clipboard of a scripted run is left alone)
        if (scripted_ || SDL_SetClipboardText(text.c_str()))
            say(std::string(tr(pt, "Copiado (", "Copied (")) + std::to_string(text.size() / 1024 + 1) + " KB).");
        else say(std::string(tr(pt, "Não foi possível copiar: ", "Could not copy: ")) + SDL_GetError(), true);
    }

    // --- Mods ---

    static std::string contents(const gt3r::ModInfo& m, bool pt) {
        std::string out;
        const auto add = [&out](const std::string& s) { out += (out.empty() ? "" : ", ") + s; };
        if (!m.files.empty()) add(count_text(m.files.size(), tr(pt, "arquivo", "file"), tr(pt, "arquivos", "files")));
        if (!m.makers.empty()) add(count_text(m.makers.size(), tr(pt, "montadora", "maker"), tr(pt, "montadoras", "makers")));
        if (!m.cars.empty()) add(count_text(m.cars.size(), tr(pt, "carro", "car"), tr(pt, "carros", "cars")));
        if (m.texture_count() != 0) add(count_text(m.texture_count(), tr(pt, "textura", "texture"), tr(pt, "texturas", "textures")));
        return out.empty() ? tr(pt, "nenhum conteúdo lido pelo jogo", "nothing read by the game") : out;
    }

    void mods(App& app) {
        App* a = &app;
        const bool pt = ui_pt(app.config());
        rows_.action(tr(pt, "Instalar mod", "Install a mod"),
                     gt3r::platform::is_mobile() ? ".zip" : tr(pt, ".zip (ou arraste para a janela)", ".zip (or drop on window)"),
                     tr(pt, "escolher arquivo", "choose file"), [this, a] { archive_.open_file(*a, kZipFilters, SDL_arraysize(kZipFilters)); });
        rows_.action(tr(pt, "Pasta de mods", "Mods folder"), app.mods_dir(), tr(pt, "abrir pasta", "open"), [this, a] { show(*a, a->mods_dir()); });
        {
            const settings::Video v = app.video();
            rows_.choice(tr(pt, "Pacotes de textura", "Texture packs"),
                         {tr(pt, "Texturas originais do jogo", "Game textures"), tr(pt, "Texturas dos mods", "Mod textures")}, v.texture_packs,
                         [a](size_t i) {
                             settings::Video n = a->video();
                             n.texture_packs = i == 1;
                             a->set_video(n);
                         });
        }
        rows_.action(tr(pt, "Extrair texturas do jogo", "Dump game textures"), tr(pt, "para criar um pacote", "for creating a pack"),
                     tr(pt, "extrair", "save"), [this, a, pt] {
                         question_.ask(tr(pt, "Extrair texturas do jogo?", "Dump game textures?"),
                                       {tr(pt, "Salva texturas de carros, pistas e itens em PNG.", "Saves car, course and UI textures as PNG."),
                                        tr(pt, "Leva alguns minutos e ocupa cerca de 1 GB em:", "Takes a few minutes and ~1 GB in:"),
                                        Ui::elide(dump_dir(*a), 340)},
                                       tr(pt, "Extrair", "Save"), tr(pt, "Cancelar", "Cancel"), [this, a] { dump_.start(*a, dump_dir(*a)); });
                     });
        rows_.action(tr(pt, "Adicionar pacote PCSX2", "Add PCSX2 texture pack"), tr(pt, "pasta ou ZIP", "folder or ZIP"),
                     tr(pt, "escolher origem", "choose source"), [this, a, pt] {
                         if (pack_picking_ || job_ || dump_.running()) return;
                         question_.ask(tr(pt, "Adicionar pacote PCSX2", "Add PCSX2 texture pack"),
                                       {tr(pt, "Escolha uma pasta para usar direto ou um ZIP para extrair em Mods.",
                                           "Choose a folder to use in place, or a ZIP to unpack into Mods.")},
                                       tr(pt, "Escolher ZIP", "Choose ZIP"), tr(pt, "Escolher pasta", "Choose folder"),
                                       [this, a] { archive_.open_file(*a, kZipFilters, SDL_arraysize(kZipFilters)); },
                                       [this, a, pt] {
                                           if (a->scripted()) {
                                               if (const char* path = SDL_getenv("GT4R_DIALOG")) register_pack(*a, path);
                                               return;
                                           }
                                           pack_picking_ = gt3r::platform::start_folder_pick(a->window(), "", gt3r::platform::FolderUse::Saves);
                                           if (!pack_picking_)
                                               say(tr(pt, "Não foi possível abrir o seletor de pastas.", "Could not open folder picker."), true);
                                       });
                     });
        if (!app.vfs() || app.vfs()->mods().empty()) return;
        rows_.heading(tr(pt, "Prioridade dos mods (o de cima vence conflitos)", "Mod priority (top wins conflicts)"));
        const bool in_race = detail::is_race_active(&app);
        for (const settings::ModPlace& place : places(app))
            for (const gt3r::ModInfo& m : app.vfs()->mods())
                if (m.id == place.id) {
                    const std::optional<std::string> cfg = in_race ? app.config().get(app.vfs()->mods_section(), m.id) : std::optional<std::string>{};
                    const bool enabled = cfg ? (*cfg == "on") : m.enabled;
                    PageRow& r = rows_.choice(m.version.empty() ? m.name : m.name + "  " + m.version,
                                              {tr(pt, "Desativado", "Off"), tr(pt, "Ativo", "Active")}, enabled,
                                              [this, a, pt, id = m.id](size_t i) {
                                                  a->set_mod_enabled(id, i == 1);
                                                  if (detail::is_race_active(a))
                                                      say(tr(pt, "As alterações de mods valem ao sair da corrida.", "Mod changes will apply after leaving the race."));
                                              });
                    r.value = (m.for_disc ? r.value : std::string(tr(pt, "Para outro disco", "For another disc"))) + "   " + contents(m, pt);
                    r.enabled = true;
                    if (!m.for_disc) r.change = nullptr;
                    r.press = [this, id = m.id] { mod_ = id, message_.clear(), list_row_ = rows_.selected, list_first_ = rows_.scroll.first, rows_.selected = 0, rows_.scroll.first = 0; };
                    r.press_hint = tr(pt, "abrir", "open");
                    r.other = [this, a, id = m.id] { ask_remove(*a, id); };
                    r.other_hint = tr(pt, "remover", "remove");
                }
    }

    static std::vector<settings::ModPlace> places(App& app) {
        std::vector<settings::ModPlace> out;
        for (const gt3r::ModInfo& m : app.vfs()->mods()) out.push_back({m.id, m.priority});
        settings::sort_places(out);
        return out;
    }

    const gt3r::ModInfo* find(App& app, const std::string& id) const {
        if (app.vfs())
            for (const gt3r::ModInfo& m : app.vfs()->mods())
                if (m.id == id) return &m;
        return nullptr;
    }

    // One mod's page.
    void mod(App& app) {
        App* a = &app;
        const bool pt = ui_pt(app.config());
        const gt3r::ModInfo* m = find(app, mod_);
        if (!m) {
            mod_.clear();
            return mods(app);
        }
        rows_.heading(m->version.empty() ? m->name : m->name + "  " + m->version);
        const std::string id = m->id;
        if (m->for_disc) {
            const bool in_race = detail::is_race_active(&app);
            const std::optional<std::string> cfg = in_race ? app.config().get(app.vfs()->mods_section(), id) : std::optional<std::string>{};
            const bool enabled = cfg ? (*cfg == "on") : m->enabled;
            rows_.choice(tr(pt, "No jogo", "In game"), {tr(pt, "Desativado", "Off"), tr(pt, "Ativo", "Active")}, enabled,
                         [this, a, pt, id](size_t i) {
                             a->set_mod_enabled(id, i == 1);
                             if (detail::is_race_active(a))
                                 say(tr(pt, "As alterações de mods valem ao sair da corrida.", "Mod changes will apply after leaving the race."));
                         });
        } else {
            std::string discs;
            for (const std::string& d : m->discs) discs += (discs.empty() ? "" : ", ") + d;
            rows_.info(tr(pt, "Para os discos", "For discs"), discs);
        }
        const std::vector<settings::ModPlace> all = places(app);
        size_t at = 0;
        for (size_t i = 0; i < all.size(); ++i)
            if (all[i].id == id) at = i;
        if (at > 0)
            rows_.action(tr(pt, "Subir prioridade", "Move up"), std::string(tr(pt, "acima de ", "above ")) + name_of(app, all[at - 1].id),
                         tr(pt, "mover", "move"), [this, a, all, at] { reorder(*a, all, at, -1); });
        if (at + 1 < all.size())
            rows_.action(tr(pt, "Descer prioridade", "Move down"), std::string(tr(pt, "abaixo de ", "below ")) + name_of(app, all[at + 1].id),
                         tr(pt, "mover", "move"), [this, a, all, at] { reorder(*a, all, at, 1); });
        rows_.action(tr(pt, "Pasta do mod", "Mod folder"), m->root, tr(pt, "abrir pasta", "open"), [this, a, root = m->root] { show(*a, root); });
        rows_.action(tr(pt, "Remover", "Remove"), "", tr(pt, "remover mod", "remove"), [this, a, id] { ask_remove(*a, id); });
        rows_.info(tr(pt, "Conteúdo", "Contents"), contents(*m, pt));
        if (!m->author.empty()) rows_.info(tr(pt, "Autor", "Author"), m->author);
        for (const std::string& line : Ui::wrap(m->description, 560)) rows_.info(line, "");
        mod_makers(app, *m);
        mod_cars(app, *m);
        if (!m->events.empty() || !m->liveries.empty())
            rows_.info(tr(pt, "Eventos e pinturas de mods ainda não são lidos pelo jogo", "Mod events and liveries are not supported yet"), "");
    }
    // A mod's makers (formats/db/mod_makers.h): each one's name, or why it is not in the game.
    void mod_makers(App& app, const gt3r::ModInfo& m) {
        if (m.makers.empty()) return;
        const bool pt = ui_pt(app.config());
        rows_.heading(tr(pt, "Montadoras do mod", "Mod makers"));
        db::SpecDb* sdb = m.active() ? app.db() : nullptr;
        if (!sdb) {
            rows_.info(count_text(m.makers.size(), tr(pt, "montadora", "maker"), tr(pt, "montadoras", "makers")),
                       m.active() ? tr(pt, "banco de carros do disco não carregado", "car database not loaded") : tr(pt, "desativado", "inactive"));
            return;
        }
        if (sdb->prologue()) {
            rows_.info(count_text(m.makers.size(), tr(pt, "montadora", "maker"), tr(pt, "montadoras", "makers")),
                       tr(pt, "GT4 Prologue não aceita montadoras de mod", "GT4 Prologue does not support mod makers"));
            return;
        }
        for (const db::ModMakers::Status& s : sdb->mod_makers().statuses()) {
            if (s.mod != m.id) continue;
            const db::ModMakerDef* def = s.error.empty() ? sdb->mod_makers().by_key(s.key) : nullptr;
            const bool replaced = s.error.empty() && def && def->file != s.file; // (a later mod's file of the same key)
            rows_.info(s.name.empty() ? s.key : s.name,
                       !s.error.empty() ? s.error
                       : replaced ? std::string(tr(pt, "substituída por ", "replaced by ")) + def->mod
                       : s.warnings.empty() ? tr(pt, "no jogo", "loaded")
                                            : std::string(tr(pt, "no jogo; ", "loaded; ")) + s.warnings.front());
            if (s.error.empty())
                for (size_t i = 1; i < s.warnings.size() && i < 4; ++i) rows_.info("", s.warnings[i]);
        }
    }
    // A mod's cars (formats/db/mod_cars.h): each one's name, or why it is not in the game.
    void mod_cars(App& app, const gt3r::ModInfo& m) {
        if (m.cars.empty()) return;
        const bool pt = ui_pt(app.config());
        rows_.heading(tr(pt, "Carros do mod", "Mod cars"));
        db::SpecDb* sdb = m.active() ? app.db() : nullptr;
        if (!sdb) {
            rows_.info(count_text(m.cars.size(), tr(pt, "carro", "car"), tr(pt, "carros", "cars")),
                       m.active() ? tr(pt, "banco de carros do disco não carregado", "car database not loaded") : tr(pt, "desativado", "inactive"));
            return;
        }
        if (sdb->prologue()) {
            rows_.info(count_text(m.cars.size(), tr(pt, "carro", "car"), tr(pt, "carros", "cars")),
                       tr(pt, "GT4 Prologue não aceita carros de mod", "GT4 Prologue does not support mod cars"));
            return;
        }
        for (const db::ModCarStatus& c : sdb->mod_cars().statuses()) {
            if (c.mod != m.id) continue;
            rows_.info(c.name.empty() ? c.label : c.name,
                       c.loaded() ? (c.warnings.empty() ? std::string(tr(pt, "no jogo", "loaded"))
                                                        : std::string(tr(pt, "no jogo; ", "loaded; ")) + c.warnings.front())
                                  : c.error);
            if (c.loaded())
                for (size_t i = 1; i < c.warnings.size() && i < 4; ++i) rows_.info("", c.warnings[i]);
        }
    }

    std::string name_of(App& app, const std::string& id) const {
        const gt3r::ModInfo* m = find(app, id);
        return m ? m->name : id;
    }

    void reorder(App& app, const std::vector<settings::ModPlace>& all, size_t at, int direction) {
        const bool pt = ui_pt(app.config());
        for (const settings::ModPlace& p : settings::move_mod(all, at, direction)) {
            const gt3r::ModInfo* m = find(app, p.id);
            const std::string root = (m && !m->root.empty()) ? m->root : (app.mods_dir() + "/" + p.id);
            const std::string path = root + "/mod.ini";
            const std::optional<Bytes> was = gt3r::read_host_file(path);
            const std::string text = settings::with_priority(was ? std::string_view(reinterpret_cast<const char*>(was->data()), was->size()) : std::string_view(), p.priority);
            if (!gt3r::write_host_file(path, gt3r::ByteSpan(reinterpret_cast<const u8*>(text.data()), text.size())))
                return say(std::string(tr(pt, "Não foi possível salvar: ", "Could not write: ")) + path, true);
        }
        app.rescan_mods();
        if (detail::is_race_active(&app))
            say(tr(pt, "A nova prioridade vale ao sair da corrida.", "New mod priority will apply after leaving the race."));
    }

    void ask_remove(App& app, const std::string& id) {
        App* a = &app;
        const bool pt = ui_pt(app.config());
        const gt3r::ModInfo* m = find(app, id);
        if (!m) return;
        const std::string root = m->root;
        question_.ask(std::string(tr(pt, "Remover ", "Remove ")) + m->name + "?",
                      {tr(pt, "A pasta e todo o conteúdo serão apagados:", "Its folder and contents will be deleted:"), Ui::elide(root, 340)},
                      tr(pt, "Remover", "Remove"), tr(pt, "Manter", "Keep"), [this, a, id, root, pt] {
                          std::string error;
                          a->course_ahead().forget(); // (it may be reading the mod's files)
                          std::string trimmed = root;
                          while (trimmed.size() > 1 && (trimmed.back() == '/' || trimmed.back() == '\\')) trimmed.pop_back();
                          std::string parent_dir = a->mods_dir();
                          std::string folder_name = id;
                          if (!trimmed.empty()) {
                              if (const size_t slash = trimmed.find_last_of("/\\"); slash != std::string::npos && slash + 1 < trimmed.size()) {
                                  parent_dir = trimmed.substr(0, slash);
                                  folder_name = trimmed.substr(slash + 1);
                              }
                          }
                          const std::string target_str = trimmed.empty() ? (parent_dir + "/" + folder_name) : trimmed;
                          const fs::path target_path(std::u8string(reinterpret_cast<const char8_t*>(target_str.data()), target_str.size()));
                          std::error_code ec;
                          const fs::file_status before = fs::symlink_status(target_path, ec);
                          const bool existed = fs::exists(before);
                          bool removed = false;
                          if (!existed) {
                              error = std::string(tr(pt, "Pasta do mod não encontrada: ", "Mod folder not found: ")) + target_str;
                          } else if (gt3r::remove_mod_folder(parent_dir, folder_name, &error)) {
                              ec.clear();
                              const fs::file_status after = fs::symlink_status(target_path, ec);
                              removed = after.type() == fs::file_type::not_found;
                              if (!removed)
                                  error = std::string(tr(pt, "Não foi possível remover: ", "Could not remove: ")) + target_str;
                          }
                          if (removed)
                              say(detail::is_race_active(a)
                                      ? tr(pt, "Removido (vale ao sair da corrida).", "Removed (applies after leaving the race).")
                                      : tr(pt, "Removido.", "Removed."));
                          else say(error, true);
                          mod_.clear();
                          a->rescan_mods();
                      });
    }

    void install(App& app, const std::string& path) {
        if (job_ || dump_.running()) return;
        page_ = kMods, mod_.clear(), on_tabs_ = false;
        say("");
        job_ = std::make_unique<InstallJob>(path, app.mods_dir(), app.data_dir() + "mods-staging");
    }

    void register_pack(App& app, const std::string& picked) {
        if (job_ || dump_.running() || !app.disc() || !app.vfs()) return;
        const bool pt = ui_pt(app.config());
        std::string error;
        const auto serial = gt3r::texture_pack::pcsx2_serial(app.disc()->info().serial);
        const auto id = gt3r::texture_pack::register_pcsx2_pack(app.mods_dir(), picked, serial, error);
        if (id.empty()) return say(error, true);
        app.config().set(app.vfs()->mods_section(), id, "on");
        app.save_config();
        app.rescan_mods();
        say(detail::is_race_active(&app)
                ? tr(pt, "Pacote adicionado (vale ao sair da corrida).", "Texture pack added (applies after leaving the race).")
                : tr(pt, "Pacote de texturas adicionado.", "Texture pack added."));
    }

    static std::string dump_dir(App& app) { return app.data_dir() + "textures/" + app.disc()->info().key; }

    void poll(App& app) {
        const bool pt = ui_pt(app.config());
        std::string path, error;
        if (archive_.take(path, error)) {
            if (!error.empty()) say(error, true);
            else if (!path.empty()) install(app, path);
        }
        if (folder_.take(path, error)) {
            if (!error.empty()) say(error, true);
            else if (!path.empty()) use_save_folder(app, path);
        }
        if (pack_picking_) {
            if (const auto answer = gt3r::platform::take_folder_pick()) {
                pack_picking_ = false;
                using Kind = gt3r::platform::FolderAnswer::Kind;
                if (answer->kind == Kind::Picked) register_pack(app, answer->path);
                else if (answer->kind != Kind::Cancelled)
                    say(tr(pt, "Não foi possível manter o acesso à pasta escolhida.", "Could not keep access to selected folder."), true);
            }
        }
        if (dump_.finished()) {
            std::string message = dump_.message();
            const bool ok = dump_.ok();
            dump_.close(app);
            say(message, !ok);
        }
        if (!job_) return;
        switch (job_->stage()) {
        case InstallJob::Stage::Planned: {
            if (question_.open() || asked_) break;
            const gt3r::ModArchivePlan& plan = job_->plan();
            bool replaces = false;
            std::vector<std::string> lines;
            for (const gt3r::ArchiveMod& m : plan.mods) {
                replaces = replaces || m.replaces;
                if (lines.size() < 6)
                    lines.push_back(m.name + (m.version.empty() ? "" : " " + m.version) +
                                    (m.replaces ? std::string(tr(pt, "  (substitui ", "  (replaces ")) +
                                                      (m.installed_version.empty() ? std::string(tr(pt, "a versão atual", "installed")) : m.installed_version) + ")"
                                                : ""));
            }
            if (!replaces) {
                job_->install();
                break;
            }
            asked_ = true;
            question_.ask(tr(pt, "Substituir o mod instalado?", "Replace installed mod?"), lines,
                          tr(pt, "Substituir", "Replace"), tr(pt, "Cancelar", "Cancel"), [this] { job_->install(), asked_ = false; });
            break;
        }
        case InstallJob::Stage::Done: {
            std::string names;
            for (const gt3r::ArchiveMod& m : job_->plan().mods) names += (names.empty() ? "" : ", ") + m.name;
            job_.reset();
            app.rescan_mods();
            say(std::string(tr(pt, "Instalado: ", "Installed: ")) + names +
                (detail::is_race_active(&app) ? tr(pt, " (vale ao sair da corrida)", " (applies after leaving the race)") : ""));
            break;
        }
        case InstallJob::Stage::Failed:
            say(std::string(tr(pt, "Falha ao instalar: ", "Install failed: ")) + job_->error(), true);
            job_.reset();
            break;
        default: break;
        }
        if (job_ && asked_ && !question_.open() && job_->stage() == InstallJob::Stage::Planned) job_.reset(), asked_ = false; // (cancelled)
    }

    struct Known {
        std::string path;
        bool there = false;
        std::optional<gt3r::platform::DiscRecord> record;
    };

    bool scripted_ = false;
    int page_ = 0, list_row_ = 0, list_first_ = 0;
    bool on_tabs_ = false, look_again_ = true, discs_known_ = false, message_bad_ = false, previewing_ = false, asked_ = false;
    bool song_list_ = false, music_picking_ = false, music_refused_ = false; // (Your music)
    PageRows rows_;
    UiRect tabs_[kPages];
    PageQuestion question_;
    std::vector<Known> discs_;
    FileWindow archive_, folder_;
    bool pack_picking_ = false;
    std::unique_ptr<InstallJob> job_;
    TextureDump dump_;
    std::string install_, message_, mod_;
};

} // namespace

std::unique_ptr<Screen> make_settings_screen(App& app, int page, const std::string& install) { return std::make_unique<SettingsScreen>(app, page, install); }

} // namespace gt4r
