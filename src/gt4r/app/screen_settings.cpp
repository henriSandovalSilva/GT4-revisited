// The app's settings: VR & Display, Audio, Controls, Views, Disc & Saves, Mods.
// AAA V4 layout (gt4r_aaa_menu_mockup.html V4 + ui-ux-guard): live 3D showroom stage on the right,
// directional left curtain (~56% + draw_scrim_settings), horizontal top tabs (B Hub | LB ... RB | PT-BR EN),
// single-focus VR profile strip (applied = white hairline + emerald dot; focused = GT Red), and footer context-note.

#include "gt4r/app/app.h"
#include "gt4r/app/app_identity.h"
#include "gt4r/app/online.h"
#include "gt4r/app/page.h"
#include "gt4r/app/presence.h"
#include "gt4r/app/screen_saves.h"
#include "gt4r/app/settings_vr.h"
#include "gt4r/app/showroom_stage.h"
#include "gt4r/app/texture_dump.h"
#include "gt4r/app/ui/settings_ui.h"
#include "gt4r/app/ui/ui_tokens.h"
#include "gt4r/app/ui_lang.h"
#include "gt4r/app/updates.h"
#include "gt4r/formats/db/mod_cars.h"
#include "gt4r/formats/db/mod_makers.h"
#include "gt4r/input/player_controls.h"
#include "gt4r/settings/mod_files.h"
#include "formats/pcsx2_textures.h"
#include "xr/xr_screen_manip.h"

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
#include <array>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <thread>
#include <tuple>
#include <vector>

namespace gt4r {

namespace detail {
bool is_race_active(const App* app);
} // namespace detail

namespace {

namespace fs = std::filesystem;
using gt3r::Color;
using gt3r::UiRect;
using Pointer = gt3r::PointerInput::Action;

constexpr SDL_DialogFileFilter kZipFilters[] = {{"Mods (.zip)", "zip"}, {"Todos os arquivos", "*"}};

std::string count_text(size_t n, const char* one, const char* many) { return std::to_string(n) + " " + (n == 1 ? one : many); }

gt3r::xr::LoftTheme active_loft_theme(App& app) {
#if GT3R_XR
    if (gt3r::xr::Session* x = app.xr()) return x->settings().loft_theme;
#endif
    return gt3r::xr::parse_loft_theme(app.config().get("vr", "loft_theme").value_or("f1_garage"));
}

std::pair<std::string, int> parse_car_config_entry(const std::string& raw) {
    if (raw.empty()) return {{}, 0};
    const size_t colon = raw.find(':');
    std::string label = raw.substr(0, colon);
    int paint = 0;
    if (colon != std::string::npos) paint = std::max(0, std::atoi(raw.c_str() + colon + 1));
    return {std::move(label), paint};
}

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
    const gt3r::ModArchivePlan& plan() const { return *plan_; }
    const std::string& error() const { return error_; }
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

    enum class Focus { Profiles, Rows };

    static constexpr float kHeaderBottom = 33.0f;
    static constexpr float kFooterH = 28.0f;

    SettingsScreen(App& app, int page, std::string install)
        : scripted_(app.scripted()), page_(std::clamp(page, 0, int(kPages) - 1)), install_(std::move(install)) {
        // Place the 3D car cleanly in the free right third (~78% of stage) with slight pullback so
        // the front bumper never crosses into the left settings curtain.
        stage_.snap_framing(0.56f, 0.00f, 0.76f);
        stage_.set_theme(active_loft_theme(app));
    }

    ~SettingsScreen() override { stage_.release(); }

    bool menu_input_any_device() const override { return true; }
    bool takes_dropped_file(const std::string& path) const override { return dump_.running() || job_ || is_zip(path); }
    static bool is_zip(const std::string& path) { return path.size() > 4 && gt3r::to_lower(path.substr(path.size() - 4)) == ".zip"; }

    void on_event(App& app, const SDL_Event& e) override {
        if (e.type == SDL_EVENT_DROP_FILE && e.drop.data && is_zip(e.drop.data)) install(app, e.drop.data);
        if (e.type == SDL_EVENT_WINDOW_FOCUS_GAINED) look_again_ = true;
    }

    void update(App& app, double dt) override {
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
            if (page_ == kMods && !detail::is_race_active(&app)) app.rescan_mods();
            if (page_ == kAudio) app.follow_music_folder(true);
        }

        const bool modal_busy = question_.open() || (job_ && job_->stage() != InstallJob::Stage::Planned) || dump_.running();
        sync_stage(app, dt, !modal_busy);

        if (question_.open()) return question_.update(app);
        if (job_ && job_->stage() != InstallJob::Stage::Planned) return;
        const MenuInput& m = app.menu();
        if (dump_.running()) {
            if (m.pressed(PadButton::Triangle)) dump_.cancel();
            return;
        }

        build(app);
        const bool has_profiles = page_ == kDisplay && vr_profile_.vr_active && !vr_profile_.cards.empty();
        if (focus_ == Focus::Profiles && !has_profiles) focus_ = Focus::Rows;

        // Pointer handling for top tabs, language strip, and VR profile cells (strict single-focus).
        for (const Pointer& a : app.pointer()) {
            if (a.kind == Pointer::Kind::Hover) {
                if (has_profiles) {
                    for (size_t i = 0; i < profile_rects_.size(); ++i) {
                        if (profile_rects_[i].contains(a.x, a.y)) {
                            focus_ = Focus::Profiles;
                            profile_sel_ = int(i);
                        }
                    }
                }
                continue;
            }
            if (a.kind != Pointer::Kind::Click) continue;
            if (lang_rects_.size() >= 2) {
                if (lang_rects_[0].contains(a.x, a.y)) {
                    app.config().set("ui", "language", "pt-br");
                    app.save_config();
                    build(app);
                    return;
                }
                if (lang_rects_[1].contains(a.x, a.y)) {
                    app.config().set("ui", "language", "en");
                    app.save_config();
                    build(app);
                    return;
                }
            }
            for (int i = 0; i < kPages; ++i) {
                if (tabs_[i].contains(a.x, a.y)) {
                    turn_to(app, i);
                    build(app);
                    return;
                }
            }
            if (has_profiles) {
                for (size_t i = 0; i < profile_rects_.size(); ++i) {
                    if (profile_rects_[i].contains(a.x, a.y)) {
                        focus_ = Focus::Profiles;
                        activate_profile(app, int(i));
                        return;
                    }
                }
            }
        }

        if (m.pressed(PadButton::Triangle)) return back(app);
        if (m.pressed(PadButton::L1) || m.pressed(PadButton::R1)) {
            turn_to(app, (page_ + (m.pressed(PadButton::R1) ? 1 : kPages - 1)) % kPages);
            build(app);
            return;
        }

        if (focus_ == Focus::Profiles) {
            const int n = int(vr_profile_.cards.size());
            profile_sel_ = std::clamp(profile_sel_, 0, std::max(0, n - 1));
            if (const int h = m.horizontal()) {
                profile_sel_ = std::clamp(profile_sel_ + h, 0, n - 1);
                return;
            }
            if (m.vertical() > 0) {
                focus_ = Focus::Rows;
                rows_.selected = 0;
                rows_.ensure_selection();
                return;
            }
            if (m.pressed(PadButton::Cross)) {
                activate_profile(app, profile_sel_);
                return;
            }
            const SettingsList::Done ptr = rows_.update(app, false);
            if (ptr.pointer_focused || ptr.changed) focus_ = Focus::Rows;
            build(app);
            return;
        }

        // Focus::Rows
        const SettingsList::Done done = rows_.update(app, true);
        if (done.above && has_profiles) {
            focus_ = Focus::Profiles;
            if (vr_profile_.active_index >= 0 && size_t(vr_profile_.active_index) < vr_profile_.cards.size())
                profile_sel_ = vr_profile_.active_index;
        }
        build(app);
    }

    void render(App& app, Ui& ui) override {
        using namespace ui_v4;
        const bool pt = ui_pt(app.config());
        last_w_ = ui.width();
        last_h_ = ui.height();

        float mx = -1.0f, my = -1.0f;
        const bool has_hover = app.mouse_at(mx, my);
        const float hx = has_hover ? mx : -1.0f;
        const float hy = has_hover ? my : -1.0f;

        if (!detail::is_race_active(&app)) stage_.render(app, ui, {0.0f, 0.0f, last_w_, last_h_});
        else ui.fill(0.0f, 0.0f, last_w_, last_h_, kCanvas);
        draw_scrim_settings(ui);
        // Keep the left settings column cleanly opaque up to its right edge (~57%) so bright
        // bodywork never bleeds behind sliders, while leaving the right third completely open.
        ui.fill_scrim_h(0.0f, 0.0f, last_w_, last_h_, {
            {0.00f, {5, 7, 11, 180}},
            {0.55f, {5, 7, 11, 170}},
            {0.62f, {5, 7, 11,   0}},
        });

        render_header(app, ui, pt, hx, hy);

        const float cx = kMarginX;
        const float cw = std::min(342.0f, std::max(220.0f, std::floor(last_w_ * 0.535f)));
        curtain_right_ = cx + cw + 8.0f;
        const float footer_y = last_h_ - kFooterH;
        const float list_top = render_profile_strip(ui, pt, {cx, kHeaderBottom + 8.0f, cw - 6.0f, 34.0f}, hx, hy);
        const float list_h = std::max(48.0f, footer_y - list_top - 4.0f);
        rows_.render(ui, {cx, list_top, cw, list_h}, focus_ == Focus::Rows, hx, hy);

        render_footer(ui, pt, footer_y);

        if (job_ && (job_->stage() == InstallJob::Stage::Reading || job_->stage() == InstallJob::Stage::Installing))
            work(ui, job_->stage() == InstallJob::Stage::Reading ? tr(pt, "Lendo o pacote", "Reading archive") : tr(pt, "Instalando", "Installing"), job_->progress());
        if (dump_.running())
            work(ui, std::string(tr(pt, "Salvando texturas (", "Saving textures (")) + std::to_string(dump_.saved()) + ")", dump_.progress(),
                 tr(pt, "{Triangle}: parar", "{Triangle}: stop"));
        if (question_.open()) question_.render(ui);
    }

private:
    void render_header(App& app, Ui& ui, bool pt, float hx, float hy) {
        using namespace ui_v4;
        const bool has_hover = hx >= 0.0f;
        const std::string back_lbl = (song_list_ || !mod_.empty()) ? tr(pt, "Lista", "List")
                                   : detail::is_race_active(&app)  ? tr(pt, "Corrida", "Race")
                                                                   : "Hub";
        const UiRect back_probe{kMarginX, kTopY, 64.0f, kTopStripH};
        const bool back_hov = has_hover && (back_rect_.w > 0.0f ? back_rect_.contains(hx, hy) : back_probe.contains(hx, hy));
        back_rect_ = draw_nav_back(ui, kMarginX, kTopY, back_lbl, back_hov, "B");
        app.set_back_button(back_rect_);

        const char* tab_names[kPages] = {
#if GT3R_XR
            tr(pt, "VR e Vídeo", "VR & Video"),
#else
            tr(pt, "Vídeo", "Display"),
#endif
            tr(pt, "Áudio", "Audio"),
            tr(pt, "Controles", "Controls"),
            tr(pt, "Câmeras", "Cameras"),
            tr(pt, "Disco", "Disc"),
            "Mods",
        };

        const float strip_cy = kTopY + kTopStripH * 0.5f;
        const float tab_h = Ui::text_scaled_height(TextScale::Tab);
        const float tab_ty = std::floor(strip_cy - tab_h * 0.5f);
        float tx = back_rect_.right() + 7.0f;
        tx += draw_pad_glyph(ui, tx, strip_cy, "LB", false) + 4.0f;

        for (int i = 0; i < kPages; ++i) {
            const std::string up = settings_detail::to_upper_utf8(tab_names[i]);
            const float tw = std::ceil(Ui::text_scaled_width(up, TextScale::Tab)) + 10.0f;
            const UiRect r{tx, kTopY, tw, kTopStripH};
            tabs_[i] = r;
            const bool active = (i == page_);
            const bool hov = has_hover && r.contains(hx, hy);
            ui.text_scaled_center_in(r.x, r.w, tab_ty, up, TextScale::Tab, active ? kInk1 : (hov ? kInk2 : kInk3));
            if (active) {
                const float ul_pad = std::min(5.0f, r.w * 0.2f);
                ui.fill(r.x + ul_pad, kHeaderBottom - 1.5f, r.w - ul_pad * 2.0f, 2.0f, kGtRed);
            }
            tx += tw + 2.0f;
        }
        draw_pad_glyph(ui, tx + 2.0f, strip_cy, "RB", false);

        int lang_hov = -1;
        if (has_hover) {
            for (size_t i = 0; i < lang_rects_.size(); ++i) {
                if (lang_rects_[i].contains(hx, hy)) lang_hov = int(i);
            }
        }
        draw_top_strip(ui, last_w_ - kMarginX, kTopY, {"PT-BR", "EN"}, TopStripState{pt ? 0 : 1, -1, lang_hov}, &lang_rects_);
        ui.fill(0.0f, kHeaderBottom, last_w_, 1.0f, kHair1);
    }

