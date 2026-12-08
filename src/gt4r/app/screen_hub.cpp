// The home screen with a disc open, and its Developer tools: the cars and courses by name, the menu
// pages, the asset browser.

#include "gt4r/app/app.h"
#include "gt4r/settings/wheel_choice.h"
#include "gt4r/app/screen_saves.h"
#include "gt4r/app/settings_vr.h"
#include "gt4r/app/ui/settings_ui.h"
#include "gt4r/app/ui_lang.h"
#include "gt4r/app/page.h"

#include "base/log.h"
#include "gt4r/formats/course/course_file.h"
#include "gt4r/formats/db/mod_cars.h"
#include "gt4r/formats/db/mod_courses.h"
#include "gt4r/formats/model/car_model.h"
#include "gt4r/formats/model/mdls.h"
#include "gt4r/menu/project.h"
#include "gt4r/net/identity.h"
#include "gt4r_version.h"

#include <algorithm>

namespace gt4r {

namespace {

// The 3D viewer over the database's cars: each car's showroom model (car/menu/<model>), else its
// race model (car/lod/<model>).
std::unique_ptr<Screen> make_cars_screen(App& app) {
    std::vector<db::CarEntry> cars = app.db()->cars();
    std::vector<std::string> items;
    for (const db::CarEntry& c : cars) items.push_back(c.name.empty() ? c.label : c.name);
    return make_model_viewer("Cars", std::move(items), [cars](App& a, size_t i) {
        const db::CarEntry& c = cars[i];
        // The showroom model (its paints inside), else the race model with its paint file.
        for (const char* folder : {"car/menu/", "car/lod/"}) {
            const std::optional<Bytes> data = a.vfs()->read(folder + c.model);
            if (!data || !car::CarFile::is_car(*data)) continue;
            const std::optional<Bytes> pat = a.vfs()->read(folder + c.model + ".pat");
            db::SpecDb::WheelLayout l;
            car::Wheels w;
            if (a.db()->car_wheels(c.label, l)) {
                w.wheelbase = l.wheelbase;
                for (int k = 0; k < 2; ++k) w.outer_width[k] = l.outer_width[k], w.tire_diameter[k] = l.tire_diameter[k], w.tire_width[k] = l.tire_width[k];
            }
            return car::build_car(*data, pat ? ByteSpan(*pat) : ByteSpan{}, &w, car::Options{}, c.label);
        }
        throw FormatError("This car has no model on the disc (" + c.model + ").");
    });
}

// The same over the courses that have a file (crs/<label>).
std::unique_ptr<Screen> make_courses_screen(App& app) {
    std::vector<db::CourseEntry> courses;
    for (db::CourseEntry& c : app.db()->courses())
        if (app.vfs()->exists("crs/" + c.label)) courses.push_back(std::move(c));
    std::vector<std::string> items;
    for (const db::CourseEntry& c : courses) items.push_back(c.name.empty() || c.name == c.label ? c.label : c.name + "  (" + c.label + ")");
    return make_model_viewer("Courses", std::move(items), [courses](App& a, size_t i) {
        const std::optional<Bytes> data = a.vfs()->read("crs/" + courses[i].label);
        if (!data) throw FormatError("Could not read crs/" + courses[i].label);
        course::ModelOptions o;
        o.sky = true;
        return course::build_course_model(*data, o, courses[i].label);
    });
}

// The home screen, GT4 Revisited's own menu (developer_ false): the game, Quick race, Online battle, its saves, the settings, the controls, the mods, the
// save editor, the disc library, Quit; Developer tools (developer_ true): the disc's cars, courses and
// menu pages, the asset browser and a race set up by hand.
class HubScreen : public Screen {
public:
    explicit HubScreen(bool developer) : developer_(developer) {}

    bool menu_input_any_device() const override { return true; } // (a way to Settings whatever the controllers are set to)
    bool update_prompts() const override { return true; }      // (the update dialog at startup: app/updates.h)

