#pragma once

// The car faces of the running menus (MCarFace): the car's showroom model (car/menu/<model>) in
// its paint, placed and turned as its car model says, lit by the face's lights, reflecting the
// face's picture, drawn over the page with the face's camera. docs/formats/menu.md, "Cars".

#include "gt4r/formats/model/mdls_skin.h"
#include "gt4r/menu/faces_car.h"
#include "gt4r/menu/model_motion.h"
#include "gt4r/menu/model_stream_prologue.h"
#include "gt4r/menu/project.h"
#include "gt4r/menu/stage_motion.h"
#include "gt4r/race/car_visual.h"
#include "render/view3d.h"

#include <SDL3/SDL_render.h>

#include <functional>
#include <future>
#include <map>
#include <memory>
#include <optional>
#include <string>

namespace gt4r {

class App;
class MenuMovies;

class MenuCars {
public:
    explicit MenuCars(App& app);
    ~MenuCars();

    // `frame`: the menus' picture count (Runtime::frame()): the motions step once a picture; `motion_frame`: the model
    // motions' (Runtime::motion_frame()).
    void begin_frame(u64 frame, u64 motion_frame);
    void end_frame();
    // Draws a car face (PageDrawer::draw_live): `at` its rectangle in the page, `dst` on the screen.
    void draw(const menu::LiveWidget& face, menu::Project* project, const std::string& page, const menu::Rect& at, const SDL_FRect& dst, float opacity);
    size_t shown() const { return faces_.size(); }
    // The faces' views and the drawing targets let go (another screen covers the menus, so end_frame does not run);
    // when `drop_assets` is true (entering a race or photo shoot), also release cached showroom cars, stage models,
    // model sets and environment textures to free unified RAM/VRAM.
    void release_pictures(bool drop_assets = false);
    // While still, the cars' motions (their turning, their fading in) do not step: while a transition brings their page
    // in, so a car fades in once its page is in, as in a recording of the original's course pages.
    void set_still(bool still) { still_ = still; }
    // How much a transition grows the pages this picture (1 none): the faces' 3D pictures are made at the size they have
    // once the page is in and stretched, so their targets are not made anew picture by picture while the page grows.
    void set_page_scale(float k) { page_scale_ = k > 0 ? k : 1; }
    // Whether a car was fading in in the last picture: the pages are then drawn into a picture of their own, so the car's
    // face can read what is behind it (draw).
    bool fading() const { return fading_; }
    // Whether a car of a face drawn in the last picture is still being built (it goes on only while its face is
    // drawn; a car whose face is no longer drawn is not waited for).
    bool loading() const {
        for (const auto& [w, f] : faces_)
            if (const auto it = cars_.find(f.car); it != cars_.end() && it->second && !it->second->failed && !it->second->visual) return true;
        return false;
    }
    // For a face with a model stream (Prologue's new-car page): the film it stands in, and the
    // scripts' onStreamFinish told at the stream's end.
    const MenuMovies* movies = nullptr;
    std::function<void(menu::LiveWidget& face, const std::string& function)> on_event;

private:
    struct Car {
        std::unique_ptr<race::CarVisual> visual;
        race::CarSpec spec;
        bool failed = false;
        std::future<std::unique_ptr<race::CarVisual>> loading; // being built on a worker
        std::unique_ptr<race::CarVisual> building;              // built, being sent to the GPU
        u64 asked = 0;                                          // when it was asked for (ns)
        u64 last_used = 0;                                      // shown_ counter when last requested/drawn (LRU eviction)
        race::CarVisual::Shadow shadow;                         // the shadow's look last set
        bool shadow_set = false;
    };
    struct Face {
        std::weak_ptr<script::Heap> widget;
        std::string car; // car_code#paint#wing#wheel: the one drawn (while another of the same car loads, the last one ready)
        bool seen = false;
        u64 stepped = 0; // the picture its motion was last stepped to
        std::string stream; // the model stream it stands in, "" : none
        std::optional<menu::ModelStream> stream_file;
        bool stream_told = false;
        // The posed copies of its skinned sets, one per model motion (two motions of one set are
        // two copies in a picture).
        std::vector<std::unique_ptr<gt3r::render::GpuModel>> posed;
        // Its own 3D view: the car drawn once a shown picture, at the render scale (MenuCars::draw).
        std::unique_ptr<gt3r::render::View3D> view;
        u64 drawn = 0; // the shown picture (shown_) it was last drawn in
    };
    // A model set of a page's packs (loadModelSet): its models as stored, and for a skinned set
    // its bones and the vertices' weights.
    struct ModelSet {
        std::vector<std::unique_ptr<gt3r::render::GpuModel>> models; // by model index
        std::vector<gt3r::scene::Model> stored;                     // by model index (skinned sets)
        std::vector<mdls::Bone> bones;
        std::vector<mdls::Symbol> symbols;
        mdls::SkinTable skin;
        int skinned_model = -1; // the model drawn with the bones (symbol SKINNING)
    };
    // `wing`: a fitted wing's WING label, "" none; `wheel`: a fitted wheel's WHEEL label, "" the car's own.
    Car* car(const std::string& code, int color, const std::string& wing, const std::string& wheel);
    // Reap completed async car loads and evict least-recently-used showroom models beyond kMaxCachedCars.
    void prune_cars();
    // The face's camera and lights by its model stream; false: it has none.
    bool stream_view(const menu::LiveWidget& face, menu::CarFaceSettings& s);
    SDL_GPUTexture* env_texture(menu::Project* project, const std::string& page, const std::string& path);