    float render_profile_strip(Ui& ui, bool pt, const UiRect& strip, float hx, float hy) {
        using namespace ui_v4;
        profile_rects_.clear();
        if (page_ != kDisplay || !vr_profile_.vr_active || vr_profile_.cards.empty()) {
            return kHeaderBottom + 6.0f;
        }
        const bool has_hover = hx >= 0.0f;
        const int n = int(vr_profile_.cards.size());
        const float cell_w = std::floor(strip.w / float(n));
        const float tab_h = Ui::text_scaled_height(TextScale::Tab);
        const float meta_h = Ui::text_scaled_height(TextScale::Meta);

        ui.fill(strip.x, strip.y, strip.w, 1.0f, kHair2);
        ui.fill(strip.x, strip.bottom() - 1.0f, strip.w, 1.0f, kHair2);

        for (int i = 0; i < n; ++i) {
            const VrProfileCard& c = vr_profile_.cards[size_t(i)];
            const float x0 = strip.x + float(i) * cell_w;
            const float w0 = (i == n - 1) ? (strip.right() - x0) : cell_w;
            const UiRect r{x0, strip.y, w0, strip.h};
            profile_rects_.push_back(r);

            const bool is_applied = c.active;
            const bool is_focused = (focus_ == Focus::Profiles && profile_sel_ == i);
            const bool is_hov = has_hover && r.contains(hx, hy);

            if (is_focused) {
                ui.fill(r.x, r.y + 1.0f, r.w, r.h - 2.0f, kRowFocus);
                ui.fill(r.x, r.y, r.w, kFocusTopH, kGtRed);
            } else if (is_applied) {
                ui.fill(r.x, r.y + 1.0f, r.w, r.h - 2.0f, kAppliedBg);
                ui.fill(r.x, r.y, r.w, 1.5f, kAppliedLine);
            } else if (is_hov) {
                ui.fill(r.x, r.y + 1.0f, r.w, r.h - 2.0f, kRowHover);
            }

            if (i > 0) ui.fill(r.x, r.y + 1.0f, 1.0f, r.h - 2.0f, kHair1);

            const float name_y = r.y + 6.0f;
            const float title_max = std::max(16.0f, r.w - (is_applied ? 18.0f : 10.0f));
            ui.text_scaled(r.x + 5.0f, name_y, Ui::clip_scaled(settings_detail::to_upper_utf8(c.title), title_max, TextScale::Tab),
                           TextScale::Tab, kInk1);
            if (is_applied) {
                ui.fill_circle(r.right() - 6.0f, name_y + tab_h * 0.5f, 2.0f, kGtEmerald);
            }

            const std::string spec_line = c.headline.empty() ? c.spec : (c.headline + " · " + c.spec);
            const float spec_y = std::floor(r.bottom() - meta_h - 6.0f);
            ui.text_scaled(r.x + 5.0f, spec_y, Ui::clip_scaled(spec_line, std::max(16.0f, r.w - 10.0f), TextScale::Meta),
                           TextScale::Meta, (is_applied || is_focused) ? kInk2 : kInk3);
        }

        if (vr_profile_.needs_restart) {
            const float ry = strip.bottom() + 4.0f;
            ui.fill_circle(strip.x + 6.0f, ry + meta_h * 0.5f, 1.8f, kInk2);
            ui.text_scaled(strip.x + 12.0f, ry,
                           Ui::clip_scaled(tr(pt, "Reinicie para aplicar a nova resolução por olho",
                                              "Restart to apply the new eye resolution"),
                                           strip.w - 14.0f, TextScale::Meta),
                           TextScale::Meta, kInk2);
            return ry + meta_h + 5.0f;
        }
        return strip.bottom() + 6.0f;
    }

    void render_footer(Ui& ui, bool pt, float footer_y) const {
        using namespace ui_v4;
        ui.fill(0.0f, footer_y, last_w_, 1.0f, kHair1);
        const float footer_cy = footer_y + kFooterH * 0.5f;
        const float prompts_left = render_footer_prompts(ui, last_w_ - kMarginX, footer_cy, pt);

        const float note_max_w = std::max(120.0f, prompts_left - kMarginX - 18.0f);
        const Color bar_c = !message_.empty() ? (message_bad_ ? kCoral : kGtEmerald) : kGtRed;
        ui.fill(kMarginX, std::floor(footer_cy - 6.0f), kFocusBarW, 12.0f, bar_c);

        const float body_h = Ui::text_scaled_height(TextScale::Body);
        const float note_x = kMarginX + 7.0f;
        if (!message_.empty()) {
            ui.text_scaled(note_x, std::floor(footer_cy - body_h * 0.5f),
                           Ui::elide_scaled(message_, note_max_w, TextScale::Body), TextScale::Body,
                           message_bad_ ? kCoral : kInk1);
            return;
        }
        const std::string ctx = current_context_help();
        if (ctx.empty()) return;
        const std::vector<std::string> lines = Ui::wrap_scaled(ctx, note_max_w, TextScale::Body);
        if (lines.size() == 1) {
            ui.text_scaled(note_x, std::floor(footer_cy - body_h * 0.5f), lines[0], TextScale::Body, kInk2);
        } else if (!lines.empty()) {
            ui.text_scaled(note_x, std::floor(footer_y + 4.0f), lines[0], TextScale::Body, kInk2);
            ui.text_scaled(note_x, std::floor(footer_y + 15.0f), Ui::clip_scaled(lines[1], note_max_w, TextScale::Body), TextScale::Body, kInk2);
        }
    }
    float render_footer_prompts(Ui& ui, float right_x, float cy, bool pt) const {
        using namespace ui_v4;
        struct PromptPairSpec {
            std::string glyph;
            std::string label;
            bool circle = false;
        };
        std::vector<PromptPairSpec> pairs;
        pairs.reserve(4);
        pairs.push_back({"LB/RB", tr(pt, "Abas", "Tabs"), false});

        if (focus_ == Focus::Profiles) {
            pairs.push_back({"A", tr(pt, "Aplicar", "Apply"), true});
        } else if (const SettingsRow* r = rows_.focused_row()) {
            if (r->kind == SettingsRow::Kind::Toggle) {
                pairs.push_back({"A", tr(pt, "Alternar", "Toggle"), true});
            } else if (r->kind == SettingsRow::Kind::Expand) {
                pairs.push_back({"A", r->expanded ? tr(pt, "Recolher", "Collapse") : tr(pt, "Expandir", "Expand"), true});
            } else if (r->change) {
                pairs.push_back({"< >", r->slide ? tr(pt, "Ajustar", "Adjust") : tr(pt, "Alterar", "Change"), false});
            } else if (r->press) {
                pairs.push_back({"A", !r->press_hint.empty() ? r->press_hint : tr(pt, "Abrir", "Open"), true});
            }
            if (r->other && !r->other_hint.empty()) {
                pairs.push_back({"X", r->other_hint, true});
            }
        }
        pairs.push_back({"B", (song_list_ || !mod_.empty()) ? tr(pt, "Lista", "List") : tr(pt, "Voltar", "Back"), true});

        constexpr float kPairGap = 10.0f;
        float total_w = 0.0f;
        for (size_t i = 0; i < pairs.size(); ++i) {
            total_w += measure_pad_glyph(pairs[i].glyph, pairs[i].circle) + 4.0f +
                       std::ceil(Ui::text_scaled_width(pairs[i].label, TextScale::Meta));
            if (i + 1 < pairs.size()) total_w += kPairGap;
        }
        const float start_x = std::floor(right_x - total_w);
        float px = start_x;
        for (size_t i = 0; i < pairs.size(); ++i) {
            px += draw_prompt_pair(ui, px, cy, pairs[i].glyph, pairs[i].label, pairs[i].circle);
            if (i + 1 < pairs.size()) px += kPairGap;
        }
        return start_x;
    }

    void sync_stage(App& app, double dt, bool interactive) {
        if (detail::is_race_active(&app)) {
            stage_.release();
            return;
        }
        stage_.set_theme(active_loft_theme(app));
        if (app.disc() && app.gpu()) {
            std::string car_label;
            int paint = 0;
            if (const auto custom = app.config().get("quickrace_custom", "car"); custom && !custom->empty()) {
                std::tie(car_label, paint) = parse_car_config_entry(*custom);
            } else if (const auto qr = app.config().get("quickrace", "car"); qr && !qr->empty()) {
                std::tie(car_label, paint) = parse_car_config_entry(*qr);
            } else {
                if (!stage_fallback_resolved_) {
                    stage_fallback_resolved_ = true;
                    if (db::SpecDb* db = app.db()) {
                        for (const db::ModCarStatus& c : db->mod_cars().statuses()) {
                            if (c.loaded() && !c.label.empty()) {
                                stage_fallback_car_ = c.label;
                                break;
                            }
                        }
                        if (stage_fallback_car_.empty()) {
                            for (const db::CarEntry& e : db->cars()) {
                                if (!e.label.empty() && !e.model.empty()) {
                                    stage_fallback_car_ = e.label;
                                    break;
                                }
                            }
                        }
                    }
                }
                car_label = stage_fallback_car_;
            }
            if (!car_label.empty()) stage_.request_car(app, car_label, paint);
        }

        ShowroomStage::InputOptions in;
        in.drag_area = {curtain_right_, kHeaderBottom, std::max(0.0f, last_w_ - curtain_right_),
                        std::max(0.0f, last_h_ - kFooterH - kHeaderBottom)};
        in.allow_drag = interactive;
        in.allow_stick = interactive;
        stage_.update(app, dt, in);
    }