    void update(App& app, double) override {
        const MenuInput& m = app.menu();
        if (items_.empty() || disc_ != app.disc()) build(app);
        sel_ = std::clamp(sel_ + m.vertical(), 0, int(items_.size()) - 1);
        bool press = m.pressed(PadButton::Cross);
        for (const RowPointer::Hit& h : mouse_.read(app)) sel_ = h.row, press = press || h.click;
        if (developer_ && m.pressed(PadButton::Triangle)) return app.pop();
        if (press) {
            try {
                switch (items_[size_t(sel_)].action) {
                case 0: app.push(make_cars_screen(app)); break;
                case 1: app.push(make_courses_screen(app)); break;
                case 2: app.push(make_browser_screen()); break;
                case 29: app.push(make_wheel_choice_screen()); break;
                case 3: app.show_open_dialog(); break;
                case 5: app.push(make_menu_viewer(app)); break;
                case 6: app.push(make_race_screen(app)); break;
                case 7: app.push(make_game_screen(app)); break;
                case 30: app.push(make_quick_race_screen(app, true)); break;
                case 26: app.push(make_quick_race_screen(app)); break;
                case 28: app.push(make_online_game_screen(app)); break;
                case 8: app.push(make_controls_screen(app)); break;
                case 9: app.push(make_saves_screen(app)); break;
                case 22: app.push(make_save_editor(app)); break;
                case 27: app.push(make_database_screen(app)); break;
                case 20: app.push(make_settings_screen(app)); break;
                case 21: app.push(make_settings_screen(app, kModsPage)); break;
                case 23: app.push(make_hub_screen(true)); break;
                case 25: app.push(make_settings_screen(app, kDiscPage)); break;
                case 24: app.pop(); return;
                default: app.quit(); break;
                }
                error_.clear();
                items_.clear(); // (the notes as they are when this page is back)
            } catch (const std::exception& e) {
                error_ = e.what();
                LOG_WARN("Home screen: %s", e.what());
            }
        }
    }