    App& app_;
    bool still_ = false;
    float page_scale_ = 1;
    bool fading_ = false, fading_now_ = false; // a car fading in: in the last picture, in this one
    // A car fading in (a normal face): what the page shows behind its face, read before the car is drawn, laid back over it.
    SDL_Texture* behind_ = nullptr;
    std::unique_ptr<gt3r::render::View3D> view_;
    std::unique_ptr<gt3r::render::View3D> mirror_view_; // the cars' mirrored copies (`mirror`)
    SDL_Texture* mirror_target_ = nullptr; // its picture, added to the page
    std::map<std::string, std::unique_ptr<Car>> cars_; // by code#paint#wing#wheel
    std::map<const menu::LiveWidget*, Face> faces_;
    u64 frame_ = 0, motion_frame_ = 0;
    u64 shown_ = 0; // the pictures shown (begin_frame calls): a menu frame can be shown more than once
    std::map<std::string, std::string> models_; // car label -> model file name
    std::map<u64, SDL_GPUTexture*> env_; // by image_key
    std::vector<gt3r::render::DrawItem> items_;
    void load_stage();
    // The stage's backdrops at their weights over the page, softened (0x1D5588, 0x1D5620, 0x1D56B0).
    void draw_backdrops(const std::vector<gt3r::render::DrawItem>& backdrops, const gt3r::render::Mat4& view, const gt3r::render::Mat4& proj,
                        const gt3r::render::Vec3& eye, const SDL_FRect& page_rect, float opacity);
    std::unique_ptr<gt3r::render::View3D> stage_view_;
    // The stage's reflection picture (menu/select/env.mdl) at its time: each model's sphere map made once on a worker, added
    // at the backdrops' weights (0x1D5AE8). Null until made.
    SDL_GPUTexture* stage_environment();
    using SphereMap = std::vector<std::array<float, 3>>;
    std::future<std::vector<SphereMap>> env_loading_;
    std::vector<SphereMap> env_maps_;
    SDL_GPUTexture* env_picture_ = nullptr;
    u64 env_made_ = 0; // the picture it was last made in
    SDL_Texture* stage_target_ = nullptr;         // the backdrops' picture
    SDL_Texture* focus_targets_[2] = {};          // its blurred half-size copies
    // The car-selection stage: its backdrops (menu/select/bg.mdl's models), camera and light
    // motions, and its time.
    std::vector<std::unique_ptr<gt3r::render::GpuModel>> stage_;
    std::unique_ptr<menu::StageMotion> camera_motion_, light_motion_;
    std::unique_ptr<gt3r::render::GpuModel> stage_tire_; // menu/select/tire.mdl: what a wheel throws its shadow with
    std::unique_ptr<gt3r::render::GpuModel> stage_tire_depth_; // the same writing depth only (each throw once where it covers)
    float stage_time_ = 0;
    u64 stage_stepped_ = 0; // the picture the stage's time was last stepped to
    void step_stage();
    // The stage's camera at its time (menu/select/camera.mot); false without one.
    bool stage_camera(const menu::FaceView& v, gt3r::render::Mat4& view, gt3r::render::Mat4& proj, gt3r::render::Vec3& eye) const;
    std::vector<gt3r::render::DrawItem> backdrops() const;
    bool stage_tried_ = false;
    // A face's camera motion and model sets (loadModelOptionMotion, loadModelSet), read from the
    // page's packs once (null: not there).
    const menu::StageMotion* option_motion(menu::Project* project, const std::string& page, const std::string& path);
    const ModelSet* model_set(menu::Project* project, const std::string& page, const std::string& path);
    const menu::SkeletonMotion* skeleton_motion(menu::Project* project, const std::string& page, const std::string& path);
    // The model sets drawn by their motions (loadModelMotion) into `out` (0x156AA0); `fade` their
    // opacity.
    void add_model_motions(Face& f, const menu::CarFaceSettings& s, const menu::CarMotion& m, menu::Project* project, const std::string& page,
                           const gt3r::render::Mat4& car, const race::CarSpec& spec, float fade, std::vector<gt3r::render::DrawItem>& out);
    std::map<std::string, std::unique_ptr<menu::StageMotion>> option_motions_;
    std::map<std::string, std::unique_ptr<ModelSet>> model_sets_;
    std::map<std::string, std::unique_ptr<menu::SkeletonMotion>> skeleton_motions_;
    std::array<float, 2> body_length(const std::string& code, const race::CarSpec& spec);
    std::map<std::string, std::array<float, 2>> body_lengths_; // car code -> metres ahead of and behind its middle
    // How far each axle's wheels can hang below the body while a jack raises it (metres; the car as
    // sold built as the program's showroom car, sim/showroom.h): {0, 0} when unknown.
    std::array<float, 2> wheel_droop(const std::string& code);
    std::map<std::string, std::array<float, 2>> droops_;
    struct Sim; // the program and the showroom car's builder (made when a lift first needs them)
    std::unique_ptr<Sim> sim_;
};

} // namespace gt4r