    std::string current_context_help() const {
        if (page_ == kDisplay && vr_profile_.vr_active && !vr_profile_.cards.empty() &&
            focus_ == Focus::Profiles && profile_sel_ >= 0 && size_t(profile_sel_) < vr_profile_.cards.size()) {
            return vr_profile_.cards[size_t(profile_sel_)].desc;
        }
        return rows_.focused_description();
    }

    void activate_profile(App& app, int idx) {
        if (idx < 0 || size_t(idx) >= vr_profile_.cards.size()) return;
        profile_sel_ = idx;
        if (idx < 3) {
            vr_apply_profile(app, idx);
            build(app);
            return;
        }
        // "Personalizado" / "Custom": open the Advanced drawer and focus its first graphics setting.
        advanced_open_[kDisplay] = true;
        build(app);
        focus_ = Focus::Rows;
        if (advanced_row_index_ >= 0 && advanced_row_index_ + 1 < int(rows_.rows.size())) {
            rows_.scroll_to(advanced_row_index_ + 1);
            rows_.ensure_selection();
        }
    }

    void turn_to(App& app, int page) {
        if (page == page_) return;
        stop_preview(app);
        page_ = page;
        mod_.clear();
        message_.clear();
        song_list_ = false;
        rows_.selected = 0;
        rows_.scroll.first = 0;
        focus_ = Focus::Rows;
        look_again_ = (page == kMods && !detail::is_race_active(&app)) || page == kDisc;
    }

    void back(App& app) {
        if (song_list_) {
            song_list_ = false;
            rows_.selected = 0;
            rows_.scroll.first = 0;
            return;
        }
        if (!mod_.empty()) {
            mod_.clear();
            message_.clear();
            rows_.selected = list_row_;
            rows_.scroll.first = list_first_;
            return;
        }
        stop_preview(app);
        stage_.release();
        app.pop();
    }

    void say(std::string text, bool bad = false) { message_ = std::move(text), message_bad_ = bad; }

    static void work(Ui& ui, const std::string& what, float done, const char* hint = nullptr) {
        using namespace ui_v4;
        const float w = ui.width(), h = ui.height();
        const float mw = std::min(300.0f, std::max(160.0f, w - 40.0f));
        const float mh = 64.0f;
        const float mx = std::floor((w - mw) * 0.5f);
        const float my = std::floor((h - mh) * 0.5f);
        ui.fill(0.0f, 0.0f, w, h, Color{4, 6, 10, 196});
        ui.fill_round(mx, my, mw, mh, kRadius, kDrawerBg);
        ui.frame_round(mx, my, mw, mh, kRadius, 1.0f, kHair2);
        ui.fill(mx, my, mw, kFocusTopH, kGtRed);
        ui.text_scaled_center_in(mx + 12.0f, mw - 24.0f, my + 12.0f,
                                 Ui::clip_scaled(what, mw - 24.0f, TextScale::Title), TextScale::Title, kInk1);
        ui.fill(mx + 20.0f, my + 36.0f, mw - 40.0f, 4.0f, kTrackBg);
        const float frac = std::clamp(done, 0.0f, 1.0f);
        if (frac > 0.0f) ui.fill(mx + 20.0f, my + 36.0f, std::max(2.0f, (mw - 40.0f) * frac), 4.0f, kGtRed);
        if (hint) {
            ui.text_scaled_center_in(mx + 12.0f, mw - 24.0f, my + 48.0f,
                                     Ui::clip_scaled(hint, mw - 24.0f, TextScale::Meta), TextScale::Meta, kInk3);
        }
    }

    void append_advanced_drawer(int page, SettingsList& adv, bool pt, const char* title_pt, const char* title_en,
                                const char* desc_pt, const char* desc_en) {
        if (adv.rows.empty()) return;
        const bool open = advanced_open_[size_t(page)];
        size_t count = 0;
        for (const SettingsRow& r : adv.rows)
            if (r.kind != SettingsRow::Kind::Heading) ++count;
        const std::string summary = open ? tr(pt, "ocultar", "hide")
                                         : count_text(count, tr(pt, "ajuste", "item"), tr(pt, "ajustes", "items"));
        advanced_row_index_ = int(rows_.rows.size());
        rows_.expand(tr(pt, title_pt, title_en), summary, open, tr(pt, desc_pt, desc_en), [this, page] {
            advanced_open_[size_t(page)] = !advanced_open_[size_t(page)];
        });
        if (open) rows_.append(std::move(adv));
    }

    void build(App& app) {
        const bool pt = ui_pt(app.config());
        vr_profile_ = vr_profile_state(app, pt);
        rows_.rows.clear();
        advanced_row_index_ = -1;
        switch (page_) {
        case kDisplay: return display(app);
        case kAudio: return song_list_ ? song_list(app) : audio(app);
        case kControls: return controls(app);
        case kViews: return views(app);
        case kDisc: return disc(app);
        default: return mod_.empty() ? mods(app) : mod(app);
        }
    }

    // --- VR & Display ---