    void render(App& app, Ui& ui) override {
        using namespace ui_theme;
        const bool pt = ui_pt(app.config());
        if (last_pt_ != pt) {
            last_pt_ = pt;
            build(app);
        }
        ui.fill(0, 0, ui.width(), ui.height(), kCanvas);
        if (developer_) page_header(app, ui, tr(pt, "FERRAMENTAS DEV", "DEVELOPER TOOLS"), GT4R_VERSION, tr(pt, "< Voltar", "< Back"));
        else {
            ui.fill(0, 0, ui.width(), 24, kRail);
            ui.fill(0, 24, ui.width(), 1, kBorderHair);
            ui.text(16, 8, "GT4 REVISITED", kAccent);
            const std::string vr_lbl = vr_active_profile_label(app, pt);
            if (!vr_lbl.empty()) {
                const float vw = Ui::text_width(vr_lbl);
                ui.text_right(ui.width() - 14, 8, vr_lbl, kTextSecondary);
                ui.fill_circle(ui.width() - 14 - vw - 8, 12, 2.5f, kEmerald);
            } else {
                ui.text_right(ui.width() - 14, 8, GT4R_VERSION, kTextMuted);
            }
        }
        const DiscInfo& d = app.disc()->info();
        ui.text(24, 34, d.description, kTextPrimary);
        ui.text(24, 46, (d.serial.empty() ? std::string() : d.key + "  v" + d.version) + (d.verified ? "" : d.modified ? tr(pt, "  (cópia modificada)", "  (a modified copy)") : tr(pt, "  (versão não verificada)", "  (not a tested release)")), kTextMuted);
        const float row = items_.size() > 12 ? 19.0f : items_.size() > 11 ? 20.0f : 22.0f;
        mouse_.begin();
        for (size_t i = 0; i < items_.size(); ++i) {
            const float y = 74 + float(i) * row;
            const bool on = int(i) == sel_;
            const gt3r::UiRect box{20, y - 3, 304, row - 3};
            ui.fill_round(box.x, box.y, box.w, box.h, 5, on ? kSurfaceFocus : kSurface);
            if (on) {
                ui.frame_round(box.x, box.y, box.w, box.h, 5, 1, kBorderFocus);
                ui.fill_round(box.x + 1, box.y + 3, 2, box.h - 6, 1, kAccent);
            } else {
                ui.frame_round(box.x, box.y, box.w, box.h, 5, 1, kBorderHair);
            }
            ui.text(32, y + 1, items_[i].label, on ? kTextPrimary : kTextSecondary);
            if (!items_[i].note.empty()) {
                const bool accent_note = items_[i].action == 20 || items_[i].action == 30;
                ui.text_right(314, y + 1, Ui::elide(items_[i].note, 175), accent_note ? kAccent : kTextMuted);
            }
        }
        mouse_.rows(0, 0, int(items_.size()), 20, 71, 304, row);
        float y = 78;
        if (!items_.empty())
            for (const std::string& line : Ui::wrap(items_[size_t(std::clamp(sel_, 0, int(items_.size()) - 1))].help, 276)) ui.text(344, y, line, kTextPrimary), y += 13;
        y += 10;
        if (!developer_)
            for (const std::string& line : Ui::wrap(app.disc()->info().game == Game::Prologue
                                                        ? (app.touch_ui() ? tr(pt, "No jogo, toque em GT4R menu ao lado do título para voltar aqui.", "In the game, tap GT4R menu beside the title to come back here.")
                                                                          : tr(pt, "No jogo, aperte {Select} na tela de título ou clique em GT4R menu para voltar aqui.", "In the game, press {Select} on the title, or click GT4R menu beside it, to come back here."))
                                                        : (app.touch_ui() ? tr(pt, "No jogo, toque em GT4R menu ao lado do título ou do mapa do Modo GT para voltar aqui.", "In the game, tap GT4R menu beside the title or Gran Turismo mode's map to come back here.")
                                                                          : tr(pt, "No jogo, aperte {Select} no título ou clique em GT4R menu (ou na pausa da corrida) para abrir as configurações.", "In the game, press {Select} on the title, or use the Pause panel during any race to open VR settings.")),
                                                    276))
                ui.text(344, y, line, kTextMuted), y += 12;
        y += 8;
        if (!d.problem.empty())
            for (const std::string& line : Ui::wrap(d.problem, 276)) ui.text(344, y, line, kCoral), y += 12;
        const std::string error = error_.empty() ? app.last_error() : error_;
        for (const std::string& line : Ui::wrap(error, 276)) ui.text(344, y + 8, line, kCoral), y += 12;
        ui.fill(0, ui.safe().bottom() - 17, ui.width(), 1, kBorderHair);
        ui.footer(developer_ ? tr(pt, "{Up/Down}: selecionar  {Cross}: abrir  {Triangle}: voltar", "{Up/Down}: select  {Cross}: open  {Triangle}: back")
                             : tr(pt, "{Up/Down}: selecionar  {Cross}: abrir", "{Up/Down}: select  {Cross}: open"));
    }

private:
    struct Item {
        std::string label, note, help;
        int action;
    };
    void build(App& app) {
        items_.clear();
        disc_ = app.disc();
        const bool pt = ui_pt(app.config());
        last_pt_ = pt;
        if (!developer_) {
            const bool prologue = app.disc()->info().game == Game::Prologue;
            const std::string vr_lbl = vr_active_profile_label(app, pt);
            items_.push_back({tr(pt, "Jogar", "Play"), "", prologue ? tr(pt, "Gran Turismo 4 Prologue desde a abertura.", "Gran Turismo 4 Prologue from the start: the opening movie, then the title.") : tr(pt, "Gran Turismo 4 completo desde a tela de título.", "Gran Turismo 4 from the start: the opening movie, then the title."), 7});
            if (!prologue) {
                size_t mod_tracks = 0, mod_cars = 0;
                try {
                    if (db::SpecDb* sdb = app.db()) {
                        mod_tracks = sdb->mod_courses().labels().size();
                        mod_cars = sdb->mod_cars().labels().size();
                    }
                } catch (const std::exception&) {
                }
                std::string ac_note;
                if (mod_tracks > 0 && mod_cars > 0)
                    ac_note = std::to_string(mod_tracks) + tr(pt, " pistas · ", " tracks · ") + std::to_string(mod_cars) + tr(pt, " carros", " cars");
                else if (mod_tracks > 0)
                    ac_note = std::to_string(mod_tracks) + (mod_tracks == 1 ? tr(pt, " pista AC", " AC track") : tr(pt, " pistas AC", " AC tracks"));
                else if (mod_cars > 0)
                    ac_note = std::to_string(mod_cars) + (mod_cars == 1 ? tr(pt, " carro AC", " AC car") : tr(pt, " carros AC", " AC cars"));
                else
                    ac_note = tr(pt, "Pistas & Carros AC", "AC Tracks & Cars");
                items_.push_back({tr(pt, "Time Trial VR · Mods AC", "VR Time Trial · AC Mods"),
                                  std::move(ac_note),
                                  tr(pt, "Atalho direto em Time Trial solo (0 oponentes) já filtrado nas pistas e carros AC instalados.",
                                     "Direct solo Time Trial (0 opponents) pre-filtered to your installed AC/mod tracks and cars."),
                                  30});
            }
            if (prologue) items_.push_back({tr(pt, "Corrida rápida", "Quick race"), "", tr(pt, "Corrida avulsa em qualquer pista com qualquer carro, sem salvar progresso.", "Arcade's single race on any of its courses with any of its cars. Nothing is saved to your game."), 26});
            else items_.push_back({tr(pt, "Corrida rápida", "Quick race"), "", tr(pt, "Qualquer pista e carro do jogo na hora (Time Trial, Arcade, Licenças e Missões), sem alterar seu save.", "Any event of the game with any car: Gran Turismo mode's races, the license tests, the missions and Arcade's single race. Nothing is unlocked and nothing is saved to your game."), 26});
            if (net::online_disc(app.disc()->info()))
                items_.push_back({tr(pt, "Corrida online", "Online battle"), "", tr(pt, "Corra contra outros jogadores na rede local ou pela internet.", "Race other players over the local network or the internet: open a lobby, join one by its code, or find one on the local network."), 28});
            items_.push_back({vr_lbl.empty() ? tr(pt, "Configurações", "Settings") : tr(pt, "Configurações VR", "VR Settings"),
                              vr_lbl,
                              tr(pt, "Perfis gráficos VR (Ultra 72 Hz, Alto 72 Hz, Performance 90 Hz), HUD, cockpit, áudio, controles e mods.", "VR graphics profiles (Ultra 72 Hz, High 72 Hz, Performance 90 Hz), HUD, cockpit, audio, controls and mods."), 20});
            items_.push_back({tr(pt, "Jogos salvos", "Saved games"), "", tr(pt, "Carregue um save, crie outro perfil ou importe um Memory Card do PS2.", "Your games: load one, start a new one beside the others, delete one, or move one to or from a PlayStation 2 memory card image."), 9});
            items_.push_back({tr(pt, "Controles", "Controls"), app.touch_ui() && app.input().device_name(0) == "Keyboard" ? std::string(tr(pt, "Tela de toque", "Touch screen")) : app.input().device_name(0), tr(pt, "Mapeamento de botões, direção, vibração, gatilhos e force feedback.", "Which controller drives, the race controls and your own bindings, steering, rumble, triggers and a wheel's force feedback."), 8});
            items_.push_back({"Mods", app.vfs()->mods().empty() ? std::string() : std::to_string(app.vfs()->mods().size()), tr(pt, "Instale carros, pistas e pacotes de textura HD, e ajuste prioridades.", "Install mods and texture packs, and choose which are used."), 21});
            items_.push_back({tr(pt, "Catálogo de carros", "Car database"), "", tr(pt, "Todos os carros do disco com ficha técnica, potência, peças e eventos.", "Every car of the disc: its specifications, power and torque, the tune shops' parts and the events it may enter."), 27});
            items_.push_back({tr(pt, "Editor de save", "Save editor"), "", tr(pt, "Edite créditos, garagem, licenças e eventos de um save com segurança.", "Change a saved game: credits, the garage, licenses, events and more. The save as it was is kept."), 22});
            items_.push_back({tr(pt, "Discos...", "Discs..."), "", tr(pt, "Troque ou adicione imagens de disco (.iso / .chd).", "Your disc library: switch to another disc, or add one."), 25});
            items_.push_back({tr(pt, "Ferramentas dev", "Developer tools"), "", tr(pt, "Visualizador 3D de carros e pistas, explorador de arquivos e corrida manual.", "Viewers for the disc's cars, courses, menu pages and files, and a race set up by hand."), 23});
#if !defined(SDL_PLATFORM_IOS)
            items_.push_back({tr(pt, "Sair", "Quit"), "", tr(pt, "Fecha o GT4 Revisited.", "Leave GT4 Revisited."), 4});
#endif
            return;
        }
        size_t cars = 0, courses = 0;
        try {
            if (db::SpecDb* sdb = app.db()) {
                cars = sdb->cars().size();
                for (const db::CourseEntry& c : sdb->courses()) courses += app.vfs()->exists("crs/" + c.label);
            }
        } catch (const std::exception& e) {
            error_ = e.what();
        }
        if (cars) items_.push_back({"Cars", std::to_string(cars), "Every car of the disc in 3D, with its paints.", 0});
        if (courses) items_.push_back({"Courses", std::to_string(courses), "Every course of the disc in 3D.", 1});
        if (cars && courses && app.gpu()) items_.push_back({"Drive", "", "A race set up by hand: any course, any car, the computer's cars, the view.", 6});
        if (const size_t menus = menu::list_projects([&app](const std::string& f) { return app.vfs()->list_dir(f); }).size())
            items_.push_back({"Menu pages", std::to_string(menus) + " projects", "The game's menu projects, one at a time, with what their scripts do.", 5});
        items_.push_back({"Asset browser", std::to_string(app.disc()->files().size()) + " files", "The disc's files: pictures, models, sounds and tables.", 2});
        if (cars) {
            const size_t own = settings::load_wheel_choice(app.save_dir()).size();
            items_.push_back({"Car wheel texture choice", own ? std::to_string(own) + " kept" : std::string(),
                              "The cars whose showroom wheels keep their own texture in races; every other car's takes its race wheel's colors.", 29});
        }
        items_.push_back({"Back", "", "Back to the home screen.", 24});
    }
    bool developer_ = false;
    bool last_pt_ = true;
    std::vector<Item> items_;
    const Disc* disc_ = nullptr;
    RowPointer mouse_;
    int sel_ = 0;
    std::string error_;
};

} // namespace

std::unique_ptr<Screen> make_hub_screen(bool developer) { return std::make_unique<HubScreen>(developer); }

} // namespace gt4r