    void display(App& app) {
        App* a = &app;
        const bool pt = ui_pt(app.config());
        const settings::Video v = app.video();
        const auto set = [a](auto&& change) {
            settings::Video n = a->video();
            change(n);
            a->set_video(n);
        };

        SettingsList adv;

#if !GT3R_XR
        rows_.heading(tr(pt, "Tela e Gráficos", "Display & Graphics"));
#endif
        if (!gt3r::platform::is_mobile()) {
            rows_.choice(tr(pt, "Modo de tela", "Screen"),
                         {tr(pt, "Janela", "Window"), tr(pt, "Tela cheia", "Full screen")}, v.fullscreen,
                         tr(pt, "Alterna entre janela redimensionável e tela cheia sem bordas.",
                            "Switches between windowed mode and full screen."),
                         [set](size_t i) { set([&](auto& n) { n.fullscreen = i == 1; }); });
        }
        {
            using gt3r::platform::Aspect;
            static constexpr Aspect kShapes[] = {Aspect::Fill, Aspect::Wide, Aspect::Classic};
            const size_t at = v.aspect == Aspect::Wide ? 1 : v.aspect == Aspect::Classic ? 2 : 0;
            rows_.choice(tr(pt, "Proporção", "Aspect ratio"),
                         {tr(pt, "Preencher tela", "Fill screen"), "16:9", "4:3"}, at,
                         tr(pt, "Define o formato da imagem 2D nos menus e corridas planas.",
                            "Sets the aspect ratio for 2D menus and flat races."),
                         [set](size_t i) { set([&](auto& n) { n.aspect = kShapes[std::min<size_t>(i, 2)]; }); });
        }
        rows_.choice("VSync",
                     {tr(pt, "Menor atraso", "Lowest input delay"), tr(pt, "Sem rasgos", "No tearing")}, v.vsync,
                     tr(pt, "Sincroniza os quadros com o monitor para eliminar cortes horizontais na imagem.",
                        "Synchronizes frames with the display to eliminate screen tearing."),
                     [set](size_t i) { set([&](auto& n) { n.vsync = i == 1; }); });
        {
            const double hz = app.refresh_rate(), rate = settings::limited_rate(hz, true);
            const std::string all = hz > 0 ? std::string(tr(pt, "Do monitor (", "Display's (")) + std::to_string(int(std::lround(hz))) + " fps)"
                                           : tr(pt, "Do monitor", "Display's");
            const std::string less = rate > 0 ? std::to_string(int(std::lround(rate))) + " fps" : hz > 0 ? all : "60 fps";
            SettingsRow& r = rows_.choice(tr(pt, "Taxa de quadros", "Frame rate"), {all, less}, v.limit_60fps,
                                          tr(pt, "Limita a taxa de quadros para economizar energia ou manter ritmo constante.",
                                             "Caps the frame rate to save power or keep steady pacing."),
                                          [set](size_t i) { set([&](auto& n) { n.limit_60fps = i == 1; }); });
            if (hz > 0 && rate <= 0) r.enabled = false, r.value = all;
        }
        rows_.toggle(tr(pt, "Contador de FPS", "Frame rate counter"), v.show_fps,
                     tr(pt, "Visível", "Shown"), tr(pt, "Oculto", "Hidden"),
                     tr(pt, "Exibe um contador discreto de quadros por segundo no canto da tela.",
                        "Displays a subtle FPS counter in the corner of the screen."),
                     [set](bool on) { set([&](auto& n) { n.show_fps = on; }); });
        rows_.slider(tr(pt, "Gama", "Gamma"), v.gamma, gt3r::render::kGammaMin, gt3r::render::kGammaMax, gt3r::render::kGammaStep,
                     [pt](float g) {
                         char b[32];
                         std::snprintf(b, sizeof b, gt3r::render::gamma_changes(g) ? "%.2f" : tr(pt, "%.2f (padrão)", "%.2f (default)"), double(g));
                         return std::string(b);
                     },
                     tr(pt, "Ajusta o brilho médio da imagem (aperte Quadrado para voltar ao padrão).",
                        "Adjusts mid-tone brightness (press Square to reset to default)."),
                     [set](float g) { set([&](auto& n) { n.gamma = gt3r::render::gamma_changes(g) ? g : 1.0f; }); });
        {
            SettingsRow& gamma = rows_.rows.back();
            gamma.other = [set] { set([](auto& n) { n.gamma = 1.0f; }); };
            gamma.other_hint = tr(pt, "padrão", "default");
            gamma.enabled = app.gpu() != nullptr;
        }

        const std::vector<int> levels = app.gpu() ? app.gpu()->msaa_levels() : std::vector<int>{1, 2, 4, 8};
        const int in_use = app.gpu() ? app.gpu()->msaa() : v.msaa;
        std::vector<std::string> names;
        size_t at = 0;
        for (size_t i = 0; i < levels.size(); ++i) {
            names.push_back(levels[i] > 1 ? std::to_string(levels[i]) + "x MSAA" : tr(pt, "Desligado", "None"));
            if (in_use >= levels[i]) at = i;
        }
        rows_.choice(tr(pt, "Antisserrilhamento", "Anti-aliasing"), names, at,
                     tr(pt, "Suaviza bordas serrilhadas nos carros, cercas e linhas da pista.",
                        "Smooths jagged edges on cars, fences and track markings."),
                     [set, levels](size_t i) { set([&](auto& n) { n.msaa = levels[i]; }); })
            .enabled = app.gpu() != nullptr;

        static constexpr int kAniso[] = {1, 2, 4, 8, 16};
        const int aniso = app.gpu() ? app.gpu()->anisotropy() : v.anisotropy;
        at = 0;
        for (size_t i = 0; i < 5; ++i)
            if (aniso >= kAniso[i]) at = i;
        rows_.choice(tr(pt, "Filtro anisotrópico", "Anisotropic filtering"),
                     {tr(pt, "Desligado", "None"), "2x", "4x", "8x", "16x"}, at,
                     tr(pt, "Mantém o asfalto e as zebras nítidos ao longe em ângulos rasos.",
                        "Keeps road asphalt and kerbs crisp at grazing viewing angles."),
                     [set](size_t i) { set([&](auto& n) { n.anisotropy = kAniso[i]; }); })
            .enabled = app.gpu() && app.gpu()->anisotropy_supported();

        int pw = 0, ph = 0;
        SDL_GetWindowSizeInPixels(app.window(), &pw, &ph);
        const float automatic = gt3r::platform::auto_render_scale(pw, ph, gt3r::platform::is_mobile());
        const std::vector<settings::Resolution> sizes = settings::resolutions(
            automatic, v.dynamic_resolution ? std::max(automatic, gt3r::platform::dynamic_ceiling(pw, ph)) : automatic,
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
                     tr(pt, "Define a nitidez interna de renderização 3D no modo desktop.",
                        "Sets internal 3D rendering sharpness in desktop mode."),
                     [set, sizes](size_t i) { set([&](auto& n) { n.render_scale = sizes[i].scale; }); })
            .enabled = app.gpu() != nullptr;

        rows_.toggle(tr(pt, "Carros nítidos nos menus", "Sharp menu cars"), v.sharp_menu_models,
                     tr(pt, "Ligado", "On"), tr(pt, "Desligado", "Off"),
                     tr(pt, "Renderiza os carros da garagem e concessionárias na resolução 3D completa (desligado usa 640x448).",
                        "Renders showroom and garage cars at full 3D resolution (off uses original 640x448)."),
                     [set](bool on) { set([&](auto& n) { n.sharp_menu_models = on; }); })
            .enabled = app.gpu() != nullptr;
        rows_.toggle(tr(pt, "Rodas de showroom na corrida", "Showroom wheels in races"), v.showroom_wheels,
                     tr(pt, "Ligado", "On"), tr(pt, "Desligado", "Off"),
                     tr(pt, "Usa os modelos de rodas detalhados da garagem durante as corridas.",
                        "Uses higher-detail showroom wheel geometry during races."),
                     [set](bool on) { set([&](auto& n) { n.showroom_wheels = on; }); });
        rows_.toggle(tr(pt, "Telas de carregamento rápidas", "Quick loading screens"), v.quick_loading,
                     tr(pt, "Ligado", "On"), tr(pt, "Desligado", "Off"),
                     tr(pt, "Corta esperas artificiais do PS2 para entrar na pista em segundos.",
                        "Skips original PS2 pacing delays so races load in seconds."),
                     [set](bool on) { set([&](auto& n) { n.quick_loading = on; }); });

        // Technical / rare display knobs go into the collapsible Advanced drawer.
        {
            SettingsRow& r = adv.choice(tr(pt, "Tela dividida (2P)", "Two-player split"),
                                        {tr(pt, "Horizontal", "Top and bottom"), tr(pt, "Lado a lado", "Side by side")}, v.split_side_by_side,
                                        tr(pt, "Orientação da tela no modo para 2 jogadores locais.",
                                           "Split orientation in local 2-player races."),
                                        [set](size_t i) { set([&](auto& n) { n.split_side_by_side = i == 1; }); });
            if (v.split_side_by_side && v.aspect == gt3r::platform::Aspect::Classic)
                r.tag = tr(pt, "horizontal em 4:3", "top and bottom at 4:3");
        }
        {
            using settings::Stretch;
            static constexpr Stretch kWays[] = {Stretch::Automatic, Stretch::On, Stretch::Off};
            const size_t st_at = v.stretch_16_9 == Stretch::On ? 1 : v.stretch_16_9 == Stretch::Off ? 2 : 0;
            const std::string automatic_lbl = app.stretches_16_9() && v.stretch_16_9 == Stretch::Automatic
                                                  ? tr(pt, "Automático (ativo)", "Automatic (active)")
                                                  : tr(pt, "Automático", "Automatic");
            adv.choice(tr(pt, "Esticar imagens para 16:9", "Stretch images to 16:9"),
                       {automatic_lbl, tr(pt, "Ligado", "On"), tr(pt, "Desligado", "Off")}, st_at,
                       tr(pt, "Corrige proporção de mods criados para TVs widescreen anamórficas.",
                          "Adjusts aspect ratio for mods authored for anamorphic 16:9 TVs."),
                       [set](size_t i) { set([&](auto& n) { n.stretch_16_9 = kWays[std::min<size_t>(i, 2)]; }); });
        }
        {
            std::string lowered = tr(pt, "Reduz se a GPU pesar", "Lowered if GPU is slow");
            if (const auto* d = app.dynamic_scale()) lowered += std::string(tr(pt, " (agora ", " (now ")) + settings::percent(d->scale()) + ")";
            adv.choice(tr(pt, "Resolução dinâmica", "Dynamic resolution"), {tr(pt, "Fixa", "Fixed"), lowered}, v.dynamic_resolution,
                       tr(pt, "Ajusta a escala 3D automaticamente para segurar a taxa de quadros.",
                          "Automatically scales 3D resolution to hold target frame rate."),
                       [set](size_t i) { set([&](auto& n) { n.dynamic_resolution = i == 1; }); })
                .enabled = app.gpu() != nullptr;
        }
        {
            std::vector<std::pair<std::string, std::string>> gpus{{"0", tr(pt, "Automático", "Automatic")}};
#if GT3R_GLES
#ifdef SDL_PLATFORM_WINDOWS
            gpus.emplace_back("1", "OpenGL ES (ANGLE)");
            gpus.emplace_back("2", "OpenGL ES (driver)");
#else
            gpus.emplace_back("1", "OpenGL ES");
#endif
#endif
            gpus.emplace_back("3", tr(pt, "Nenhum (somente 2D)", "None (2D only)"));
            SettingsRow& gpu = adv.pick(tr(pt, "Renderizador 3D", "3D renderer"), gpus, std::to_string(int(v.gpu)),
                                        tr(pt, "Backend gráfico usado para desenhar pistas e carros em 3D.",
                                           "Graphics backend used for 3D tracks and cars."),
                                        [set](const std::string& s) { set([&](auto& n) { n.gpu = settings::Gpu(std::atoi(s.c_str())); }); });
            if (app.renderer_needs_restart()) gpu.tag = tr(pt, "ao reiniciar", "after restart");
        }
#if GT3R_GLES
        if (app.gpu() && app.gpu()->gles())
            adv.info(tr(pt, "Driver gráfico", "Graphics driver"), gt3r::render::gles::description(),
                     tr(pt, "Driver de GPU ativo nesta sessão.", "Active GPU driver for this session."));
        else
#endif
            adv.info(tr(pt, "Driver gráfico", "Graphics driver"), driver_name(app),
                     tr(pt, "API gráfica ativa nesta sessão.", "Active graphics API for this session."));

        // In VR builds, vr_display_rows reorganizes primary (HUD & Comfort) and advanced (GPU/XR knobs).
        vr_display_rows(app, rows_, adv);

        append_advanced_drawer(kDisplay, adv, pt, "Avançado", "Advanced",
                               "Ajustes técnicos de taxa, resolução por olho, MSAA, FFR, AgX e diagnóstico.",
                               "Technical refresh rate, eye scale, MSAA, FFR, AgX and driver diagnostics.");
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
        rows_.heading(tr(pt, "Volumes e Som 3D", "Levels & 3D Audio"));
        rows_.slider(tr(pt, "Volume da música", "Music volume"), s.music, 0, 1, 0.05f, settings::percent,
                     tr(pt, "Controla o volume da trilha sonora nos menus e corridas (toca prévia ao ajustar).",
                        "Controls soundtrack volume in menus and races (plays a preview while adjusting)."),
                     [this, set, a](float v) {
                         set([&](auto& n) { n.music = v; });
                         preview(*a);
                     });
        rows_.slider(tr(pt, "Volume dos efeitos", "Effects volume"), s.effects, 0, 1, 0.05f, settings::percent,
                     tr(pt, "Controla o volume de motores, pneus, colisões e cliques de menu.",
                        "Controls engine, tire, collision and menu sound effect volume."),
                     [set, a](float v) {
                         set([&](auto& n) { n.effects = v; });
                         if (audio::AppSound* sound = a->sound()) sound->menu().play("ok");
                     });
        {
            const std::string dsp_cfg = app.config().get("audio", "engine_dsp").value_or("on");
            const bool engine_dsp = dsp_cfg != "off" && dsp_cfg != "0" && dsp_cfg != "false";
            rows_.toggle(tr(pt, "Ronco encorpado (DSP)", "Enhanced engine DSP"), engine_dsp,
                         tr(pt, "Ligado", "On"), tr(pt, "Desligado", "Off"),
                         tr(pt, "Encorpa graves e médios do motor do carro para fones e alto-falantes do headset.",
                            "Adds fuller low-mid presence to engine sound on headphones and headset speakers."),
                         [a](bool on) {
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
            rows_.toggle(tr(pt, "Áudio espacial 3D (HRTF)", "3D spatial audio (HRTF)"), hrtf_on,
                         tr(pt, "Ligado", "On"), tr(pt, "Desligado", "Off"),
                         tr(pt, "Posiciona o som dos carros rivais ao seu redor conforme você gira a cabeça em VR.",
                            "Spatializes rival cars around you as you turn your head in VR."),
                         [a](bool on) {
                             a->config().set("audio", "hrtf", on ? "on" : "off");
                             a->save_config();
                             a->audio().voices().set_hrtf(on);
                         });
        }

        your_music(app);

        SettingsList adv;
        std::vector<std::pair<std::string, std::string>> devices{{"", tr(pt, "Padrão do sistema", "System default")}};
        for (const std::string& d : gt3r::AudioEngine::playback_devices()) devices.emplace_back(d, d);
        if (std::none_of(devices.begin(), devices.end(), [&](const auto& d) { return d.first == s.device; }))
            devices.emplace_back(s.device, s.device + tr(pt, " (desconectado)", " (not connected)"));
        adv.pick(tr(pt, "Dispositivo de saída", "Output device"), devices, s.device,
                 tr(pt, "Escolhe o fone ou saída de áudio usada pelo jogo.",
                    "Selects the playback audio device used by the game."),
                 [set](const std::string& d) { set([&](auto& n) { n.device = d; }); });
        adv.choice(tr(pt, "Áudio traseiro", "Sounds behind you"),
                   {tr(pt, "Estéreo simples", "Plain stereo"), tr(pt, "Original do console (surround)", "Console surround cue")}, s.rear_cue,
                   tr(pt, "Simula a atenuação de sons vindos de trás como no áudio original do PS2.",
                      "Applies the original PS2 rear-channel cue for cars behind you."),
                   [set](size_t i) { set([&](auto& n) { n.rear_cue = i == 1; }); });
        append_advanced_drawer(kAudio, adv, pt, "Avançado", "Advanced",
                               "Dispositivo de saída e simulação surround original.",
                               "Output device selection and original console surround cue.");
    }

    void your_music(App& app) {
        App* a = &app;
        const bool pt = ui_pt(app.config());
        audio::YourMusic& music = app.your_music();
        const gt3r::race::MusicLibrary& lib = music.library();
        const auto keep = [a](const char* key, const char* value) {
            a->config().set("music", key, value);
            a->save_config();
        };
        rows_.heading(tr(pt, "Suas músicas", "Your music"));
        static constexpr audio::SongSource kSources[] = {audio::SongSource::Game, audio::SongSource::Yours, audio::SongSource::Both};
        const size_t source = music.source() == audio::SongSource::Game ? 0 : music.source() == audio::SongSource::Yours ? 1 : 2;
        SettingsRow& src = rows_.choice(tr(pt, "Músicas nas corridas", "Race songs"),
                                        {tr(pt, "Trilha do jogo", "Game soundtrack"), tr(pt, "Suas músicas", "Your songs"),
                                         tr(pt, "Ambas misturadas", "Both, mixed")},
                                        source,
                                        tr(pt, "Toca a trilha do GT4, seus arquivos MP3/FLAC/WAV/Ogg ou mistura os dois.",
                                           "Plays the GT4 soundtrack, your own MP3/FLAC/WAV/Ogg files, or both."),
                                        [a, keep](size_t i) {
                                            a->your_music().set_source(kSources[std::min<size_t>(i, 2)]);
                                            keep("source", std::string(audio::song_source_name(kSources[std::min<size_t>(i, 2)])).c_str());
                                        });
        if (source != 0 && !lib.has_songs()) src.tag = tr(pt, "sem faixas ainda", "no songs yet");
        rows_.choice(tr(pt, "Próxima corrida começa com", "Next race starts with"),
                     {tr(pt, "Próxima música", "Next song"), tr(pt, "Mesma música", "Same song")}, music.same_song(),
                     tr(pt, "Define se cada nova corrida avança para outra faixa ou continua na atual.",
                        "Chooses whether each race starts on the next track or continues the current one."),
                     [a, keep](size_t i) {
                         a->your_music().set_same_song(i == 1);
                         keep("next_race", i == 1 ? "same" : "next");
                     });
        const bool mobile = gt3r::platform::is_mobile(), chosen = app.music_folder_chosen();
        std::string shown = app.music_folder();
        while (shown.size() > 1 && (shown.back() == '/' || shown.back() == '\\')) shown.pop_back();
        if (mobile) shown = shown.substr(shown.find_last_of("/\\") + 1);
        SettingsRow& folder = rows_.action(tr(pt, "Pasta de músicas", "Music folder"),
                                           chosen ? shown : mobile ? "GT4 Revisited > music" : tr(pt, "pasta music nos dados", "music in data folder"),
                                           tr(pt, "escolher outra", "choose another"),
                                           tr(pt, "Escolha a pasta local onde ficam suas músicas (MP3, FLAC, WAV ou Ogg).",
                                              "Choose the local folder holding your custom MP3, FLAC, WAV or Ogg files."),
                                           [this, a] { choose_music_folder(*a); });
        if (chosen) folder.other = [a] { a->set_music_folder(""); }, folder.other_hint = tr(pt, "pasta padrão", "default folder");
        if (!mobile || !chosen)
            rows_.action(tr(pt, "Abrir pasta de músicas", "Open music folder"), "",
                         mobile ? tr(pt, "no app Arquivos", "in Files app") : tr(pt, "copiar músicas", "copy songs in"),
                         tr(pt, "Abre a pasta no sistema para você copiar arquivos de música.",
                            "Opens the folder so you can copy music files into it."),
                         [this, a] { show(*a, a->music_folder()); });
        if (music_refused_ || (chosen && !app.music_access()))
            rows_.action(tr(pt, "Permitir acesso a músicas", "Allow music access"),
                         tr(pt, "Permissões > Música e áudio", "Permissions > Music and audio"),
                         tr(pt, "abrir ajustes do Android", "open Android settings"),
                         tr(pt, "Abre as permissões do Android para liberar leitura da pasta de músicas.",
                            "Opens Android app permissions to allow reading your music folder."),
                         [this, pt] {
                             if (!gt3r::platform::open_app_settings())
                                 say(tr(pt, "Não foi possível abrir os ajustes do Android", "Could not open Android settings"), true);
                         });
        std::string songs = lib.scanning() ? tr(pt, "procurando...", "scanning...")
                          : lib.has_songs() ? count_text(lib.songs().size(), tr(pt, "faixa", "song"), tr(pt, "faixas", "songs"))
                                            : tr(pt, "nenhuma ainda", "none yet");
        if (!lib.scanning()) {
            if (chosen && !app.music_access()) songs = tr(pt, "acesso bloqueado", "access denied");
            else if (!lib.folder_found() && !app.music_folder().empty() && !lib.has_songs()) songs = tr(pt, "pasta não encontrada", "folder not found");
            else if (lib.capped()) songs += tr(pt, " (limite atingido)", " (limit reached)");
            if (const size_t skipped = lib.unplayable() + lib.broken())
                songs += ", " + count_text(skipped, tr(pt, "ignorado", "skipped"), tr(pt, "ignorados", "skipped"));
        }
        rows_.action(tr(pt, "Faixas encontradas", "Found songs"), songs, tr(pt, "reler pasta", "rescan folder"),
                     tr(pt, "Lê novamente a pasta de músicas para detectar arquivos novos.",
                        "Rescans your music folder for newly added tracks."),
                     [a] { a->your_music().rescan(); });
        if (lib.has_songs()) {
            const std::string checked = std::to_string(music.playlist().checked_count()) + tr(pt, " de ", " of ") +
                                        std::to_string(lib.songs().size()) + tr(pt, " na lista", " active");
            rows_.action(tr(pt, "Lista de músicas", "Your song list"), checked, tr(pt, "editar lista", "edit list"),
                         tr(pt, "Marca ou desmarca quais faixas da sua pasta entram na rotação das corridas.",
                            "Choose which songs from your folder play during races."),
                         [this] { song_list_ = true, rows_.selected = 0, rows_.scroll.first = 0; });
        }
        rows_.toggle(tr(pt, "Música na pausa da corrida", "Song on race pause"), app.show_song(),
                     tr(pt, "Visível", "Shown"), tr(pt, "Oculta", "Hidden"),
                     tr(pt, "Mostra o nome da música atual no menu de pausa com atalho L1/R1 para pular faixa.",
                        "Shows the current track title on pause with L1/R1 skip shortcuts."),
                     [keep](bool on) { keep("show_song", on ? "on" : "off"); });
    }

    void song_list(App& app) {
        App* a = &app;
        const bool pt = ui_pt(app.config());
        audio::YourMusic& music = app.your_music();
        rows_.heading(tr(pt, "Suas músicas (marcadas tocam nas corridas)", "Your songs (checked songs play in races)"));
        for (const gt3r::race::CustomSong& song : music.library().songs()) {
            const bool on = music.playlist().checked(song.id);
            std::string label = song.title.empty() ? song.rel : song.title;
            if (!song.artist.empty()) label += " / " + song.artist;
            rows_.toggle(Ui::elide_scaled(label, 220.0f, TextScale::Body), on, tr(pt, "Na lista", "Active"), tr(pt, "Fora", "Off"),
                         tr(pt, "Ative para incluir esta faixa na rotação das corridas.",
                            "Enable to include this track in race rotation."),
                         [a, id = song.id](bool next) { a->your_music().set_checked(id, next); });
        }
    }

    void choose_music_folder(App& app) {
        if (music_picking_) return;
        const bool pt = ui_pt(app.config());
        if (app.scripted()) {
            if (const char* path = SDL_getenv("GT4R_DIALOG")) app.set_music_folder(path);
            return;
        }
        if (!gt3r::platform::start_folder_pick(app.window(), app.music_folder(), gt3r::platform::FolderUse::Music))
            return say(tr(pt, "Não foi possível abrir o seletor de pastas", "Could not open folder picker"), true);
        music_picking_ = true;
    }

    void poll_music_pick(App& app) {
        if (pack_picking_) return;
        const std::optional<gt3r::platform::FolderAnswer> answer = gt3r::platform::take_folder_pick();
        if (!answer) return;
        const bool pt = ui_pt(app.config());
        music_picking_ = false;
        using Kind = gt3r::platform::FolderAnswer::Kind;
        music_refused_ = answer->kind == Kind::NoAccess;
        switch (answer->kind) {
        case Kind::Picked: app.set_music_folder(answer->path); return;
        case Kind::Cancelled: break;
        case Kind::NoAccess: say(tr(pt, "Acesso negado: use 'Permitir acesso a músicas' para liberar.", "Music access denied: use 'Allow music access'."), true); break;
        case Kind::Elsewhere: say(tr(pt, "Escolha uma pasta local do aparelho (não na nuvem).", "Choose a local device folder (not cloud storage)."), true); break;
        default: say(tr(pt, "Não foi possível abrir o seletor de pastas.", "Could not open folder picker."), true); break;
        }
        app.follow_music_folder(false);
    }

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
        const std::string first = in.device_name(0);
        rows_.heading(tr(pt, "Jogadores", "Players"));
        rows_.action(tr(pt, "Controles do Jogador 1", "Player 1 controls"),
                     app.touch_ui() && first == "Keyboard" ? std::string(tr(pt, "Tela sensível ao toque", "Touch screen")) : first,
                     tr(pt, "configurar", "configure"),
                     tr(pt, "Mapeamento de botões, sensibilidade de direção, vibração e force feedback.",
                        "Button bindings, steering sensitivity, rumble and wheel force feedback."),
                     [a] { a->push(make_controls_screen(*a, 0)); });
        rows_.action(tr(pt, "Controles do Jogador 2", "Player 2 controls"), in.device_name(1),
                     tr(pt, "configurar", "configure"),
                     tr(pt, "Define o controle e os botões do segundo jogador em tela dividida.",
                        "Configure controller and bindings for Player 2 in split-screen."),
                     [a] { a->push(make_controls_screen(*a, 1)); });
        const auto keep = [a] {
            input::save_config(a->input(), a->config());
            a->save_config();
        };
        if (!gt3r::platform::is_mobile()) {
            rows_.choice(tr(pt, "Outra janela na frente", "Another window in front"),
                         {tr(pt, "Pausa a corrida", "Race pauses"), tr(pt, "Controles seguem ativos", "Controllers keep driving")},
                         in.background(),
                         tr(pt, "Define se o carro continua respondendo ao volante quando outra janela ganha foco.",
                            "Keeps wheel/gamepad input active when another window is focused."),
                         [&in, keep](size_t i) { in.set_background(i == 1), keep(); });
        }
#ifdef SDL_PLATFORM_WINDOWS
        SettingsRow& xbox = rows_.choice(tr(pt, "Driver de controles Xbox", "Xbox controller driver"),
                                         {"XInput", tr(pt, "Raw Input (gatilhos)", "Raw Input (triggers)")},
                                         in.xbox_rawinput(),
                                         tr(pt, "Raw Input ativa os motores de vibração independentes nos gatilhos do controle Xbox.",
                                            "Raw Input enables independent impulse trigger motors on Xbox controllers."),
                                         [&in, keep](size_t i) { in.set_xbox_rawinput(i == 1), keep(); });
        if (const char* started = SDL_GetHint(SDL_HINT_JOYSTICK_RAWINPUT); started && in.xbox_rawinput() != (*started == '1'))
            xbox.tag = tr(pt, "ao reiniciar", "after restart");
#endif
        if (app.touch_ui()) touch(app);
        rows_.heading(tr(pt, "Dispositivos conectados", "Connected devices"));
        const std::vector<std::string> names = in.device_names();
        for (const std::string& n : names)
            rows_.info(n, tr(pt, "ativo", "active"), tr(pt, "Dispositivo de entrada detectado pelo sistema.", "Input device detected by the system."));
        if (names.empty())
            rows_.info(app.touch_ui() ? tr(pt, "Somente tela sensível ao toque", "Touch screen only") : tr(pt, "Somente teclado", "Keyboard only"), "",
                       tr(pt, "Conecte um controle Bluetooth, USB ou use os controles do Quest.",
                          "Connect a Bluetooth/USB controller or use the Quest controllers."));
    }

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
        rows_.action(tr(pt, "Layout dos botões", "Button layout"), "", tr(pt, "editar", "edit"),
                     tr(pt, "Posicione, redimensione ou oculte os botões na tela.", "Move, resize or hide on-screen controls."),
                     [a] { a->push(make_touch_editor_screen()); });
        rows_.choice(tr(pt, "Controles na tela", "On-screen controls"),
                     {tr(pt, "Ao tocar", "On touch"), tr(pt, "Sempre visíveis", "Always shown"), tr(pt, "Ocultos", "Hidden")},
                     size_t(c.mode), tr(pt, "Quando os botões virtuais aparecem na tela.", "When virtual controls appear."),
                     [set](size_t i) { set([&](TC& n) { n.mode = TC::Mode(i); }); });
        rows_.choice(tr(pt, "Direção por toque", "Touch steering"),
                     {tr(pt, "Arrastar à esquerda", "Drag left half"), tr(pt, "Inclinar aparelho", "Tilt device"),
                      tr(pt, "Botões esquerda/direita", "Left & right buttons")},
                     size_t(c.steering), tr(pt, "Método de esterço ao jogar na tela de toque.", "Steering method on touch screens."),
                     [set](size_t i) { set([&](TC& n) { n.steering = TC::Steering(i); }); });
        rows_.choice(tr(pt, "Pedais", "Pedals"),
                     {tr(pt, "Mais alto, mais força", "Higher = harder"), tr(pt, "Pressão do toque", "Touch pressure"),
                      tr(pt, "Sempre no máximo", "Always full")},
                     size_t(c.pedals), tr(pt, "Como a intensidade do acelerador e freio é controlada.", "How throttle and brake intensity respond."),
                     [set](size_t i) { set([&](TC& n) { n.pedals = TC::Pedals(i); }); });
        rows_.slider(tr(pt, "Arrasto para esterço total", "Steering drag range"), c.steer_range, 0.03f, 0.5f, 0.01f,
                     [percent, pt](float v) { return percent(v) + tr(pt, " da tela", " of screen"); },
                     tr(pt, "Distância de arrasto necessária para virar o volante até o batente.", "Drag distance for full steering lock."),
                     [set](float v) { set([&](TC& n) { n.steer_range = v; }); });
        rows_.slider(tr(pt, "Inclinação para esterço total", "Tilt for full lock"), c.tilt_range, 10, 90, 1,
                     [](float v) { return std::to_string(int(std::lround(v))) + "°"; },
                     tr(pt, "Ângulo de inclinação do aparelho para esterço máximo.", "Device tilt angle for full steering lock."),
                     [set](float v) { set([&](TC& n) { n.tilt_range = v; }); });
        rows_.toggle(tr(pt, "Olhar ao redor", "Look around"), c.look,
                     tr(pt, "Ligado", "On"), tr(pt, "Desligado", "Off"),
                     tr(pt, "Permite girar a câmera arrastando na área livre da tela.", "Allows dragging open screen area to look around."),
                     [set](bool on) { set([&](TC& n) { n.look = on; }); });
        rows_.slider(tr(pt, "Opacidade dos controles", "Controls opacity"), c.opacity, 0.05f, 1, 0.05f, percent,
                     tr(pt, "Transparência dos botões virtuais na pista.", "Transparency of on-screen buttons."),
                     [set](float v) { set([&](TC& n) { n.opacity = v; }); });
        rows_.slider(tr(pt, "Tamanho dos controles", "Controls size"), c.size, 0.6f, 1.6f, 0.05f, percent,
                     tr(pt, "Escala geral dos botões virtuais.", "Overall scale of virtual buttons."),
                     [set](float v) { set([&](TC& n) { n.size = v; }); });
        rows_.choice(tr(pt, "Lado dos pedais", "Pedals side"),
                     {tr(pt, "Direita", "Right"), tr(pt, "Esquerda", "Left")}, c.left_handed,
                     tr(pt, "Inverte o lado dos pedais e da direção para canhotos.", "Swaps pedals and steering sides."),
                     [set](size_t i) { set([&](TC& n) { n.left_handed = i == 1; }); });
        if (gt3r::InputManager::phone_vibration_available()) {
            gt3r::InputManager& in = app.input();
            rows_.toggle(tr(pt, "Vibração do aparelho", "Phone vibration"), in.phone_vibration(),
                         tr(pt, "Ligada", "On"), tr(pt, "Desligada", "Off"),
                         tr(pt, "Usa a vibração do aparelho quando o controle não tem motor.", "Uses device vibration when controller lacks rumble."),
                         [a, &in](bool on) {
                             in.set_phone_vibration(on);
                             input::save_config(a->input(), a->config());
                             a->save_config();
                         });
        }
    }

    // --- Views & Replays ---

    void config_row(App& app, SettingsList& target, const char* label, const char* section, const char* key,
                    const std::vector<std::pair<std::string, std::string>>& options, const char* otherwise, const char* desc) {
        App* a = &app;
        std::string now = gt3r::to_lower(app.config().get(section, key).value_or(otherwise));
        if (std::none_of(options.begin(), options.end(), [&](const auto& o) { return o.first == now; })) now = otherwise;
        target.pick(label, options, now, desc, [a, section, key](const std::string& v) {
            a->config().set(section, key, v);
            a->save_config();
            a->log_display();
        });
    }

    void views(App& app) {
        const bool pt = ui_pt(app.config());
        rows_.heading(tr(pt, "Corridas", "Races"));
        config_row(app, rows_, tr(pt, "Câmeras disponíveis", "Available cameras"), "cameras", "race_views",
                   {{"original", tr(pt, "As três do jogo", "Game's three")}, {"all", tr(pt, "Todas", "All")}}, "original",
                   tr(pt, "Define se o botão de câmera alterna só entre as 3 clássicas ou libera câmeras extras.",
                      "Cycles only the 3 classic cameras or unlocks extra angles."));
        config_row(app, rows_, tr(pt, "Estabilidade da câmera interna", "In-car camera stability"), "cameras", "in_car_shake",
                   {{"off", tr(pt, "Estável", "Steady")}, {"on", tr(pt, "Tremer como no jogo", "Original shake")}}, "on",
                   tr(pt, "Estável remove a trepidação artificial da câmera do PS2 para maior conforto.",
                      "Steady removes artificial PS2 camera shake for smoother driving."));
        rows_.heading("Replays");
        const std::vector<std::pair<std::string, std::string>> drawn{{"off", tr(pt, "Desligado", "Off")},
                                                                     {"on", tr(pt, "Original do jogo", "Original")}};
        config_row(app, rows_, tr(pt, "Profundidade de campo", "Depth of field"), "video", "depth_of_field",
                   {{"off", tr(pt, "Desligado", "Off")}, {"standard", tr(pt, "Padrão", "Standard")}, {"high", tr(pt, "Alta", "High")}}, "high",
                   tr(pt, "Desfoque cinematográfico de fundo nas câmeras de replay.",
                      "Cinematic background blur during replay cameras."));
        config_row(app, rows_, tr(pt, "Distorção de calor", "Heat haze"), "video", "heat_haze", drawn, "off",
                   tr(pt, "Efeito de ar quente saindo do escapamento e do asfalto nos replays.",
                      "Heat shimmer rising from exhausts and tarmac in replays."));
        config_row(app, rows_, tr(pt, "Vinheta", "Vignette"), "video", "replay_vignette", drawn, "on",
                   tr(pt, "Escurecimento suave nas bordas da lente durante os replays.",
                      "Subtle edge darkening on replay cameras."));
        config_row(app, rows_, tr(pt, "Rastro de movimento", "Motion trail"), "video", "replay_trail", drawn, "on",
                   tr(pt, "Rastro luminoso de faróis e velocidade nas tomadas de replay.",
                      "Light trails and motion blur accents during replays."));
        if (!app.gpu())
            for (SettingsRow& r : rows_.rows) r.enabled = false;
    }

    // --- Disc & Saves ---

    void disc(App& app) {
        App* a = &app;
        const bool pt = ui_pt(app.config());
        if (!discs_known_) {
            discs_known_ = true;
            discs_.clear();
            for (const std::string& p : app.recent_discs())
                discs_.push_back({p, p.find("://") != std::string::npos || gt3r::host_path_exists(p), app.disc_record(p)});
        }
        const std::string current = app.disc() ? app.config().get("game", "disc").value_or("") : "";
        rows_.heading(tr(pt, "Disco e Saves", "Disc & Saves"));
        if (app.disc()) {
            const DiscInfo& d = app.disc()->info();
            rows_.info(tr(pt, "Disco atual", "Current disc"),
                       d.description + (d.serial.empty() ? std::string() : ", " + d.key + " v" + d.version),
                       tr(pt, "Imagem de disco Gran Turismo 4 carregada nesta sessão.",
                          "Gran Turismo 4 disc image currently loaded."));
            if (!d.problem.empty()) {
                SettingsRow& r = rows_.info(tr(pt, "Integridade", "Integrity"), tr(pt, "incompleta", "incomplete"), d.problem);
                r.bad = true;
            }
        }
        rows_.action(tr(pt, "Abrir imagem de disco", "Open disc image"), ".iso / .chd",
                     tr(pt, "escolher arquivo", "choose file"),
                     tr(pt, "Carrega outra imagem de disco do GT4 ou GT4 Prologue (.iso ou .chd).",
                        "Opens another GT4 or GT4 Prologue disc image (.iso or .chd)."),
                     [a] { a->show_open_dialog(); });
        if (!app.last_error().empty()) {
            rows_.info(tr(pt, "Erro ao abrir disco", "Disc open error"), Ui::elide_scaled(app.last_error(), 190.0f, TextScale::Tab), app.last_error()).bad = true;
        }
        rows_.action(tr(pt, "Jogos salvos", "Saved games"), "", tr(pt, "abrir lista", "open list"),
                     tr(pt, "Gerencia seus saves, cria novos perfis ou importa cartões de memória do PS2.",
                        "Manage saves, create new profiles or import PS2 memory cards."),
                     [a] { a->push(make_saves_screen(*a)); });
        SettingsRow& saves = rows_.action(tr(pt, "Pasta de saves", "Save folder"),
                                          app.save_dir_chosen() ? app.save_dir() : std::string(tr(pt, "pasta de dados", "data folder")),
                                          tr(pt, "escolher outra", "choose another"),
                                          tr(pt, "Local onde seus saves, replays e fotos são gravados.",
                                             "Folder where saves, replays and photos are stored."),
                                          [this, a] { folder_.open_folder(*a); });
        if (app.save_dir_chosen()) saves.other = [this, a] { use_save_folder(*a, ""); }, saves.other_hint = tr(pt, "pasta padrão", "default folder");

        rows_.choice(tr(pt, "Iniciar o app em", "Start app in"),
                     {tr(pt, "Direto no jogo", "Straight into game"), tr(pt, "Tela inicial (Hub)", "Home screen (Hub)")},
                     app.config().get("game", "start").value_or("game") == "hub",
                     tr(pt, "Escolhe se o app abre direto na tela do GT4 ou no menu principal do GT4R.",
                        "Chooses whether launch goes straight into GT4 or opens the GT4R Hub."),
                     [a](size_t i) {
                         a->config().set("game", "start", i ? "hub" : "game");
                         a->save_config();
                     });

        if (!discs_.empty()) {
            rows_.heading(tr(pt, "Discos recentes", "Recent discs"));
            for (const Known& k : discs_) {
                const bool open = !current.empty() && gt3r::platform::same_disc_path(k.path, current);
                const std::string what = k.record ? k.record->description + (k.record->modified ? tr(pt, ", modificado", ", modified") : "") : std::string();
                SettingsRow& r = rows_.action(gt3r::platform::disc_file_name(k.path),
                                              open ? tr(pt, "em uso", "in use") : !k.there ? tr(pt, "não encontrado", "not found") : what,
                                              open || !k.there ? "" : tr(pt, "abrir", "open"),
                                              tr(pt, "Troca rapidamente para este disco (Quadrado remove da lista).",
                                                 "Quickly switch to this disc (Square removes from recent list)."),
                                              [a, open, k] {
                                                  if (!open && k.there) a->request_disc(k.path);
                                              });
                r.bad = !k.there;
                r.other = [this, a, path = k.path] { a->forget_disc(path), discs_known_ = false; };
                r.other_hint = tr(pt, "tirar da lista", "remove");
            }
        }

        // Online, Updates, Discord, and system logs tucked cleanly into Advanced
        SettingsList adv;
        adv.heading(tr(pt, "Online e Atualizações", "Online & Updates"));
        {
            const std::string now = online_server(app.config());
            std::vector<std::pair<std::string, std::string>> servers{{"", tr(pt, "nenhum", "none")}, {kOfferedServer, kOfferedServer}};
            if (!now.empty() && now != kOfferedServer) servers.emplace_back(now, now);
            adv.pick(tr(pt, "Servidor online", "Internet server"), servers, now,
                     tr(pt, "Servidor relay usado para encontrar salas de corrida pela internet.",
                        "Relay server used for internet race lobbies."),
                     [a](const std::string& v) {
                         a->config().set("online", "server", v);
                         a->save_config();
                     });
        }
        updates_rows(app, adv);

        adv.heading(tr(pt, "Pastas e Logs", "Folders & Logs"));
        adv.action(tr(pt, "Pasta de dados", "Data folder"), app.data_dir(), tr(pt, "abrir", "open"),
                   tr(pt, "Abre a pasta principal de configuração, mods e saves do GT4R.",
                      "Opens the main GT4R config, mods and saves folder."),
                   [this, a] { show(*a, a->data_dir()); });
        adv.action(tr(pt, "Capturas de tela (F12)", "Screenshots (F12)"), "", tr(pt, "abrir", "open"),
                   tr(pt, "Abre a pasta onde ficam salvas as capturas de tela tiradas com F12.",
                      "Opens the folder where F12 screenshots are saved."),
                   [this, a] {
                       SDL_CreateDirectory((a->data_dir() + "screenshots").c_str());
                       show(*a, a->data_dir() + "screenshots");
                   });
        const std::string log = gt3r::log_file::path();
        if (!log.empty()) {
            adv.action(tr(pt, "Log desta sessão", "Session log"), "", tr(pt, "abrir", "open"),
                       tr(pt, "Abre o arquivo de diagnóstico desta execução.", "Opens the diagnostic log for this session."),
                       [this, a, log] { show(*a, log); });
            const std::string before = app.data_dir() + log_file_name(true);
            if (gt3r::host_path_exists(before))
                adv.action(tr(pt, "Log da sessão anterior", "Previous session log"), "", tr(pt, "abrir", "open"),
                           tr(pt, "Abre o log da execução anterior para investigar travamentos.",
                              "Opens the previous session log to diagnose crashes."),
                           [this, a, before] { show(*a, before); });
            adv.action(tr(pt, "Copiar ambos os logs", "Copy both logs"), tr(pt, "área de transferência", "clipboard"),
                       tr(pt, "copiar", "copy"),
                       tr(pt, "Copia os logs atual e anterior para facilitar suporte e relatórios de bug.",
                          "Copies current and previous logs to clipboard for bug reports."),
                       [this, log, before, pt] { copy_logs(log, before, pt); });
        }
        adv.info(tr(pt, "Versão", "Version"), "GT4R " GT4R_VERSION " · engine " GT3R_VERSION,
                 tr(pt, "Versão do aplicativo e da engine compartilhada.", "Application and shared engine version."));
        adv.info(tr(pt, "Arquivo de configuração", "Config file"), app.config_path(),
                 tr(pt, "Caminho completo do config.ini em disco.", "Full path to config.ini on disk."));

        append_advanced_drawer(kDisc, adv, pt, "Avançado (Online, Updates e Logs)", "Advanced (Online, Updates & Logs)",
                               "Servidor online, atualizações, Discord, pastas de dados e logs de diagnóstico.",
                               "Online relay server, updates, Discord, data folders and diagnostic logs.");
    }

    void updates_rows(App& app, SettingsList& target) {
        App* a = &app;
        const bool pt = ui_pt(app.config());
        Updates& up = updates();
        const bool launcher = started_by_launcher();
        target.choice(launcher ? tr(pt, "Verificar versão online", "Online version check") : tr(pt, "Buscar atualizações", "Check for updates"),
                      {tr(pt, "Manual", "Manual only"), tr(pt, "Ao iniciar", "At startup")}, Updates::enabled(app),
                      tr(pt, "Verifica se existe uma versão mais recente do GT4 Revisited.",
                         "Checks whether a newer GT4 Revisited release is available."),
                      [a](size_t i) { Updates::set_enabled(*a, i == 1); });
        target.action(tr(pt, "Verificar agora", "Check now"), up.status_text(),
                      tr(pt, "consultar", "check"),
                      tr(pt, "Consulta o servidor de atualizações imediatamente.", "Queries the update server immediately."),
                      [a] { updates().check_now(*a); });
        const gt3r::net::UpdateLinks links = up.links();
        const bool due = up.prompt() != gt3r::net::UpdatePrompt::None;
        if (!launcher) {
            target.action(tr(pt, "Baixar atualização", "Download update"),
                          due ? std::string(tr(pt, "versão ", "version ")) + up.latest().number()
                              : up.known() ? std::string(tr(pt, "atualizado", "up to date")) : std::string(tr(pt, "desconhecida", "unknown")),
                          tr(pt, "abrir", "open"),
                          tr(pt, "Abre o diálogo para baixar a versão mais recente.", "Opens the download dialog for the latest release."),
                          [] { updates().open_dialog(); })
                .enabled = due;
        }
        target.action(tr(pt, "Notas da versão", "Release notes"),
                      links.notes.empty() ? std::string(tr(pt, "indisponível", "unavailable")) : links.notes,
                      tr(pt, "abrir", "open"),
                      tr(pt, "Abre no navegador o que mudou na última versão.", "Opens release notes in the browser."),
                      [] { updates().open_notes(); })
            .enabled = !links.notes.empty();
        if (Presence::supported() && !Presence::app_id(app).empty()) {
            target.toggle(tr(pt, "Status no Discord", "Discord Rich Presence"), Presence::enabled(app),
                          tr(pt, "Ligado", "On"), tr(pt, "Desligado", "Off"),
                          tr(pt, "Mostra no seu perfil do Discord a pista e o carro que você está dirigindo.",
                             "Shows your current track and car on your Discord profile."),
                          [a](bool on) { discord_status().set_enabled(*a, on); });
        }
    }

    void use_save_folder(App& app, const std::string& path) {
        const bool pt = ui_pt(app.config());
        bool its_own = false;
        const std::string why = app.set_save_dir(path, &its_own);
        if (!why.empty()) return say(why, true);
        say(std::string(its_own ? tr(pt, "Usando saves existentes em: ", "Using existing saves in: ")
                                : tr(pt, "Saves e fotos agora ficam em: ", "Saves and photos stored in: ")) +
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
        if (scripted_ || SDL_SetClipboardText(text.c_str()))
            say(std::string(tr(pt, "Logs copiados (", "Logs copied (")) + std::to_string(text.size() / 1024 + 1) + " KB).");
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
        return out.empty() ? tr(pt, "sem conteúdo ativo", "no game content") : out;
    }

    void mods(App& app) {
        App* a = &app;
        const bool pt = ui_pt(app.config());
        rows_.heading(tr(pt, "Mods e Texturas HD", "Mods & HD Textures"));
        rows_.action(tr(pt, "Instalar mod (.zip)", "Install mod (.zip)"),
                     gt3r::platform::is_mobile() ? ".zip" : tr(pt, "escolher ou arrastar", "choose or drop"),
                     tr(pt, "escolher arquivo", "choose file"),
                     tr(pt, "Instala carros, pistas ou pacotes de textura a partir de um arquivo .zip.",
                        "Installs cars, tracks or texture packs from a .zip archive."),
                     [this, a] { archive_.open_file(*a, kZipFilters, SDL_arraysize(kZipFilters)); });
        {
            const settings::Video v = app.video();
            rows_.toggle(tr(pt, "Pacotes de textura HD", "HD texture packs"), v.texture_packs,
                         tr(pt, "Ativos", "Active"), tr(pt, "Originais do jogo", "Original textures"),
                         tr(pt, "Substitui texturas originais do PS2 pelas versões remasterizadas dos mods ativos.",
                            "Replaces original PS2 textures with remastered textures from enabled mods."),
                         [a](bool on) {
                             settings::Video n = a->video();
                             n.texture_packs = on;
                             a->set_video(n);
                         });
        }

        if (app.vfs() && !app.vfs()->mods().empty()) {
            rows_.heading(tr(pt, "Instalados (o de cima vence conflitos)", "Installed (top wins conflicts)"));
            const bool in_race = detail::is_race_active(&app);
            for (const settings::ModPlace& place : places(app)) {
                for (const gt3r::ModInfo& m : app.vfs()->mods()) {
                    if (m.id != place.id) continue;
                    const std::optional<std::string> cfg = in_race ? app.config().get(app.vfs()->mods_section(), m.id) : std::optional<std::string>{};
                    const bool enabled = cfg ? (*cfg == "on") : m.enabled;
                    SettingsRow& r = rows_.choice(
                        m.version.empty() ? m.name : m.name + "  " + m.version,
                        {tr(pt, "Desativado", "Off"), tr(pt, "Ativo", "Active")}, enabled,
                        tr(pt, "Use Esquerda/Direita para ligar ou desligar, X para abrir detalhes e prioridade, Quadrado para remover.",
                           "Left/Right toggles on/off, Cross opens details and priority, Square removes."),
                        [this, a, pt, id = m.id](size_t i) {
                            a->set_mod_enabled(id, i == 1);
                            if (detail::is_race_active(a))
                                say(tr(pt, "As alterações de mods valem ao sair da corrida.", "Mod changes apply after leaving the race."));
                        });
                    r.value = (m.for_disc ? r.value : std::string(tr(pt, "Outro disco", "Other disc"))) + " · " + contents(m, pt);
                    r.enabled = true;
                    if (!m.for_disc) r.change = nullptr;
                    r.press = [this, id = m.id] {
                        mod_ = id;
                        message_.clear();
                        list_row_ = rows_.selected;
                        list_first_ = rows_.scroll.first;
                        rows_.selected = 0;
                        rows_.scroll.first = 0;
                    };
                    r.press_hint = tr(pt, "detalhes", "details");
                    r.other = [this, a, id = m.id] { ask_remove(*a, id); };
                    r.other_hint = tr(pt, "remover", "remove");
                }
            }
        } else {
            rows_.info(tr(pt, "Nenhum mod instalado", "No mods installed"), "",
                       tr(pt, "Use 'Instalar mod (.zip)' acima para adicionar carros, pistas ou texturas HD.",
                          "Use 'Install mod (.zip)' above to add cars, tracks or HD texture packs."));
        }

        // Power-user mod authoring tools tucked into Advanced
        SettingsList adv;
        adv.action(tr(pt, "Abrir pasta de mods", "Open mods folder"), app.mods_dir(), tr(pt, "abrir", "open"),
                   tr(pt, "Abre no gerenciador de arquivos a pasta onde os mods ficam descompactados.",
                      "Opens the directory where mods are stored."),
                   [this, a] { show(*a, a->mods_dir()); });
        adv.action(tr(pt, "Adicionar pacote PCSX2", "Add PCSX2 texture pack"), tr(pt, "pasta ou ZIP", "folder or ZIP"),
                   tr(pt, "escolher", "choose"),
                   tr(pt, "Importa pacotes de textura feitos para PCSX2 (pasta solta ou arquivo ZIP).",
                      "Imports PCSX2-format texture packs from a folder or ZIP."),
                   [this, a, pt] {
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
        adv.action(tr(pt, "Extrair texturas do jogo", "Dump game textures"), tr(pt, "~1 GB em PNG", "~1 GB as PNG"),
                   tr(pt, "extrair", "save"),
                   tr(pt, "Exporta as texturas originais do disco em PNG para criação de novos pacotes HD.",
                      "Exports original disc textures as PNG for creating texture packs."),
                   [this, a, pt] {
                       question_.ask(tr(pt, "Extrair texturas do jogo?", "Dump game textures?"),
                                     {tr(pt, "Salva texturas de carros, pistas e itens em PNG.", "Saves car, course and UI textures as PNG."),
                                      tr(pt, "Leva alguns minutos e ocupa cerca de 1 GB em:", "Takes a few minutes and ~1 GB in:"),
                                      Ui::elide(dump_dir(*a), 340)},
                                     tr(pt, "Extrair", "Save"), tr(pt, "Cancelar", "Cancel"), [this, a] { dump_.start(*a, dump_dir(*a)); });
                   });
        append_advanced_drawer(kMods, adv, pt, "Avançado (Ferramentas de Mod)", "Advanced (Mod Authoring Tools)",
                               "Pasta de mods, importação de pacotes PCSX2 e extração de texturas originais.",
                               "Mods folder, PCSX2 texture pack import and original texture dumper.");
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
            rows_.toggle(tr(pt, "Ativo no jogo", "Enabled in game"), enabled,
                         tr(pt, "Ativo", "Active"), tr(pt, "Desativado", "Off"),
                         tr(pt, "Liga ou desliga este mod sem apagar os arquivos.", "Enables or disables this mod without deleting it."),
                         [this, a, pt, id](bool on) {
                             a->set_mod_enabled(id, on);
                             if (detail::is_race_active(a))
                                 say(tr(pt, "As alterações de mods valem ao sair da corrida.", "Mod changes apply after leaving the race."));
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
                         tr(pt, "mover", "move"),
                         tr(pt, "Faz os arquivos deste mod vencerem conflitos contra o mod acima.", "Makes this mod override the one above it."),
                         [this, a, all, at] { reorder(*a, all, at, -1); });
        if (at + 1 < all.size())
            rows_.action(tr(pt, "Descer prioridade", "Move down"), std::string(tr(pt, "abaixo de ", "below ")) + name_of(app, all[at + 1].id),
                         tr(pt, "mover", "move"),
                         tr(pt, "Coloca este mod abaixo do próximo na ordem de carregamento.", "Moves this mod lower in load priority."),
                         [this, a, all, at] { reorder(*a, all, at, 1); });
        rows_.action(tr(pt, "Pasta do mod", "Mod folder"), m->root, tr(pt, "abrir", "open"),
                     tr(pt, "Abre a pasta deste mod no gerenciador de arquivos.", "Opens this mod's folder."),
                     [this, a, root = m->root] { show(*a, root); });
        rows_.action(tr(pt, "Remover mod", "Remove mod"), "", tr(pt, "remover", "remove"),
                     tr(pt, "Apaga permanentemente a pasta e o conteúdo deste mod.", "Permanently deletes this mod's folder."),
                     [this, a, id] { ask_remove(*a, id); });
        rows_.info(tr(pt, "Conteúdo", "Contents"), contents(*m, pt));
        if (!m->author.empty()) rows_.info(tr(pt, "Autor", "Author"), m->author);
        for (const std::string& line : Ui::wrap_scaled(m->description, 326.0f, TextScale::Body)) rows_.info(line, "");
        mod_makers(app, *m);
        mod_cars(app, *m);
        if (!m->events.empty() || !m->liveries.empty())
            rows_.info(tr(pt, "Eventos e pinturas de mods ainda não são lidos pelo jogo", "Mod events and liveries are not supported yet"), "");
    }

    void mod_makers(App& app, const gt3r::ModInfo& m) {
        if (m.makers.empty()) return;
        const bool pt = ui_pt(app.config());
        rows_.heading(tr(pt, "Montadoras do mod", "Mod makers"));
        db::SpecDb* sdb = m.active() ? app.db() : nullptr;
        if (!sdb) {
            rows_.info(count_text(m.makers.size(), tr(pt, "montadora", "maker"), tr(pt, "montadoras", "makers")),
                       m.active() ? tr(pt, "banco de carros não carregado", "database not loaded") : tr(pt, "desativado", "inactive"));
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
            const bool replaced = s.error.empty() && def && def->file != s.file;
            rows_.info(s.name.empty() ? s.key : s.name,
                       !s.error.empty() ? s.error
                       : replaced ? std::string(tr(pt, "substituída por ", "replaced by ")) + def->mod
                       : s.warnings.empty() ? tr(pt, "no jogo", "loaded")
                                            : std::string(tr(pt, "no jogo; ", "loaded; ")) + s.warnings.front());
            if (s.error.empty())
                for (size_t i = 1; i < s.warnings.size() && i < 4; ++i) rows_.info("", s.warnings[i]);
        }
    }

    void mod_cars(App& app, const gt3r::ModInfo& m) {
        if (m.cars.empty()) return;
        const bool pt = ui_pt(app.config());
        rows_.heading(tr(pt, "Carros do mod", "Mod cars"));
        db::SpecDb* sdb = m.active() ? app.db() : nullptr;
        if (!sdb) {
            rows_.info(count_text(m.cars.size(), tr(pt, "carro", "car"), tr(pt, "carros", "cars")),
                       m.active() ? tr(pt, "banco de carros não carregado", "database not loaded") : tr(pt, "desativado", "inactive"));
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
            say(tr(pt, "A nova prioridade vale ao sair da corrida.", "New mod priority applies after leaving the race."));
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
                          a->course_ahead().forget();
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
        page_ = kMods;
        mod_.clear();
        focus_ = Focus::Rows;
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
        if (job_ && asked_ && !question_.open() && job_->stage() == InstallJob::Stage::Planned) job_.reset(), asked_ = false;
    }

    struct Known {
        std::string path;
        bool there = false;
        std::optional<gt3r::platform::DiscRecord> record;
    };

    bool scripted_ = false;
    int page_ = 0, list_row_ = 0, list_first_ = 0;
    Focus focus_ = Focus::Rows;
    int profile_sel_ = 0;
    int advanced_row_index_ = -1;
    std::array<bool, kPages> advanced_open_{};
    bool look_again_ = true, discs_known_ = false, message_bad_ = false, previewing_ = false, asked_ = false;
    bool song_list_ = false, music_picking_ = false, music_refused_ = false;
    bool stage_fallback_resolved_ = false;
    std::string stage_fallback_car_;
    float last_w_ = 640.0f, last_h_ = 360.0f;
    float curtain_right_ = 386.0f;
    ShowroomStage stage_;
    VrProfileState vr_profile_;
    SettingsList rows_;
    UiRect back_rect_{};
    UiRect tabs_[kPages]{};
    std::vector<UiRect> lang_rects_;
    std::vector<UiRect> profile_rects_;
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
