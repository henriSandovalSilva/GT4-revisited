#include "gt4r/app/picture_shape.h"
#include "gt4r/app/race_hud.h"
#include "formats/pcsx2_textures.h"
#include "gt4r/app/kanji_cells.h"
#include "gt4r/menu/kanji_font.h"
#include "gt4r/app/game_area.h"
#include "gt4r/app/touch_clear.h"
#include "gt4r/menu/text_layout.h"

#include "base/log.h"
#include "disc/core_image.h"
#include "formats/gs_memory.h"
#include "formats/text/text_layout.h"
#include "gt4r/menu/font.h"
#include "gt4r/menu/image_pack.h"
#include "gt4r/menu/text_table.h"

#include <optional>

#include <algorithm>
#include <cmath>
#include <array>
#include <map>
#include <memory>

namespace gt4r {

namespace {

using race::DisplayPlace;
using race::DisplayRect;
using race::Rgba8;
namespace element = race::element;

constexpr float kPi = 3.14159265f;
// The display's canvas is 640 x 480 (y down); on a wide picture it runs from x = -106.667 to
// 746.667, and the whole is drawn at one scale so that everything keeps its shape. On a picture
// narrower than 4:3 it fits the width, in the middle, and the parts at the top and the bottom move
// out to the picture's edges (EdgeScope). (game_area.h.)
float scale() { return game_area::scale(); }

constexpr u32 kTextGray = 0x80C8C8C8u, kMeterBlue = 0x80E3B896u, kNeutral = 0x80808080u, kRefuelTint = 0x805EA8F2u;

// Where the canvas' own (0, 0) lies on it: moved while a two-player half's display is drawn.
SDL_FPoint origin{0, 0};
// Ours: how far the parts drawn now move down (canvas units): on a picture narrower than 4:3 the top's up and the bottom's down by
// what the canvas has above and below it, to the picture's edges.
float edge_y = 0;
// Ours, touch screens: a group of parts drawn smaller about a corner of theirs (canvas units), as GroupScale sets it.
struct Shrink {
    float k = 1, px = 0, py = 0, dy = 0; // (dy: then moved down so far)
};
Shrink shrink;
SDL_FRect to_ui(const DisplayRect& r) {
    const float k = scale(), g = shrink.k;
    const float x = shrink.px + (r.x - shrink.px) * g, y = shrink.py + (r.y - shrink.py) * g + shrink.dy;
    return {(x + origin.x + game_area::side()) * k, (y + origin.y + edge_y + game_area::top()) * k, r.w * g * k, r.h * g * k};
}
SDL_FPoint to_ui(float x, float y) {
    const float k = scale(), g = shrink.k;
    x = shrink.px + (x - shrink.px) * g, y = shrink.py + (y - shrink.py) * g + shrink.dy;
    return {(x + origin.x + game_area::side()) * k, (y + origin.y + edge_y + game_area::top()) * k};
}
struct OriginScope {
    explicit OriginScope(SDL_FPoint at) { origin = at; }
    ~OriginScope() { origin = {0, 0}; }
};
struct GroupScale {
    explicit GroupScale(const Shrink& to) : was(shrink) { shrink = to; }
    ~GroupScale() { shrink = was; }
    Shrink was;
};
// The parts of the top (`dir` -1) or the bottom (1) of the display while it lasts.
struct EdgeScope {
    explicit EdgeScope(float dir) : was(edge_y) { edge_y = dir * game_area::top(); }
    ~EdgeScope() { edge_y = was; }
    float was;
};

struct TouchShiftScope { // (the moves are the race display's only: the pages drawn after it keep the program's places)
    TouchShiftScope(float right, float left) { race::set_touch_shift(right, left); }
    ~TouchShiftScope() { race::set_touch_shift(0, 0); }
};

// A text color: the GS color's RGB as it is, its alpha with 0x80 as opaque.
Rgba8 text_color(u32 c, float opacity) {
    Rgba8 o;
    o.r = u8(c), o.g = u8(c >> 8), o.b = u8(c >> 16);
    o.a = u8(std::clamp(float(std::min(255u, (c >> 24) * 255u / 128u)) * opacity, 0.0f, 255.0f));
    return o;
}

// Pen flags of the game's text draw.
constexpr int kEndsAtPen = 2, kCentered = 3, kMiddleOfLine = 12;
// The element aligns the line itself and draws it from its left edge (race_hud's draw_text).
constexpr int kPlain = 0x100;

// The frame the display's texts are placed on now (its projection): a half's while it is drawn, else the one-view display's.
std::optional<race::DisplayFrame> text_frame;
struct TextFrameScope {
    explicit TextFrameScope(const race::DisplayFrame& f) : was(text_frame) { text_frame = f; }
    ~TextFrameScope() { text_frame = was; }
    std::optional<race::DisplayFrame> was;
};

} // namespace

// A glyph's place in a font's disc picture (`src`) moved to the picture drawn (menu::shown_atlas).
static void scale_to_atlas(SDL_FRect& src, const gt3r::text::LatinFont& font, int variant) {
    const auto k = menu::atlas_scale(font, variant);
    src = {src.x * k[0], src.y * k[1], src.w * k[0], src.h * k[1]};
}

struct RaceHud::Impl {
    struct Picture {
        SDL_Texture* texture = nullptr;
        float w = 0, h = 0;
    };
    SDL_Renderer* r = nullptr;
    gt3r::text::FontFile fonts;
    std::map<std::string, const gt3r::text::LatinFont*> font_by_name;
    std::map<std::pair<const gt3r::text::LatinFont*, int>, SDL_Texture*> atlases;
    std::map<std::string, menu::FontSpacing> spacing; // the fonts' GT4 spacing (FT01 +0x14, +0x15) by name
    gt3r::text::FontFile menu_fonts; // the movies' (font/menu.fnt)
    gt3r::text::FontFile race_fonts; // the movies' on Prologue's disc (font/race.fnt: FC_16 .. FC_48, DC_12)
    // Prologue's disc: its movies' fonts and their wide-picture rule. (Every Gran Turismo 4 disc carries font/race.fnt and
    // Prologue's movies too, which its program does not use: the disc decides, not the files.)
    bool prologue = false;
    std::map<std::pair<const race::StrobeMovie*, size_t>, SDL_Texture*> movie_textures;
    std::map<std::pair<const race::StrobeMovie*, size_t>, SDL_Texture*> gradient_textures; // (a gradient's ramp, 256 x 1)
    Bytes pack_file;
    std::optional<menu::ImagePack> pack;
    std::map<std::string, Picture> pictures;
    Picture course_logo;
    race::DisplayLayout layout, total, mode1, split[2]; // (the halves': above and below, side by side)
    const race::DisplayLayout* cur = &layout; // the layout drawn now
    std::array<menu::TextColor, 4> button_colors{};
    std::vector<race::DialFace> rev_faces, speed_faces, speed_faces_by[2]; // the speedometer's: now, km/h, mph
    race::CourseMap map;
    SDL_Texture* map_texture = nullptr;
    std::optional<menu::TextTable> words;
    std::string language; // the pack's
    // The region's double-byte font (0x108D80's race choice: Korea's kr_race.kf) and its cells; none on US and European discs.
    std::optional<menu::KanjiFont> kanji;
    std::unique_ptr<KanjiCells> kanji_cells;
    // The face for a Latin font's double-byte characters: the one nearest its cell height.
    const menu::KanjiFace* kanji_face(const gt3r::text::LatinFont* f) const { return kanji && f ? kanji->face_for_height(f->kanji_height) : nullptr; }
    // A double-byte glyph's cell (PlacedGlyph without a font) in the face's palette for `variant`; null when there is none.
    SDL_Texture* kanji_cell(const menu::TextStyle& st, int variant, const menu::PlacedGlyph& g, SDL_FRect& src) {
        if (!st.kanji || !kanji || !kanji_cells) return nullptr;
        return kanji_cells->cell(*kanji, *st.kanji, variant, g.code, src);
    }
    bool mph = false;
    float needle_from[3] = {0, 0, 0}; // the dials' needles last frame (speed, revs, boost), for their trail
    bool needle_set = false;
    float sign_levels[2][3] = {}; // the signs' last levels (by half)
    // The suggested gear's and the shift lamp's blinkers (by half), the suggested gear's fade (in and out in 0.2 s) and
    // the gear it last showed, and each part's last time.
    race::Blinker gear_blinkers[2] = {race::suggested_gear_blinker(), race::suggested_gear_blinker()};
    race::Blinker lamp_blinkers[2] = {race::shift_lamp_blinker(), race::shift_lamp_blinker()};
    float gear_fade[2] = {};
    int gear_shown[2] = {};
    double gear_time[2] = {}, lamp_time[2] = {};
    // Seconds since a part's last frame (none when the race's clock went back or stood still, at most 0.1).
    static float since(double now, double& last) { return float(std::clamp(now - std::exchange(last, now), 0.0, 0.1)); }
    // Touch screens: the chase panel's groups tied to the right and to the left side, drawn smaller where the controls leave them
    // too little room beside the sideways G meter (ours; the shared engine's race display shrinks its meters the same way).
    Shrink lower_shrink[2]; // (0 left, 1 right)

    SDL_Texture* make_texture(const gt3r::Tex1::Image& img) {
        if (!img.width || !img.height) return nullptr;
        SDL_Texture* t = SDL_CreateTexture(r, SDL_PIXELFORMAT_RGBA32, SDL_TEXTUREACCESS_STATIC, int(img.width), int(img.height));
        if (!t) return nullptr;
        SDL_UpdateTexture(t, nullptr, img.rgba.data(), int(img.width * 4));
        shape::mark(t, img);
        SDL_SetTextureBlendMode(t, SDL_BLENDMODE_BLEND);
        SDL_SetTextureScaleMode(t, SDL_SCALEMODE_LINEAR);
        return t;
    }

    // A picture of the pack by its short name ("JP/lap"): the pack's entry image/<name>.png.
    const Picture& picture(const std::string& name) {
        auto it = pictures.find(name);
        if (it != pictures.end()) return it->second;
        Picture p;
        if (pack) {
            if (const menu::ImagePack::Entry* e = pack->find("image/" + name + ".png")) {
                try {
                    const Bytes set = pack->read(*e);
                    const gt3r::Tex1 tex = gt3r::Tex1::parse(set);
                    if (!tex.textures.empty()) {
                        gt3r::GsMemory gs;
                        tex.upload(set, gs);
                        auto replacement = gt3r::texture_pack::pcsx2_ui_picture(tex, gs, 0);
                        const gt3r::Tex1::Image img = replacement ? std::move(*replacement) : tex.decode(gs, 0);
                        p.texture = make_texture(img);
                        p.w = float(img.layout_width()), p.h = float(img.layout_height());
                    }
                } catch (const std::exception& e2) {
                    LOG_WARN("Race display: picture %s: %s", name.c_str(), e2.what());
                }
            }
        }
        return pictures.emplace(name, p).first->second;
    }

    // A picture over a rectangle of the canvas, tinted (0x80 neutral); `part`: the left part of it.
    // `straight`: the tint as the color itself (a picture that is white where drawn, its tint past 0x80).
    void draw_picture(const Picture& p, const DisplayRect& at, u32 tint, float opacity, float part = 1, bool straight = false) {
        if (!p.texture || opacity <= 0 || part <= 0) return;
        Rgba8 c = race::gs_color(tint, opacity);
        if (straight) c.r = u8(tint & 0xFF), c.g = u8((tint >> 8) & 0xFF), c.b = u8((tint >> 16) & 0xFF);
        SDL_SetTextureColorMod(p.texture, c.r, c.g, c.b);
        SDL_SetTextureAlphaMod(p.texture, c.a);
        float w = 0, h = 0;
        SDL_GetTextureSize(p.texture, &w, &h);
        const SDL_FRect src{0, 0, w * part, h};
        const SDL_FRect dst = to_ui({at.x, at.y, at.w * part, at.h});
        const shape::Anchor from_left(part < 1 ? to_ui(at.x, 0).x : std::numeric_limits<float>::quiet_NaN()); // (a part grows from the left)
        shape::render_texture(r, p.texture, &src, &dst);
    }
    // A picture at a place of the layout, at the place's size or its own.
    DisplayRect draw_at(const std::string& name, const DisplayPlace& place, u32 tint, float opacity, float part = 1) {
        const Picture& p = picture(name);
        const DisplayRect at = race::place_rect(place, p.w, p.h, true);
        draw_picture(p, at, tint, opacity, part);
        return at;
    }

    // "FC_26*80,80#1": a font, its scale in percent, its palette (1: the plain glyphs).
    struct FontSpec {
        const gt3r::text::LatinFont* font = nullptr;
        float sx = 1, sy = 1;
        int variant = 0;
    };
    FontSpec font(const char* name, float percent = 100, int variant = 0) {
        FontSpec f;
        const auto it = font_by_name.find(name);
        f.font = it == font_by_name.end() ? nullptr : it->second;
        f.sx = f.sy = percent / 100.0f;
        f.variant = variant;
        return f;
    }
    // A line of the display's text as Gran Turismo 4's text renderer lays it out (0x492978 a character, the pen's whole as its
    // width: 0x490A98, 0x491220), at the origin, its line's top at 0: x in canvas units, y in frame lines.
    menu::TextLayout layout_line(const FontSpec& f, const std::string& s, float squeeze = 1) const {
        menu::TextStyle st;
        st.font = f.font;
        if (const auto it = spacing.find(f.font->name); it != spacing.end()) st.spacing = it->second;
        st.scale_x = f.sx * squeeze, st.scale_y = f.sy;
        st.kanji = kanji_face(f.font);
        st.one_line = true;
        st.align = gt3r::text::HAlign::Left, st.valign = gt3r::text::VAlign::Top;
        return menu::layout_menu_text(s, st, 0, 0);
    }
    float text_width(const FontSpec& f, const std::string& s) const { return f.font ? layout_line(f, s).width : 0; }
    // Text at a pen of the canvas, placed as the program places it (docs/formats/race_display.md "Where a text lands"): the
    // place goes through the display's projection onto the frame (race::text_start, 0x44DCC0 -> 0x44E1E0), the line starts at
    // the place's whole pixel and line, and its glyphs are in frame pixels. `flags`: bits 0-1: 0 it starts at the pen, 2 it ends
    // there, 3 it is centered on it; bits 2-3: 0 the pen is on the baseline, 12 at the middle of the line, 4 the line's top.
    // kPlain: the element puts the line's left edge from the pen by its width itself (0x3AFD18) and draws it from there
    // (0x44E030: the left edge through the projection); otherwise the text renderer aligns it about the pen's pixel (0x44E088).
    // `squeeze`: an x factor on top of the font's. Returns the text's left edge (the element's own, before the projection, for
    // kPlain).
    float draw_text(const FontSpec& f, float x, float y, int flags, u32 color, float opacity, const std::string& s, float squeeze = 1) {
        if (!f.font || s.empty() || opacity <= 0) return x;
        const menu::TextLayout lay = layout_line(f, s, squeeze);
        const race::DisplayFrame fr = text_frame ? *text_frame : race::single_frame(game_area::side());
        const float across = float(fr.width) / (fr.right - fr.left), down = (fr.bottom - fr.top) / float(fr.height);
        int pen = flags & 15;
        float px = x;
        if (flags & kPlain) {
            if ((flags & 3) == kEndsAtPen) px = x - lay.width;
            else if ((flags & 3) == kCentered) px = x - lay.width * 0.5f;
            pen &= 12;
        }
        const race::TextStart at = race::text_start(fr, px, y + fr.shift_y, pen, lay.width * across, f.font->ascent, f.font->line_height, f.sy);
        const float left = race::frame_to_canvas_x(fr, at.x);
        const Rgba8 c = text_color(color, opacity);
        // (a font drawn narrow for a 16:9 TV widens the line about where it is aligned: picture_shape.h)
        const int how = flags & 3;
        const shape::Anchor anchor(to_ui(left + (how == kEndsAtPen ? lay.width : how == kCentered ? lay.width * 0.5f : 0.0f), 0).x);
        menu::TextStyle kst; // (the layout's double-byte face)
        kst.kanji = kanji_face(f.font);
        for (const menu::PlacedGlyph& g : lay.glyphs) {
            if (!g.sw || !g.sh) continue;
            SDL_FRect src{float(g.sx), float(g.sy), float(g.sw), float(g.sh)};
            SDL_Texture* atlas = nullptr;
            if (!g.font) atlas = kanji_cell(kst, f.variant, g, src);
            else {
                SDL_Texture*& a = atlases[{g.font, f.variant}];
                if (!a) a = make_texture(menu::shown_atlas(*g.font, f.variant));
                atlas = a;
                scale_to_atlas(src, *g.font, f.variant);
            }
            if (!atlas) continue;
            SDL_SetTextureColorMod(atlas, c.r, c.g, c.b);
            SDL_SetTextureAlphaMod(atlas, c.a);
            const SDL_FRect dst = to_ui({left + g.x, race::frame_to_canvas_y(fr, float(at.top) + g.y), g.w, g.h * down});
            shape::render_texture(r, atlas, &src, &dst);
        }
        return (flags & kPlain) ? px : left;
    }

    // Untextured triangles on the canvas (the needles, the red zone): colors as they are.
    void triangles(const std::vector<SDL_Vertex>& v) {
        if (v.size() >= 3) SDL_RenderGeometry(r, nullptr, v.data(), int(v.size() / 3 * 3), nullptr, 0);
    }
    static SDL_Vertex vertex(float x, float y, u8 red, u8 green, u8 blue, float alpha) {
        SDL_Vertex v{};
        v.position = to_ui(x, y);
        v.color = {float(red) / 255, float(green) / 255, float(blue) / 255, std::clamp(alpha, 0.0f, 1.0f)};
        return v;
    }

    void draw_top(const HudState& s);
    void draw_words(const HudState& s);
    void draw_targets(const HudState& s);
    void draw_tires(const HudState& s, const DisplayPlace& place);
    void draw_map(const HudState& s);
    // The chase panel's rectangle (L, R, C its middle, B its bottom) in its forms: the whole picture's and a stacked half's, or
    // one of two side by side (its parts tied to no side of the screen).
    struct PanelForm {
        int L = 0, R = 640, C = 320, B = 464;
        bool side = false;
        u8 right() const { return side ? 1 : 13; }
    };
    static PanelForm panel_form(const HudState& s) {
        if (s.split == 1) return {0, 640, 320, 464 - 240, false}; // (the panel is drawn 240 higher: 0x3A23C0)
        if (s.split == 2) { // (213, 464, 426 wide, tied to the left)
            const int push = int(std::lround(race::anchor_push(game_area::side())));
            return {-push, 426 - push, 213 - push, 464, true};
        }
        return {};
    }
    void draw_chase_panel(const HudState& s);
    void draw_driver_panel(const HudState& s);
    void draw_compact_meter(const HudState& s);
    void draw_time_trial(const HudState& s);
    void draw_bars(const HudState& s, float x, float y);
    void draw_suggested_gear(const DisplayRect& box, const HudState& s);
    // A round meter's shape (RaceRoundMeterBase): the pivot's offset from the rectangle's middle, the radius, the needle's
    // ends along it and its half widths at the base and the tip (all times the radius).
    struct DialShape {
        float ox = 0, oy = 15, radius = 60;
        float tail = -0.3097f, tip = 0.9613f, base_width = 0.02256f, tip_width = 0.01288f;
    };
    void draw_dial(const DisplayRect& at, const std::string& face, const DialShape& shape, float value, float min, float max, float a0,
                   float a1, float red_from, float& last_angle, float opacity);
    void draw_gear(const DisplayRect& box, const HudState& s);
    void draw_small_parts(const HudState& s, bool driver);
    void draw_shift_lamp(const HudState& s, bool driver);
    void draw_odometer(const HudState& s);
    void draw_bspec(const HudState& s, const std::string& help);
    void draw_fuel(const HudState& s, const DisplayPlace& place);
    void draw_level(const DisplayPlace& place, float level, u32 tint, float opacity);
    void draw_tooltip(const std::string& words, float opacity);
    // Text in GT4's menu layout with the pad's buttons ("%Bc"), from (x, baseline y).
    void draw_menu_text(const char* font_name, int variant, float x, float y, gt3r::text::HAlign align, u32 color, float opacity, const std::string& s,
                        float max_width = 0, float scale_x = 1, float scale_y = 1);
    void fill(const DisplayRect& at, u8 red, u8 green, u8 blue, float alpha) {
        triangles({vertex(at.x, at.y, red, green, blue, alpha), vertex(at.x + at.w, at.y, red, green, blue, alpha), vertex(at.x + at.w, at.y + at.h, red, green, blue, alpha),
                   vertex(at.x, at.y, red, green, blue, alpha), vertex(at.x + at.w, at.y + at.h, red, green, blue, alpha), vertex(at.x, at.y + at.h, red, green, blue, alpha)});
    }
    std::string speed_text(const HudState& s) const {
        char buf[16];
        std::snprintf(buf, sizeof buf, "%3d", int(std::lround(std::fabs(s.speed) * (mph ? 2.2369363f : 3.6f))));
        return buf;
    }
};

RaceHud::RaceHud(App& app, ByteSpan gtcm) : impl_(std::make_unique<Impl>()) {
    Impl& m = *impl_;
    m.r = app.renderer();
    try {
        // The system font and the double-byte font by the program's region (0x108CB8, 0x108D80): Korea's kr_system.fnt and
        // kr_race.kf; every Prologue's system.fnt (its movies' sw_16, sw_20: the name entry's letters).
        m.prologue = app.disc()->info().game == Game::Prologue;
        const std::string region = app.disc()->info().region;
        if (const std::optional<Bytes> file = app.vfs()->read(menu::system_font_path(region, m.prologue))) {
            m.fonts = menu::read_fonts(*file);
            m.spacing = menu::read_font_spacing(*file);
        }
        if (const std::string path = menu::race_kanji_font_path(region); !path.empty())
            if (const std::optional<Bytes> file = app.vfs()->read(path); file && menu::KanjiFont::is_font(*file)) {
                m.kanji = menu::KanjiFont::parse(*file);
                m.kanji_cells = std::make_unique<KanjiCells>(m.r);
            }
        for (const gt3r::text::LatinFont& f : m.fonts.fonts) m.font_by_name.emplace(f.name, &f);
        if (const std::optional<Bytes> file = app.vfs()->read("font/menu.fnt")) {
            m.menu_fonts = menu::read_fonts(*file);
            for (const auto& [name, sp] : menu::read_font_spacing(*file)) m.spacing.emplace(name, sp);
        }
        for (const gt3r::text::LatinFont& f : m.menu_fonts.fonts) m.font_by_name.emplace(f.name, &f);
        if (const std::optional<Bytes> file = m.prologue ? app.vfs()->read("font/race.fnt") : std::nullopt) {
            m.race_fonts = menu::read_fonts(*file);
            for (const auto& [name, sp] : menu::read_font_spacing(*file)) m.spacing.emplace(name, sp);
        }
        for (const gt3r::text::LatinFont& f : m.race_fonts.fonts) m.font_by_name.emplace(f.name, &f);
        // The region's pack: the disc's own region first.
        const DiscInfo& info = app.disc()->info();
        m.mph = info.region == "us" || info.region == "uk";
        std::vector<std::string> regions{info.language, "US", "GB", "JP"};
        for (const std::string& region : regions) {
            if (std::optional<Bytes> file = app.vfs()->read("race_display/gt4/" + region + "/display.gpb"); file && menu::ImagePack::is_pack(*file)) {
                m.pack_file = std::move(*file);
                m.pack.emplace(menu::ImagePack::parse(m.pack_file));
                m.language = region;
                break;
            }
        }
        // The race's words in the game's language, as its menus' (0x3AEA30: "rtext/race%s.rt2" of the language 0x624978 names,
        // 0x48EDA0): Japan's raceJP.rt2, Korea's raceKR.rt2.
        for (const std::string& region : regions)
            if (const std::optional<Bytes> file = app.vfs()->read("rtext/race" + region + ".rt2"); file && menu::TextTable::is_table(*file)) {
                m.words.emplace(menu::TextTable::parse(*file));
                break;
            }
        // The elements' places and the dials' faces are tables of the game's program.
        const std::shared_ptr<const gt3r::CoreImage> image = app.disc()->program_image();
        const gt3r::CoreImage& core = *image;
        m.layout = race::read_single_race_layout(core.program, core.load_address);
        m.mode1 = race::read_mode1_layout(core.program, core.load_address);
        m.total = race::read_total_race_layout(core.program, core.load_address);
        for (int k = 0; k < 2; ++k) m.split[k] = race::read_split_layout(core.program, core.load_address, k == 1);
        if (const auto colors = menu::find_button_colors(core.program)) m.button_colors = *colors;
        m.rev_faces = race::read_rev_faces(core.program, core.load_address);
        for (int k = 0; k < 2; ++k) m.speed_faces_by[k] = race::read_speed_faces(core.program, core.load_address, k == 1);
        m.speed_faces = m.speed_faces_by[m.mph ? 1 : 0];
        m.map = race::CourseMap::parse(gtcm);
        if (m.map.valid()) m.map_texture = m.make_texture(m.map.shown.width ? m.map.shown : m.map.image);
    } catch (const std::exception& e) {
        LOG_WARN("Race display: %s", e.what());
        m.layout = {};
    }
    if (!ready() && app.disc()->info().game != Game::Prologue) LOG_WARN("Race display: the disc's program or files are not the ones its places were read from; a plain read-out is shown");
}

void RaceHud::set_language(App& app, const std::string& language) {
    Impl& m = *impl_;
    if (language.empty() || language == m.language || !app.vfs()) return;
    std::optional<Bytes> file = app.vfs()->read("race_display/gt4/" + language + "/display.gpb");
    if (!file || !menu::ImagePack::is_pack(*file)) return;
    for (auto& [name, p] : m.pictures)
        if (p.texture) SDL_DestroyTexture(p.texture);
    m.pictures.clear();
    m.pack.reset();
    m.pack_file = std::move(*file);
    m.pack.emplace(menu::ImagePack::parse(m.pack_file));
    m.language = language;
    if (const std::optional<Bytes> t = app.vfs()->read("rtext/race" + language + ".rt2"); t && menu::TextTable::is_table(*t)) m.words.emplace(menu::TextTable::parse(*t));
}

RaceHud::~RaceHud() {
    for (auto& [name, p] : impl_->pictures)
        if (p.texture) SDL_DestroyTexture(p.texture);
    for (auto& [key, t] : impl_->atlases)
        if (t) SDL_DestroyTexture(t);
    if (impl_->map_texture) SDL_DestroyTexture(impl_->map_texture);
    if (impl_->course_logo.texture) SDL_DestroyTexture(impl_->course_logo.texture);
    for (auto& [key, t] : impl_->movie_textures)
        if (t) SDL_DestroyTexture(t);
    for (auto& [key, t] : impl_->gradient_textures)
        if (t) SDL_DestroyTexture(t);
}

void RaceHud::set_course_logo(ByteSpan set) {
    Impl& m = *impl_;
    if (m.course_logo.texture) SDL_DestroyTexture(m.course_logo.texture), m.course_logo = {};
    try {
        if (!gt3r::Tex1::is_tex1(set)) return;
        const gt3r::Tex1 tex = gt3r::Tex1::parse(set);
        if (tex.textures.empty()) return;
        gt3r::GsMemory gs;
        tex.upload(set, gs);
        auto replacement = gt3r::texture_pack::pcsx2_ui_picture(tex, gs, 0);
        const gt3r::Tex1::Image img = replacement ? std::move(*replacement) : tex.decode(gs, 0);
        m.course_logo.texture = m.make_texture(img);
        m.course_logo.w = float(img.layout_width()), m.course_logo.h = float(img.layout_height());
    } catch (const std::exception& e) {
        LOG_WARN("Race display: the course's logo: %s", e.what());
    }
}

SDL_FRect RaceHud::canvas(float edge) {
    const EdgeScope at(edge);
    return to_ui(DisplayRect{0, 0, 640, 480});
}

bool RaceHud::point_movie(const App& app, race::StrobePlayer& player) {
    using Kind = gt3r::PointerInput::Action::Kind;
    const SDL_FRect c = canvas();
    if (c.w <= 0 || c.h <= 0) return false;
    bool tapped = false;
    for (const gt3r::PointerInput::Action& a : app.pointer()) {
        if (a.kind != Kind::Hover && a.kind != Kind::Click) continue;
        const bool tap = a.kind == Kind::Click;
        if (player.point((a.x - c.x) * 640.0f / c.w, (a.y - c.y) * 480.0f / c.h, tap) && tap) tapped = true;
    }
    return tapped;
}

bool RaceHud::movie_button_at(const race::StrobePlayer& player, float x, float y) {
    const SDL_FRect c = canvas();
    return c.w > 0 && c.h > 0 && player.button_under((x - c.x) * 640.0f / c.w, (y - c.y) * 480.0f / c.h);
}

bool RaceHud::event_line_at(const HudState& s, float& x, float& y) const {
    if (s.split) return false;
    // A replay with its display off, or not yet shown, draws no event line (draw): its gap's car picture goes with it.
    if (s.replay && (!s.replay_display || s.replay_shown <= 0)) return false;
    const race::DisplayLayout& l = s.bspec && !s.replay && impl_->mode1.valid() ? impl_->mode1 : s.total_display && impl_->total.valid() ? impl_->total : impl_->layout;
    const DisplayPlace* p = l.find(element::kEventLine);
    if (!p) return false;
    x = race::place_x(*p, true), y = float(p->y);
    return true;
}

void RaceHud::draw_movie(const race::StrobeMovie& movie, const race::StrobePlayer& player, std::vector<MovieExternal>* externals) {
    Impl& m = *impl_;
    // A colour of the movie (0xAABBGGRR) through a draw's colour change. A shape without a picture is drawn in its
    // colour as the GS takes a vertex colour (RGB 0xFF full, alpha 0x80 opaque: the Race Monitor's lit row
    // 0x800099FF is orange, its 0x1A grey cells 0x1A); a picture is modulated by it (0x80 a full channel).
    auto colour = [](u32 c, const race::StrobePlayer::Draw& d, bool textured = false) {
        SDL_FColor o;
        float ch[4];
        for (int j = 0; j < 4; ++j)
            ch[j] = std::clamp(float((c >> (8 * j)) & 0xFF) / (j < 3 && !textured ? 255.0f : 128.0f) * d.mul[j] + d.add[j], 0.0f, 1.0f);
        o.r = ch[0], o.g = ch[1], o.b = ch[2], o.a = ch[3];
        return o;
    };
    // A gradient (fill kind 1) as a ramp along the fill matrix's u, 256 texels for 0 .. 1, held at its ends: each texel the
    // first pair of stops that holds its place, the colour between them (0xAABBGGRR, alpha 0x80 full); past the last stop
    // the last texel. (❓ The program's ramp is not read: judged by the Race Monitor's pace-up mark, stops red 0, yellow
    // 0.314, red 1 and then blue and magenta also at 1, which the original draws red to yellow and back,
    // 21-gtmode-deep bspec_race_monitor_show_map.png.)
    auto ramp = [&](size_t i) -> SDL_Texture* {
        SDL_Texture*& t = m.gradient_textures[{&movie, i}];
        if (t) return t;
        const auto& st = movie.gradients[i].stops;
        gt3r::Tex1::Image img;
        img.width = 256, img.height = 1;
        img.rgba.assign(256, 0);
        for (size_t k = 0; k < 256; ++k) {
            const float at = std::clamp(float(k) / 255.0f, st.front().first, std::max(st.front().first, st.back().first));
            u32 c = st.front().second;
            for (size_t j = 0; j + 1 < st.size(); ++j)
                if (at >= st[j].first && at <= st[j + 1].first) {
                    const float f = st[j + 1].first > st[j].first ? (at - st[j].first) / (st[j + 1].first - st[j].first) : 0;
                    c = 0;
                    for (int b = 0; b < 4; ++b) {
                        const float lo = float((st[j].second >> (8 * b)) & 0xFF), hi = float((st[j + 1].second >> (8 * b)) & 0xFF);
                        c |= u32(std::lround(lo + (hi - lo) * f)) << (8 * b);
                    }
                    break;
                }
            const u32 a = std::min<u32>(255, ((c >> 24) & 0xFF) * 255 / 128);
            img.rgba[k] = (c & 0x00FFFFFFu) | a << 24;
        }
        t = m.make_texture(img);
        return t;
    };
    auto texture = [&](size_t i) -> SDL_Texture* {
        SDL_Texture*& t = m.movie_textures[{&movie, i}];
        if (t) return t;
        try {
            const ByteSpan set = movie.texture_set(i);
            if (!gt3r::Tex1::is_tex1(set)) return nullptr;
            const gt3r::Tex1 tex = gt3r::Tex1::parse(set);
            if (tex.textures.empty()) return nullptr;
            gt3r::GsMemory gs;
            tex.upload(set, gs);
            auto replacement = gt3r::texture_pack::pcsx2_ui_picture(tex, gs, 0);
            gt3r::Tex1::Image img = replacement ? std::move(*replacement) : tex.decode(gs, 0);
            const float squeeze = shape::squeeze_of(img); // (before the padding below)
            // The fill matrices map the movie's size of the picture (a power of two: 128 x 64); the set's
            // texture is the picture's own size (99 x 34) at its top left. (A texture pack's picture: both
            // at its scale.)
            if (i < movie.textures.size()) {
                const double kx = double(img.width) / img.layout_width(), ky = double(img.height) / img.layout_height();
                const u32 w = u32(std::lround(movie.textures[i].width * kx)), h = u32(std::lround(movie.textures[i].height * ky));
                if (w > 0 && h > 0 && w <= 8192 && h <= 8192 && (w != img.width || h != img.height)) {
                    gt3r::Tex1::Image out;
                    out.width = w, out.height = h;
                    out.rgba.assign(size_t(w) * h, 0);
                    for (u32 y = 0; y < std::min(h, img.height); ++y)
                        std::copy_n(img.rgba.begin() + ptrdiff_t(size_t(y) * img.width), std::min(w, img.width), out.rgba.begin() + ptrdiff_t(size_t(y) * w));
                    img = std::move(out);
                }
            }
            t = m.make_texture(img);
            shape::mark(t, squeeze);
        } catch (const std::exception& e) {
            LOG_WARN("Race movie: picture %zu: %s", i, e.what());
        }
        return t;
    };
    for (const race::StrobePlayer::Draw& d : player.draw_list()) {
        // A mask's box (a track of a clip depth): what is drawn only inside it.
        struct ClipScope {
            SDL_Renderer* r;
            bool on;
            ClipScope(SDL_Renderer* renderer, const race::StrobePlayer::Draw& d, const std::function<SDL_FPoint(float, float)>& ui) : r(renderer), on(d.clipped) {
                if (!on) return;
                const SDL_FPoint a = ui(d.clip[0], d.clip[1]), b = ui(d.clip[2], d.clip[3]);
                const SDL_Rect box{int(std::floor(std::min(a.x, b.x))), int(std::floor(std::min(a.y, b.y))),
                                   std::max(0, int(std::ceil(std::abs(b.x - a.x)))), std::max(0, int(std::ceil(std::abs(b.y - a.y))))};
                SDL_SetRenderClipRect(r, &box);
            }
            ~ClipScope() {
                if (on) SDL_SetRenderClipRect(r, nullptr);
            }
        } clip_scope(m.r, d, [](float x, float y) { return to_ui(x, y); });
        if (!d.external.empty()) {
            if (externals) externals->push_back({d.external, d.m[4], d.m[5], std::hypot(d.m[0], d.m[1]), std::clamp(d.mul[3], 0.0f, 1.0f)});
            continue;
        }
        if (d.group && !d.group->triangles.empty() && d.group->fill < movie.fills.size()) {
            const race::StrobeMovie::Fill& fill = movie.fills[d.group->fill];
            const std::array<float, 16>* mat = fill.value < movie.matrices.size() ? &movie.matrices[fill.value] : nullptr;
            SDL_Texture* tex = fill.kind == 4 ? texture(fill.index) : nullptr;
            const race::StrobeMovie::Gradient* grad = fill.kind == 1 && fill.index < movie.gradients.size() ? &movie.gradients[fill.index] : nullptr;
            if (grad && !grad->stops.empty()) tex = ramp(fill.index);
            std::vector<SDL_Vertex> v;
            v.reserve(d.group->triangles.size());
            // (Prologue's movies: a shape across the whole 640 covers a wide picture too, as its 4:3 one.)
            // (And on a picture wider than 16:9 a shape across all of a 16:9 one.)
            const float side = game_area::side();
            const bool prologue = m.prologue, wider = side > 107.0f;
            const float from = prologue ? 0.5f : -106.0f, to = 640.0f - from;
            bool across = prologue || wider;
            if (across) {
                float x0 = 1e9f, x1 = -1e9f;
                for (const race::StrobeMovie::Point& p : d.group->triangles) {
                    const float x = d.m[0] * p.x + d.m[2] * p.y + d.m[4];
                    x0 = std::min(x0, x), x1 = std::max(x1, x);
                }
                across = x0 <= from && x1 >= to;
            }
            // (On a picture narrower than 4:3 a shape down the whole 480 covers it from its top to its bottom.)
            const float top = game_area::top();
            bool down = top > 0;
            if (down) {
                float y0 = 1e9f, y1 = -1e9f;
                for (const race::StrobeMovie::Point& p : d.group->triangles) {
                    const float y = d.m[1] * p.x + d.m[3] * p.y + d.m[5];
                    y0 = std::min(y0, y), y1 = std::max(y1, y);
                }
                down = y0 <= 0.5f && y1 >= 479.5f;
            }
            for (const race::StrobeMovie::Point& p : d.group->triangles) {
                SDL_Vertex x{};
                float px = d.m[0] * p.x + d.m[2] * p.y + d.m[4], py = d.m[1] * p.x + d.m[3] * p.y + d.m[5];
                if (across) px = px <= from ? std::min(px, -side - 0.5f) : px >= to ? std::max(px, 640.5f + side) : px;
                if (down) py = py <= 0.5f ? std::min(py, -top - 0.5f) : py >= 479.5f ? std::max(py, 480.5f + top) : py;
                x.position = to_ui(px, py);
                const float u = mat ? p.x * (*mat)[0] + p.y * (*mat)[4] + (*mat)[12] : 0, w = mat ? p.x * (*mat)[1] + p.y * (*mat)[5] + (*mat)[13] : 0;
                x.tex_coord = {u, w};
                if (fill.kind == 0) x.color = colour(fill.value, d);
                else x.color = colour(0x80808080u, d, true); // (a picture's or a gradient's ramp's texel, through the colour change)
                v.push_back(x);
            }
            if (grad && tex) SDL_SetRenderTextureAddressMode(m.r, SDL_TEXTURE_ADDRESS_CLAMP, SDL_TEXTURE_ADDRESS_CLAMP);
            if (tex) shape::fix(tex, v.data(), int(v.size()));
            SDL_RenderGeometry(m.r, tex, v.data(), int(v.size()), nullptr, 0);
            if (grad && tex) SDL_SetRenderTextureAddressMode(m.r, SDL_TEXTURE_ADDRESS_AUTO, SDL_TEXTURE_ADDRESS_AUTO);
        } else if (d.text && !d.words.empty()) {
            const race::StrobeMovie::TextField& t = *d.text;
            // The font string: "hm_16#1*80,80": a name, its palette (1 the plain glyphs, the movies' default:
            // their colour is the field's), its scale in percent across and down.
            const std::string spec = size_t(t.font) < movie.fonts.size() ? movie.fonts[size_t(t.font)] : std::string("hm_16");
            const size_t star = spec.find('*'), hash = spec.find('#');
            const int variant = hash != std::string::npos && hash < star ? std::atoi(spec.c_str() + hash + 1) : 1;
            Impl::FontSpec f = m.font(spec.substr(0, std::min(star, hash)).c_str(), 100, variant);
            if (star != std::string::npos) {
                const std::string sizes = spec.substr(star + 1);
                const size_t comma = sizes.find(',');
                f.sx = float(std::atof(sizes.c_str())) / 100.0f;
                f.sy = comma == std::string::npos ? f.sx : float(std::atof(sizes.c_str() + comma + 1)) / 100.0f;
            }
            // A font the disc does not have (racephoto.strb's camera numbers ask for "Futura CondensedBoldOblique"): the text
            // object's own font (0x490420 keeps its +0x10 then; ❓ which: the movies' bold one here 🔎).
            if (!f.font && star == std::string::npos && hash == std::string::npos) f = m.font("hb_24", 100, variant);
            if (!f.font) continue;
            // GT4's own text layout (menu/text_layout.h) at the glyphs' own pixel size: only the font
            // string's percentages and the instance's scale (the field's height does not scale the
            // glyphs). The field's box less its 2-unit gutter; Flash's alignment 0 left, 1 right,
            // 2 center, the first line at the box's top.
            const float sx = std::hypot(d.m[0], d.m[1]), sy = std::hypot(d.m[2], d.m[3]);
            menu::TextStyle st;
            st.font = f.font;
            if (const auto it = m.spacing.find(f.font->name); it != m.spacing.end()) st.spacing = it->second;
            st.scale_x = f.sx * sx, st.scale_y = f.sy * sy;
            // (the pad's buttons, "%B..": the Gaiji font's, at its own size; the photo pause's movie names its keys so)
            if (const auto g = m.font_by_name.find("Gaiji"); g != m.font_by_name.end()) st.gaiji = g->second;
            st.button_colors = m.button_colors;
            st.kanji = m.kanji_face(f.font);
            const float bx = d.m[0] * (t.x0 + 2) + d.m[2] * (t.y0 + 2) + d.m[4], by = d.m[1] * (t.x0 + 2) + d.m[3] * (t.y0 + 2) + d.m[5];
            const float bw = std::max(0.0f, t.x1 - t.x0 - 4) * sx, bh = std::max(0.0f, t.y1 - t.y0 - 4) * sy;
            const int align = t.align == 2 ? 1 : t.align == 1 ? 2 : 0;
            std::string words = word(d.words);
            menu::TextLayout lay = menu::layout_menu_text_in(words, st, bx, by, bw, bh, align);
            if (fitted_fields_.count(&t) && lay.width > bw && !words.empty()) {
                // Cut to the box's width, "..." after the longest start that fits with it.
                std::string cut = words;
                while (!cut.empty()) {
                    while (!cut.empty()) { // one whole UTF-8 character off the end
                        const unsigned char c = static_cast<unsigned char>(cut.back());
                        cut.pop_back();
                        if ((c & 0xC0) != 0x80) break;
                    }
                    lay = menu::layout_menu_text_in(cut + "...", st, bx, by, bw, bh, align);
                    if (lay.width <= bw) break;
                }
                words = cut + "...";
            }
            SDL_Texture*& atlas = m.atlases[{f.font, f.variant}];
            if (!atlas) atlas = m.make_texture(menu::shown_atlas(*f.font, f.variant));
            if (!atlas) continue;
            // A text field's colour is the font's (texels of 0x80) modulated by it: its RGB as it is
            // (0xFF white; the pause title's 0x79 a mid gray, as the original shows it), its alpha
            // with 0x80 opaque.
            SDL_FColor c = colour(t.color, d);
            float* rgb[3] = {&c.r, &c.g, &c.b};
            for (int j = 0; j < 3; ++j) *rgb[j] = std::clamp(float((t.color >> (8 * j)) & 0xFF) / 255.0f * d.mul[j] + d.add[j], 0.0f, 1.0f);
            SDL_SetTextureColorMod(atlas, u8(c.r * 255), u8(c.g * 255), u8(c.b * 255));
            SDL_SetTextureAlphaMod(atlas, u8(std::clamp(c.a, 0.0f, 1.0f) * 255));
            const shape::Anchor anchor(to_ui(bx + (align == 1 ? bw * 0.5f : align == 2 ? bw : 0.0f), 0).x); // (picture_shape.h)
            for (const menu::PlacedGlyph& g : lay.glyphs) {
                if (!g.sw || !g.sh) continue;
                SDL_FRect src{float(g.sx), float(g.sy), float(g.sw), float(g.sh)};
                const SDL_FRect dst = to_ui({g.x, g.y, g.w, g.h});
                if (!g.font) { // a double-byte cell, in the field's colour
                    SDL_Texture* cell = m.kanji_cell(st, f.variant, g, src);
                    if (!cell) continue;
                    SDL_SetTextureColorMod(cell, u8(c.r * 255), u8(c.g * 255), u8(c.b * 255));
                    SDL_SetTextureAlphaMod(cell, u8(std::clamp(c.a, 0.0f, 1.0f) * 255));
                    shape::render_texture(m.r, cell, &src, &dst);
                    continue;
                }
                if (g.font != f.font) { // a button of the Gaiji font: its own picture in its colour (as draw_menu_text)
                    SDL_Texture*& other = m.atlases[{g.font, 1}];
                    if (!other) other = m.make_texture(menu::shown_atlas(*g.font, 1));
                    if (!other) continue;
                    scale_to_atlas(src, *g.font, 1);
                    SDL_SetTextureColorMod(other, g.color.r, g.color.g, g.color.b);
                    SDL_SetTextureAlphaMod(other, u8(float(g.color.a) * std::clamp(c.a, 0.0f, 1.0f)));
                    shape::render_texture(m.r, other, &src, &dst);
                    continue;
                }
                scale_to_atlas(src, *f.font, f.variant);
                shape::render_texture(m.r, atlas, &src, &dst);
            }
        }
    }
}

bool RaceHud::ready() const { return impl_->layout.valid() && impl_->pack && !impl_->font_by_name.empty(); }
bool RaceHud::split_ready() const { return ready() && impl_->split[0].valid() && impl_->split[1].valid(); }
bool RaceHud::mph() const { return impl_->mph; }
void RaceHud::set_mph(bool on) {
    if (impl_->mph == on) return;
    impl_->mph = on;
    impl_->speed_faces = impl_->speed_faces_by[on ? 1 : 0]; // the speedometer's faces are by the unit
}

std::string RaceHud::word(const std::string& key) const {
    if (impl_->words) {
        if (const std::string* s = impl_->words->find("RaceDisplay", key)) return *s;
        for (const std::string& page : impl_->words->pages())
            if (const std::string* s = impl_->words->find(page, key)) return *s;
    }
    return key;
}

// A license test's three target times, each with its trophy (mark_1st .. 3rd): RaceLicenseDisplay's
// RaceTimeDisplays (members 0x3F30 + 0x70 k, set up by vf9 0x3BD150, placed by vf34 0x3BD808): the time
// ending at x 608, tied to the screen's right side (anchors 13, 0), baselines 110, 138, 166; the trophy
// at its own size, its right bottom corner 15 units left of the time and 8 below the baseline (+0x44 / +0x45:
// -15, 8). They stay over the results page (the original's pass page shows them over the live scene).
void RaceHud::Impl::draw_targets(const HudState& s) {
    const float o = s.opacity;
    const FontSpec times = font("hn_20R");
    static const char* const kMarks[3] = {"mark_1st", "mark_2nd", "mark_3rd"};
    for (int k = 0; k < 3; ++k) {
        if (s.targets[k] <= 0) continue;
        const DisplayPlace at{0, 608, 110 + 28 * k, 0, 0, 13, 0};
        const float left = draw_text(times, race::place_x(at, true), float(at.y), kEndsAtPen | kPlain, kTextGray, o, race::format_lap_time(s.targets[k]));
        const Picture& mark = picture(kMarks[k]);
        draw_picture(mark, {left - 15 - mark.w, float(at.y) + 8 - mark.h, mark.w, mark.h}, kNeutral, o);
    }
}

void RaceHud::draw_license_targets(Ui&, const HudState& s) {
    if (!ready() || s.opacity <= 0) return;
    impl_->cur = &impl_->layout;
    impl_->draw_targets(s);
}

// Position, lap count and the three times.
void RaceHud::Impl::draw_top(const HudState& s) {
    const float o = s.opacity;
    if (const DisplayPlace* p = cur->find(element::kPositionWord); p && s.show_position && !s.license) draw_at("JP/position", *p, kNeutral, o);
    if (const DisplayPlace* p = cur->find(element::kPosition); p && s.show_position && !s.license) {
        const DisplayRect at = draw_at("position_base", *p, kNeutral, o);
        const int digit = std::clamp(s.place, 0, 9);
        draw_text(font("FC_26"), at.x + at.w / 2 - 1 + (digit == 1 ? 4.0f : 0.0f), at.y + at.h - 19, kCentered | kMiddleOfLine, kTextGray, o,
                  std::string(1, char('0' + digit)));
    }
    // A license test that counts cones (RaceLicenseDisplay: set up 0x3BD974 .. 0x3BD9D8, shown by vf2 0x3BCE70 while the test's
    // cone count 0x35DF00 is over 0, on the display's fader): in place of the lap count, the cones knocked down of the test's
    // (a RaceRichCountDisplay at the lap count's place, 135, 74, 100 wide, the same anchors), and in place of the word "Lap"
    // the picture `pylon` drawn 30 x 35 at (135, 20) (✔ the original's coffee break on a console: "3/100" under a cone).
    const bool cone_count = s.license && s.cones_total > 0;
    if (const DisplayPlace* p = cur->find(element::kLapWord); p && cone_count) {
        DisplayPlace q = *p;
        q.y = 20, q.w = 30, q.h = 35;
        draw_at("pylon", q, kNeutral, o);
    }
    if (const DisplayPlace* p = cur->find(element::kLapWord); p && s.show_lap && !s.no_lap && !cone_count) draw_at("JP/lap", *p, kNeutral, o);
    if (const DisplayPlace* p = cur->find(element::kLapCount); p && ((s.show_lap && !s.no_lap) || cone_count)) {
        char buf[32];
        if (cone_count) std::snprintf(buf, sizeof buf, "%d/%d", std::clamp(s.cones, 0, 999), s.cones_total);
        else if (s.laps > 0) std::snprintf(buf, sizeof buf, "%d/%d", std::clamp(s.lap, 0, 999), s.laps);
        else std::snprintf(buf, sizeof buf, "%d", std::clamp(s.lap, 0, 999));
        // By its width from the anchor, squeezed into the element's width; the baseline at y.
        const FontSpec f = font("FC_26", 80);
        float width = text_width(f, buf), squeeze = 1;
        if (p->w > 0 && width > float(p->w)) squeeze = float(p->w) / width, width = float(p->w);
        DisplayPlace q = *p;
        q.w = q.h = 0; // (its own width, not the element's)
        const DisplayRect at = race::place_rect(q, width, 0, true);
        draw_text(f, at.x, float(p->y), 0, kTextGray, o, buf, squeeze);
    }
    const FontSpec times = font("hn_20R");
    if (const DisplayPlace* p = cur->find(element::kLapTime); p && s.show_time) {
        // (a half's ends at its place; on a picture wider than the halves' own 4:3 it keeps its side of the screen)
        DisplayPlace q = *p;
        if (s.split == 1) q.anchor_x |= 12;
        const float left = draw_text(times, race::place_x(q, true), float(p->y), ((q.anchor_x & 3) == 1 ? kEndsAtPen : kCentered) | kPlain, kTextGray, o, race::format_lap_time(s.lap_ms));
        // The stopwatch ends 8 units left of the text and 7 below its baseline.
        const Picture& watch = picture("GT4_meter_texture_laptime");
        draw_picture(watch, {left - 8 - watch.w, float(p->y) + 7 - watch.h, watch.w, watch.h}, kNeutral, o);
    }
    const bool with_total = cur == &total; // (0x3A2480: "Total Time" over the race's time, "Best Lap" over the best lap)
    if (s.show_time && !s.split) {
        // Subtle dark obsidian backdrop under Best Lap / Last Lap / Total Time so light-gray
        // digits and placeholders (-'--.---) stay crisp against bright skies in VR and flat views.
        const DisplayPlace* bw = cur->find(element::kBestWord);
        const DisplayPlace* bt = cur->find(element::kBestTime);
        const DisplayPlace* tt = cur->find(element::kTotalTime);
        const DisplayPlace* lw = s.license ? nullptr : cur->find(element::kLastWord);
        const DisplayPlace* lt = s.license ? nullptr : cur->find(element::kLastTime);
        const DisplayPlace* ref = bt ? bt : tt ? tt : lt;
        if (ref) {
            const float cx = race::place_x(*ref, true);
            const float box_w = 114.0f;
            const float bx = cx - box_w * 0.5f;
            float top_y = float(ref->y) - 20.0f;
            float bot_y = float(ref->y) + 7.0f;
            if (bw) top_y = std::min(top_y, float(bw->y) - 4.0f);
            if (bt) top_y = std::min(top_y, float(bt->y) - 20.0f), bot_y = std::max(bot_y, float(bt->y) + 7.0f);
            if (tt) top_y = std::min(top_y, float(tt->y) - 20.0f), bot_y = std::max(bot_y, float(tt->y) + 7.0f);
            if (lw) top_y = std::min(top_y, float(lw->y) - 4.0f);
            if (lt) bot_y = std::max(bot_y, float(lt->y) + 7.0f);
            const float bh = bot_y - top_y;
            if (bh > 4.0f) {
                fill({bx, top_y, box_w, bh}, 12, 14, 18, o * 0.54f);
                fill({bx, top_y, box_w, 1.0f}, 255, 255, 255, o * 0.10f);
                fill({bx, top_y + bh - 1.0f, box_w, 1.0f}, 255, 255, 255, o * 0.08f);
            }
        }
    }
    if (const DisplayPlace* p = cur->find(element::kBestWord); p && s.show_time) draw_at(s.bspec || with_total ? "JP/total_time" : "JP/best_time", *p, kNeutral, o);
    if (const DisplayPlace* p = cur->find(element::kTotalTime); p && s.show_time)
        draw_text(times, race::place_x(*p, true), float(p->y), kCentered | kPlain, kTextGray, o, race::format_total_time(s.total_ms));
    if (const DisplayPlace* p = cur->find(element::kBestTime); p && s.show_time)
        draw_text(times, race::place_x(*p, true), float(p->y), kCentered | kPlain, kTextGray, o, race::format_lap_time(s.best_ms));
    if (s.license && s.show_time) {
        draw_targets(s);
    } else {
        if (const DisplayPlace* p = cur->find(element::kLastWord); p && s.show_time) draw_at(with_total ? "JP/best_time" : "JP/last_time", *p, kNeutral, o);
        if (const DisplayPlace* p = cur->find(element::kLastTime); p && s.show_time)
            draw_text(times, race::place_x(*p, true), float(p->y), kCentered | kPlain, kTextGray, o, race::format_lap_time(s.last_ms));
    }
    if (s.time_trial_hud && s.show_time && !s.replay && !s.split) draw_time_trial(s);
    {
        const EdgeScope middle(0); // (the lines in the middle stay there)
        draw_words(s);
    }
    // The refuel bar (RaceRefuelMeter::vf6 0x3A59D8): a 256 x 26 plate at (320, 58), both ways centered, the bar from x + 15 by the
    // share of 155 in the meters' blue, the scale 157 x 12 over it at (x + 14, y + 7), "fuel/tank" ending at x + 241.
    if (s.refuel && s.refuel_tank > 0) {
        const DisplayRect at{320 - 128, 58 - 13, 256, 26};
        draw_picture(picture("refuel_bg"), at, kNeutral, o);
        const float share = std::clamp(s.refuel_fuel / s.refuel_tank, 0.0f, 1.0f);
        if (share > 0) draw_picture(picture("refuel_bar"), {at.x + 15, at.y, 155 * share, 26}, kRefuelTint, o, 1, true);
        draw_picture(picture("refuel_scale"), {at.x + 14, at.y + 7, 157, 12}, kNeutral, o);
        char b[32];
        std::snprintf(b, sizeof b, "%d/%d", int(s.refuel_fuel + 0.5f), int(s.refuel_tank + 0.5f));
        draw_text(font("hn_20R"), at.x + 14 + 227, at.y + 18, kEndsAtPen, kRefuelTint, o, b);
    }
    // The status line (member 0x228C): over the driver's panel at (320, 348), over the chase views'
    // at (320, 430); `hn_20R`.
    std::optional<EdgeScope> bottom; // (the upper half's line stays by the middle)
    if (!(s.split == 1 && s.half == 0)) bottom.emplace(1);
    std::optional<TextFrameScope> shifted; // (a stacked half's: drawn with the panel, 0x39FFF8)
    if (s.split == 1 && text_frame) {
        race::DisplayFrame f = *text_frame;
        f.shift_y = 240;
        shifted.emplace(f);
    }
    if (!s.status.empty() && s.status_opacity > 0 && (s.show_alerts || s.status_red))
        draw_text(font("hn_20R"), s.split == 2 ? 203.0f - race::anchor_push(game_area::side()) : 320.0f, s.split == 1 ? 430.0f - 240 : s.split == 2 ? 380.0f : s.driver_view ? 348.0f : 430.0f, kCentered, s.status_red ? 0x800000C8u : kTextGray, o * s.status_opacity, s.status);
}

// The lap's line, the middle message and the A-spec points: on their own times, not under the display's fade (the single
// display's fader +0xBC that takes the rest out after the player's finish, 0x3A1568; ✔ the original's chase race: the panels
// gone 1.25 s after the line, FINISH, the lap's line and the points on). A two-player half's lap line and points fade with it.
void RaceHud::Impl::draw_words(const HudState& s) {
    const float o = s.split ? s.opacity : 1.0f;
    const FontSpec times = font("hn_20R");
    if (s.show_alerts) {
        if (const DisplayPlace* p = cur->find(element::kEventLine)) {
            draw_text(times, race::place_x(*p, true), float(p->y), kCentered, kTextGray, o * s.event_opacity, s.event);
            // A gap to another car (the event line's offset (32, 25); ❓ its red judged from the original's chase race).
            if (!s.event_gap.empty() && s.event_gap_opacity > 0)
                draw_text(times, race::place_x(*p, true) + 32, float(p->y) + 25, kCentered, s.event_gap_lead ? kMeterBlue : s.split ? 0x800000C8u : 0x800000E6u, o * s.event_gap_opacity, s.event_gap);
        }
    }
    // Critical race messages (3-2-1, START, FINISH) always show, even in Clean VR mode.
    if (const DisplayPlace* p = cur->find(element::kMessage))
        draw_text(font("FC_48", s.split ? 75 : 100), race::place_x(*p, true), float(p->y), kCentered, kTextGray, s.message_opacity, s.message);
    // The A-spec points (members 0x267C and 0x27CC): at their rows where the tables have them (Japan's), else 320, 264 and 304.
    if (s.show_alerts && s.points_opacity > 0) {
        const DisplayPlace* title = cur->find(element::kPointsTitle);
        const DisplayPlace* line = cur->find(element::kPointsLine);
        draw_text(font("hb_24", 100, 1), title ? race::place_x(*title, true) : 320, title ? float(title->y) : 264, kCentered, kTextGray, o * s.points_opacity, s.points_title);
        draw_text(font("hb_24", 130, 1), line ? race::place_x(*line, true) : 320, line ? float(line->y) : 304, kCentered, 0x800086E6u, o * s.points_opacity, s.points_line);
    }
}

// The course map with the cars on it; it neither turns nor scrolls.
void RaceHud::Impl::draw_map(const HudState& s) {
    const DisplayPlace* p = cur->find(element::kMap);
    if (!p || !map_texture || !s.show_map) return;
    const float k = s.split ? 0.75f : 1.0f; // (0x39B714: the two-player halves')
    const DisplayRect at = race::place_rect(*p, float(map.image.width) * k, float(map.image.height) * k, true);
    auto marker = [&](const Picture& pic, const HudState::Dot& d, u32 tint, float opacity) {
        float mx, my;
        map.map(d.x, d.z, mx, my);
        draw_picture(pic, {at.x + mx * k - pic.w * k / 2, at.y + my * k - pic.h * k / 2, pic.w * k, pic.h * k}, tint, opacity);
    };
    const Picture& target = picture("point_target");
    const Picture& rival = picture("point_rival");
    const bool lettered = s.letters.size() == s.cars.size() && !s.letters.empty(); // (the network races': carptr_0 .. carptr_5)
    auto letter = [&](size_t i) -> const Picture& { return picture("carptr_" + std::to_string(std::clamp(s.letters[i], 0, 5))); };
    if (!s.cars.empty() && !lettered) marker(target, s.cars[0], 0x80000000u, s.opacity); // the player's, black, under the map
    SDL_SetTextureColorMod(map_texture, 255, 255, 255);
    SDL_SetTextureAlphaMod(map_texture, u8(255 * std::clamp(s.opacity, 0.0f, 1.0f)));
    const SDL_FRect dst = to_ui(at);
    SDL_RenderTexture(r, map_texture, nullptr, &dst); // (the map at its place: the cars are placed on it)
    for (size_t i = 1; i < s.cars.size(); ++i) marker(lettered ? letter(i) : rival, s.cars[i], kNeutral, s.opacity);
    if (lettered) {
        marker(letter(0), s.cars[0], 0x805EA8F2u, s.opacity);
    } else if (!s.cars.empty()) {
        // The player's marker pulses twice a second: up in a tenth of a second, down in three.
        const float t = float(std::fmod(s.time, 0.5));
        const float b = t < 0.25f ? std::min(1.0f, t / 0.1f) : std::max(0.0f, 1.0f - (t - 0.25f) / 0.3f);
        marker(target, s.cars[0], kNeutral, s.opacity * (0.3f + 0.7f * b));
    }
}

void RaceHud::draw_map_on_screen(float x, float y, float k, std::span<const Mark> marks, float opacity) {
    Impl& m = *impl_;
    if (!m.map_texture || opacity <= 0) return;
    const float w = float(m.map.image.width), h = float(m.map.image.height);
    SDL_SetTextureColorMod(m.map_texture, 255, 255, 255);
    SDL_SetTextureAlphaMod(m.map_texture, u8(255 * std::clamp(opacity, 0.0f, 1.0f)));
    const SDL_FRect dst{x, y, w * k, h * k};
    SDL_RenderTexture(m.r, m.map_texture, nullptr, &dst); // (at its place: the cars are placed on it)
    for (const Mark& mk : marks) {
        const Impl::Picture& pic = m.picture(mk.rival ? "point_rival" : "point_target");
        if (!pic.texture) continue;
        float mx, my;
        m.map.map(mk.x, mk.z, mx, my);
        SDL_SetTextureColorMod(pic.texture, 255, 255, 255);
        SDL_SetTextureAlphaMod(pic.texture, u8(255 * std::clamp(opacity, 0.0f, 1.0f)));
        const SDL_FRect d{x + (mx - pic.w / 2) * k, y + (my - pic.h / 2) * k, pic.w * k, pic.h * k};
        shape::render_texture(m.r, pic.texture, nullptr, &d);
    }
}

void RaceHud::draw_monitor_tires(float x0, float y0, float opacity, const HudState& s) {
    if (!ready() || opacity <= 0) return;
    HudState t = s;
    t.opacity = opacity, t.tires_on = true;
    if (!s.tires_on) t.tire_rgb[0] = t.tire_rgb[1] = t.tire_rgb[2] = t.tire_rgb[3] = 0;
    impl_->draw_tires(t, {0, int(x0) + 12, int(y0) + 10, 40, 68, 0, 0});
    t.fuel_on = true;
    if (!s.fuel_on) t.opacity *= 0.25f, t.fuel = 0;
    impl_->draw_fuel(t, {0, int(x0) + 60, int(y0) + 44, 86, 11, 0, 0});
}

void RaceHud::draw_map_box(float cx, float cy, float size, std::span<const Letter> cars, size_t lit) {
    Impl& m = *impl_;
    if (!m.map_texture) return;
    const float w = float(m.map.image.width), h = float(m.map.image.height);
    if (!(w > 0) || !(h > 0)) return;
    const float k = size / std::max(w, h);
    const DisplayRect at{cx - w * k / 2, cy - h * k / 2, w * k, h * k};
    SDL_SetTextureColorMod(m.map_texture, 255, 255, 255);
    SDL_SetTextureAlphaMod(m.map_texture, 255);
    const SDL_FRect dst = to_ui(at);
    SDL_RenderTexture(m.r, m.map_texture, nullptr, &dst); // (at its place: the cars are placed on it)
    // The letters in the race's italic face (❓ the program places the movie's CARPOS_ letters).
    const auto f = m.font("hn_20R", 100, 1);
    for (size_t i = 0; i < cars.size(); ++i) {
        float mx, my;
        m.map.map(cars[i].x, cars[i].z, mx, my);
        m.draw_text(f, at.x + mx * k, at.y + my * k, kCentered | kMiddleOfLine, i == lit ? 0x800080FFu : 0x80FFFFFFu, 1, std::string(1, cars[i].letter));
    }
}

// The gear in its pale box (RaceShiftPositionDisplay::vf5 0x3A6DE0, vf11 0x3A6D60): in the meters' font, black, the meters'
// blue x 1.5 x the flash of a new gear (a ramp of 0.15 s); at half while the clutch is open ("R" reverse, "C" a stepless
// gearbox; the font's "K" draws N).
void RaceHud::Impl::draw_gear(const DisplayRect& box, const HudState& s) {
    draw_picture(picture("gear_base"), box, 0x80FFFFFFu, s.opacity);
    const char c = s.gear < 0 ? 'R' : s.gear == 0 ? 'K' : s.stepless ? 'C' : char('0' + std::clamp(s.gear, 1, 9));
    u32 color = 0x80000000u;
    for (int k = 0; k < 3; ++k) color |= u32(std::clamp(float(kMeterBlue >> (8 * k) & 0xFF) * 1.5f * s.gear_flash, 0.0f, 255.0f)) << (8 * k);
    draw_text(font("GT4meter", 100, 1), box.x + box.w / 2, box.y + box.h - 12, kCentered | kMiddleOfLine, color, s.opacity * (s.clutch_closed ? 1.0f : 0.5f), std::string(1, c));
}

// The suggested gear (RaceSuggestedGearDisplay, vf11 0x3A7048 and vf5 0x3A7108) in its box: the digit ("C" for a stepless
// gearbox) in red 0x800000F0, its opacity the fade's level (in over 0.2 s while a gear is suggested, out over 0.2 s, still
// the last gear, when none is), and while the driver brakes for the corner (D +0x41) also the blinker's.
void RaceHud::Impl::draw_suggested_gear(const DisplayRect& box, const HudState& s) {
    const int h = s.half & 1;
    const float dt = since(s.time, gear_time[h]);
    race::Blinker& blink = gear_blinkers[h];
    const bool shown = s.suggested_gear > 0;
    blink.set(s.suggested_blink || !shown ? -1 : 0, true);
    if (shown) gear_shown[h] = s.suggested_gear;
    gear_fade[h] = std::clamp(gear_fade[h] + (shown ? 5.0f : -5.0f) * dt, 0.0f, 1.0f);
    blink.step(dt);
    const float level = gear_fade[h] * (s.suggested_blink ? blink.level : 1.0f);
    if (level <= 0 || gear_shown[h] < 1 || gear_shown[h] > 9) return;
    draw_text(font("GT4meter", 100, 1), box.x + box.w / 2, box.y + box.h / 2, kCentered | kMiddleOfLine, 0x800000F0u, s.opacity * level,
              std::string(1, s.stepless ? 'C' : char('0' + gear_shown[h])));
}

// The chase view's meters at the bottom right: the speed on its plate, the gear, the rev bar.
void RaceHud::Impl::draw_chase_panel(const HudState& s) {
    const PanelForm form = panel_form(s);
    const int R = form.R, B = form.B;
    const u8 right = form.right();
    const float o = s.opacity;
    // (a stacked half's panel: the projection moved 240 up, 0x39F698; its places here already 240 higher)
    std::optional<TextFrameScope> shifted;
    if (s.split == 1 && text_frame) {
        race::DisplayFrame f = *text_frame;
        f.shift_y = 240;
        shifted.emplace(f);
    }
    std::optional<GroupScale> group(std::in_place, lower_shrink[1]);
    draw_at(mph ? "remote_speed_mph" : "remote_speed_kmph", {0, R - 26, B - 44, 82, 26, right, 0}, kNeutral, o);
    // The digits end where the widest number would.
    const FontSpec meter = font("GT4meter", 100, 1);
    const DisplayPlace speed{0, R - 59, B - 26, 0, 0, right, 1};
    draw_text(meter, race::place_x(speed, true), float(speed.y), kEndsAtPen, kMeterBlue, o, speed_text(s));
    draw_gear(race::place_rect({0, R - 114, B - 44, 24, 26, right, 0}, 24, 26, true), s);
    draw_suggested_gear(race::place_rect({0, R - 143, B - 45, 44, 32, right, 0}, 44, 32, true), s);
    // The rev bar: the unlit bar in black at half strength, the lit part over it, and a red line
    // over the part past the red line.
    const DisplayPlace bar{0, R - 26, B, 160, 10, right, 1};
    const Picture& pic = picture("rev_bar");
    const DisplayRect at = race::place_rect(bar, pic.w, pic.h, true);
    draw_picture(pic, at, 0x80000000u, o * 0.5f);
    draw_picture(pic, at, 0x80FFFFFFu, o, race::rev_bar_fraction(s.rpm, s.red_line));
    const float x0 = at.x + 0.70625f * at.w, x1 = at.x + at.w - 1, y0 = at.y - 3, y1 = at.y - 1, a = o * float(0x70) / 128.0f;
    triangles({vertex(x0, y0, 0x99, 0, 0, a), vertex(x1, y0, 0x99, 0, 0, a), vertex(x1, y1, 0x99, 0, 0, a), vertex(x0, y0, 0x99, 0, 0, a),
               vertex(x1, y1, 0x99, 0, 0, a), vertex(x0, y1, 0x99, 0, 0, a)});
    group.reset();
    if (s.show_telemetry) draw_small_parts(s, false);
    else draw_shift_lamp(s, false);
}

// The panels' smaller parts at the places the panels give them (docs/formats/race_display.md
// "Driver's views", "Chase views"): the warning signs, the shift lamp, the sideways G meter, and in
// the driver's views the odometer, in the chase views the pedals, the tire wear and the fuel.
// ❓ How each part's value moves its picture is judged (their drawing routines are not read) but for the G meter's
// and the shift lamp's (below): a sign unlit at a third (the aids' work is not given by the simulation), the bars
// filled by their share.
// The tire diagram (RaceTireWearDisplay 0x3A5FD8): the car's picture and over it each wheel as a 6 x 11 box at its
// place in the 40 x 68 picture (table 0x6A1520: (4, 8), (30, 8), (4, 50), (30, 50)), in the color of its wear level.
void RaceHud::Impl::draw_tires(const HudState& s, const DisplayPlace& place) {
    if (!s.tires_on) return;
    const float o = s.opacity;
    const Picture& car = picture("tire_wear");
    const DisplayRect at = race::place_rect(place, car.w, car.h, true);
    if (at.w <= 0 || at.h <= 0) return;
    draw_picture(car, at, 0x80877B80u, o, 1, true); // (RaceTireWearDisplay's +0x1C)
    static const int kAt[4][2] = {{4, 8}, {30, 8}, {4, 50}, {30, 50}};
    const float sx = at.w / 40, sy = at.h / 68;
    for (int w = 0; w < 4; ++w) {
        const u32 c = s.tire_rgb[w];
        fill({at.x + kAt[w][0] * sx, at.y + kAt[w][1] * sy, 6 * sx, 11 * sy}, u8(c), u8(c >> 8), u8(c >> 16), o);
    }
}

void RaceHud::Impl::draw_small_parts(const HudState& s, bool driver) {
    const float o = s.opacity;
    const PanelForm form = driver ? PanelForm{0, 640, 320, 452, false} : panel_form(s);
    const int C = form.C, B = form.B, L = form.L;
    const u8 left = form.side ? 0 : 4, left_middle = form.side ? 2 : 6;
    // (side by side the left group stands 26 further left: L + 0, 32, 80 and 92 ..)
    const int at_pedals = form.side ? 0 : 26, at_tires = form.side ? 32 : 58, at_fuel = form.side ? 80 : 107, at_signs = form.side ? 92 : 119;
    // The signs (RaceIndicator::vf5 0x3A6C28): a picture under a color scaled by its level (a state's half; 3 blinking: 0.1 s on,
    // then out over 0.07 s, every 0.2 s), the greater of this frame's and the last's; black when out.
    {
        static const char* kNames[3] = {"sign_asm", "sign_brake", "sign_oil"};
        static constexpr u32 kTints[3] = {0x80E3B896u, 0x800000C8u, 0x800000C8u};
        const DisplayPlace places[3] = {driver ? DisplayPlace{0, C - 199, B, 24, 24, 1, 2} : DisplayPlace{0, L + at_signs, B, 24, 24, left_middle, 1},
                                        driver ? DisplayPlace{0, C - 166, B, 24, 24, 1, 2} : DisplayPlace{0, L + at_signs + 28, B, 24, 24, left_middle, 1},
                                        driver ? DisplayPlace{0, C + 166, B, 24, 24, 0, 2} : DisplayPlace{0, L + at_signs + 56, B, 24, 24, left_middle, 1}};
        for (size_t k = 0; k < 3; ++k) {
            const float t = float(std::fmod(s.time, 0.2));
            const float now = s.signs[k] == 3 ? (t < 0.1f ? 1.0f : std::max(0.0f, 1 - (t - 0.1f) / 0.07f)) : float(s.signs[k]) * 0.5f;
            const float level = std::max(now, std::exchange(sign_levels[s.half & 1][k], now));
            u32 tint = 0x80000000u;
            for (int c = 0; c < 3; ++c) tint |= u32(float(kTints[k] >> (8 * c) & 0xFF) * level) << (8 * c);
            const Picture& p = picture(kNames[k]);
            const GroupScale group(driver ? Shrink{} : lower_shrink[0]);
            draw_picture(p, race::place_rect(places[k], p.w, p.h, true), tint, o, 1, true);
        }
    }
    if (!driver) draw_shift_lamp(s, false);
    // The sideways G meter: its base, and its point moved along it (none side by side).
    if (!form.side) {
        const DisplayRect base = draw_at("g_meter_base", {0, C, B, 214, 24, 2, u8(driver ? 2 : 1)}, kNeutral, o);
        const Picture& pt = picture("g_meter_point");
        if (pt.texture && base.w > 0) {
            // (RaceSideGravityMeter::vf5 0x3AB240: the value within +-2 (+0x20) as a share of 2, the point's middle that share
            // of 0.9439 (+0x24) of the half width right of the middle, 8 below the top.)
            const float k = std::clamp(s.lateral_g, -2.0f, 2.0f) / 2.0f;
            const float cx = base.x + base.w / 2 + k * (base.w / 2 * 0.9439f), cy = base.y + base.h * (8.0f / 24.0f);
            draw_picture(pt, {cx - pt.w / 2, cy - pt.h / 2, pt.w, pt.h}, kNeutral, o);
        }
    }
    if (driver) return; // (the driver's views' shift lamp and odometer go under the dials: draw_driver_panel)
    const GroupScale group(lower_shrink[0]);
    // The pedals (RaceABMonitor: vf4 0x3A54F8, vf5): the picture, the brake's bar 4 x 56 at (x + 1, y + 4) red and the
    // throttle's at x + w - 5 in the meters' blue, from the bottom (RaceSimpleBarMeter).
    {
        const Picture& p = picture("pedals");
        const DisplayRect at = race::place_rect({0, L + at_pedals, B, 22, 66, left, 1}, p.w > 0 ? p.w : 22, p.h > 0 ? p.h : 66, true);
        draw_picture(p, at, kNeutral, o);
        auto bar = [&](float x, float v, u32 color) {
            const Rgba8 c = text_color(color, 1);
            const float h = 56 * std::clamp(v, 0.0f, 1.0f), y1 = at.y + 4 + 56;
            if (h <= 0) return;
            triangles({vertex(x, y1 - h, c.r, c.g, c.b, o), vertex(x + 4, y1 - h, c.r, c.g, c.b, o), vertex(x + 4, y1, c.r, c.g, c.b, o),
                       vertex(x, y1 - h, c.r, c.g, c.b, o), vertex(x + 4, y1, c.r, c.g, c.b, o), vertex(x, y1, c.r, c.g, c.b, o)});
        };
        bar(at.x + 1, s.brake, 0x800000F0u);
        bar(at.x + at.w - 5, s.throttle, kMeterBlue);
    }
    draw_tires(s, {0, L + at_tires, B, 40, 68, left, 1});
    // The fuel gauge: the empty bar, the full one over it by what is left.
    draw_fuel(s, {0, L + at_fuel, B - 30, 86, 11, left, 1});
    if (s.nitrous) draw_level({0, L + at_fuel, B - 42, 86, 11, left, 1}, *s.nitrous, 0x800000F0u, s.opacity);
}

// The shift lamp (RaceShiftTimingLampDisplay, vf11 0x3A72F0 and vf5 0x3A7360): blinking while the lamp's state is set,
// else going out; its picture under red 0xFF x 1.5 x the blinker's level, black when out.
void RaceHud::Impl::draw_shift_lamp(const HudState& s, bool driver) {
    const float o = s.opacity;
    const PanelForm form = driver ? PanelForm{0, 640, 320, 452, false} : panel_form(s);
    const int C = form.C, B = form.B;
    const int h = s.half & 1;
    race::Blinker& blink = lamp_blinkers[h];
    blink.step(since(s.time, lamp_time[h]));
    blink.set(s.shift_lamp ? -1 : 0, false);
    const u32 tint = 0x80000000u | u32(std::clamp(255.0f * 1.5f * blink.level, 0.0f, 255.0f));
    if (driver) draw_at("timing_lamp", {0, C + 103, B - 62, 8, 8, 2, 2}, tint, o);
    else {
        const GroupScale group(lower_shrink[1]);
        draw_at("timing_lamp", {0, form.R - 142, B - 28, 8, 8, form.right(), 0}, tint, o);
    }
}

// The driver's views' odometer, six digits: the car's (race::odometer_figure); without one, the miles or kilometers of this race.
void RaceHud::Impl::draw_odometer(const HudState& s) {
    const int C = 320, B = 452;
    char buf[16];
    const int whole = s.odometer_m ? race::odometer_figure(*s.odometer_m, mph) : int(s.trip_m / (mph ? 1609.344f : 1000.0f));
    std::snprintf(buf, sizeof buf, "%06d", std::clamp(whole, 0, 999999));
    draw_text(font("GT4meter", 60, 1), float(C - 103), float(B - 45), kCentered, kMeterBlue, s.opacity, buf);
}

// A round meter: the red zone behind the face (from `red_from` in the value's units; past the
// range: none), the face, the needle with the trail of its move since the last frame.
void RaceHud::Impl::draw_dial(const DisplayRect& at, const std::string& face, const DialShape& shape, float value, float min, float max, float a0,
                              float a1, float red_from, float& last_angle, float opacity) {
    const float cx = at.x + at.w / 2 + shape.ox, cy = at.y + at.h / 2 + shape.oy, radius = shape.radius;
    auto dir = [](float degrees) { return SDL_FPoint{std::cos(degrees * kPi / 180), std::sin(degrees * kPi / 180)}; };
    if (red_from < max) {
        const float from = race::needle_angle(std::max(red_from, min), min, max, a0, a1), to = a1 + 90;
        const float r0 = 0.6833f * radius, r1 = r0 + 0.3109f * radius;
        const int steps = std::max(2, int((to - from) / 10.0f + 0.5f));
        std::vector<SDL_Vertex> v;
        for (int k = 0; k < steps; ++k) {
            const SDL_FPoint d0 = dir(from + (to - from) * float(k) / float(steps)), d1 = dir(from + (to - from) * float(k + 1) / float(steps));
            const float a = opacity * 2.0f / 3.0f;
            const SDL_Vertex q[4] = {vertex(cx + d0.x * r0, cy + d0.y * r0, 0x99, 0, 0, a), vertex(cx + d0.x * r1, cy + d0.y * r1, 0x99, 0, 0, a),
                                     vertex(cx + d1.x * r1, cy + d1.y * r1, 0x99, 0, 0, a), vertex(cx + d1.x * r0, cy + d1.y * r0, 0x99, 0, 0, a)};
            v.insert(v.end(), {q[0], q[1], q[2], q[0], q[2], q[3]});
        }
        triangles(v);
    }
    draw_picture(picture(face), at, 0x80999999u, opacity); // (the face is drawn a fifth brighter than its picture)
    // The needle: a strip from behind the pivot to near the rim, bright along its middle, drawn
    // several times from last frame's angle to this one's.
    const float angle = race::needle_angle(value, min, max, a0, a1);
    if (!needle_set) last_angle = angle;
    const int copies = 5;
    std::vector<SDL_Vertex> v;
    for (int k = 0; k < copies; ++k) {
        const float a = last_angle + (angle - last_angle) * float(k + 1) / float(copies);
        const SDL_FPoint d = dir(a), n{-d.y, d.x};
        const float n0 = shape.tail * radius, n1 = shape.tip * radius, w0 = shape.base_width * radius, w1 = shape.tip_width * radius;
        const float alpha = opacity * 0.3f; // (five copies: together about five sixths)
        const SDL_Vertex base_l = vertex(cx + d.x * n0 + n.x * w0, cy + d.y * n0 + n.y * w0, 0x40, 0, 0, alpha), base_m = vertex(cx + d.x * n0, cy + d.y * n0, 0xC8, 0, 0, alpha),
                         base_r = vertex(cx + d.x * n0 - n.x * w0, cy + d.y * n0 - n.y * w0, 0x40, 0, 0, alpha);
        const SDL_Vertex tip_l = vertex(cx + d.x * n1 + n.x * w1, cy + d.y * n1 + n.y * w1, 0x40, 0, 0, alpha), tip_m = vertex(cx + d.x * n1, cy + d.y * n1, 0xC8, 0, 0, alpha),
                         tip_r = vertex(cx + d.x * n1 - n.x * w1, cy + d.y * n1 - n.y * w1, 0x40, 0, 0, alpha);
        v.insert(v.end(), {base_l, base_m, tip_m, base_l, tip_m, tip_l, base_m, base_r, tip_r, base_m, tip_r, tip_m});
    }
    triangles(v);
    last_angle = angle;
}

// The driver's views' panel at the bottom middle: the speedometer and the rev counter either
// side of the gear, the speed in digits under it.
void RaceHud::Impl::draw_driver_panel(const HudState& s) {
    const int C = 320, B = 452;
    const float o = s.opacity;
    draw_at("panel_base", {0, C, B, 336, 102, 2, 1}, kNeutral, o);
    // Under the dials, so the speedometer's needle passes over the odometer.
    if (s.show_telemetry) draw_odometer(s);
    draw_shift_lamp(s, true);
    const float unit = mph ? 2.2369363f : 3.6f;
    // The speedometer's face: by the car's top speed, in steps of 80 km/h or 50 mph, two to four.
    const int steps = std::clamp(int(s.top_speed * 1.1f / 22.2222f) + 1, 2, 4);
    if (const race::DialFace* f = race::pick_face(speed_faces, float(steps) * (mph ? 50.0f : 80.0f)))
        draw_dial(race::place_rect({0, C - 168, B - 100, 130, 100, 0, 0}, 130, 100, true), f->picture, {.ox = 1}, std::fabs(s.speed) * unit, f->min, f->max, 56,
                  276, 1e30f, needle_from[0], o);
    if (const race::DialFace* f = race::pick_face(rev_faces, race::rev_dial_maximum(s.rev_limit)))
        draw_dial(race::place_rect({0, C + 168, B - 100, 130, 100, 1, 0}, 130, 100, true), f->picture, {.ox = -1}, s.rpm, f->min, f->max, 84, 304, s.red_line,
                  needle_from[1], o);
    // The boost gauge (RaceBoostmeter, the panel's flag +0x1A: a car with a turbocharger), right of the rev counter, 8 further
    // right while the nitrous arc is shown there (the flag +0x1C); 0 .. 2.4 of the intake's pressure over 216 degrees from
    // straight down, the pivot in the middle.
    if (s.turbo && s.show_telemetry) {
        const DialShape boost{.ox = 0, .oy = 0, .radius = 27, .tail = -0.5f, .tip = 0.85f, .base_width = 0.044f, .tip_width = 0.02752f};
        draw_dial(race::place_rect(race::boost_gauge_place(s.nitrous.has_value()), 54, 54, true), "boost", boost, s.boost, 0, 2.4f, 0, 216, 1e30f,
                  needle_from[2], o);
    }
    needle_set = true;
    draw_gear(race::place_rect({0, C, B - 64, 24, 26, 2, 1}, 24, 26, true), s);
    draw_suggested_gear(race::place_rect({0, C, B - 111, 44, 34, 2, 2}, 44, 34, true), s);
    const FontSpec meter = font("GT4meter", 100, 1);
    const float width = text_width(meter, "000");
    draw_text(meter, float(C - 2) + width / 2, float(B - 41), kEndsAtPen, kMeterBlue, o, speed_text(s));
    draw_at(mph ? "mph" : "kmph", {0, C, B - 24, 28, 9, 2, 1}, kNeutral, o);
    if (s.show_telemetry) {
        draw_small_parts(s, true);
        draw_bars(s, float(C - 168), float(B - 100));
    }
}

// Compact VR/minimal meter: digital speed, gear, suggested gear, slim RPM bar and shift lamp.
// Anchored at the bottom-right edge so it never overlaps a 3D F1/GT steering wheel in stereo VR.
void RaceHud::Impl::draw_compact_meter(const HudState& s) {
    const float o = s.opacity;
    if (o <= 0) return;
    const float w = 176.0f, h = 48.0f;
    const float right_edge = race::place_x({0, 616, 0, 0, 0, 13, 0}, true);
    const float x = right_edge - w, y = 460.0f - h;
    // Single dark translucent surface + 1px hairline border.
    fill({x, y, w, h}, 12, 14, 18, o * 0.78f);
    fill({x, y, w, 1}, 255, 255, 255, o * 0.14f);
    fill({x, y + h - 1, w, 1}, 255, 255, 255, o * 0.10f);
    fill({x, y, 1, h}, 255, 255, 255, o * 0.12f);
    fill({x + w - 1, y, 1, h}, 255, 255, 255, o * 0.12f);

    // Slim RPM bar across top edge with redline zone.
    const float bx = x + 8.0f, by = y + 6.0f, bw = w - 16.0f, bh = 5.0f;
    fill({bx, by, bw, bh}, 255, 255, 255, o * 0.12f);
    const float red_frac = s.rev_limit > 100.0f ? std::clamp(s.red_line / s.rev_limit, 0.55f, 0.95f) : 0.82f;
    const float rpm_frac = s.rev_limit > 100.0f ? std::clamp(s.rpm / s.rev_limit, 0.0f, 1.0f) : race::rev_bar_fraction(s.rpm, s.red_line);
    // Subtle redline zone indicator on track.
    fill({bx + bw * red_frac, by, bw * (1.0f - red_frac), bh}, 210, 50, 50, o * 0.35f);
    if (rpm_frac > 0.005f) {
        const bool in_red = rpm_frac >= red_frac;
        const bool near_red = rpm_frac >= red_frac * 0.90f;
        const u8 r = in_red ? 242 : near_red ? 245 : 150;
        const u8 g = in_red ? 72 : near_red ? 185 : 204;
        const u8 b = in_red ? 72 : near_red ? 66 : 240;
        fill({bx, by, bw * rpm_frac, bh}, r, g, b, o * 0.95f);
    }

    // Shift lamp indicator (blinking dot at top-right of bar).
    const int half = s.half & 1;
    race::Blinker& blink = lamp_blinkers[half];
    blink.step(since(s.time, lamp_time[half]));
    blink.set(s.shift_lamp ? -1 : 0, false);
    if (blink.level > 0.02f) {
        const float lv = std::clamp(blink.level * 1.5f, 0.0f, 1.0f);
        fill({x + w - 16.0f, y + 16.0f, 6.0f, 6.0f}, 248, 64, 64, o * lv);
    }

    // Gear digit on left, suggested gear beside it when active.
    draw_gear({x + 12.0f, y + 16.0f, 24.0f, 26.0f}, s);
    draw_suggested_gear({x + 38.0f, y + 14.0f, 30.0f, 28.0f}, s);

    // Digital speed + unit on right.
    const FontSpec meter = font("GT4meter", 100, 1);
    draw_text(meter, x + w - 38.0f, y + 39.0f, kEndsAtPen, kMeterBlue, o, speed_text(s));
    draw_text(font("hm_16", 68, 1), x + w - 34.0f, y + 38.0f, 0, 0x809AA0AAu, o, mph ? "mph" : "km/h");
}

// Time Trial VR telemetry: continuous Live Delta badge + S1/S2/S3 sectors & Optimal Lap.
void RaceHud::Impl::draw_time_trial(const HudState& s) {
    const float o = s.opacity;
    if (o <= 0) return;

    auto draw_border = [&](const DisplayRect& r, float alpha) {
        fill({r.x, r.y, r.w, 1}, 255, 255, 255, alpha);
        fill({r.x, r.y + r.h - 1, r.w, 1}, 255, 255, 255, alpha * 0.8f);
        fill({r.x, r.y, 1, r.h}, 255, 255, 255, alpha * 0.9f);
        fill({r.x + r.w - 1, r.y, 1, r.h}, 255, 255, 255, alpha * 0.9f);
    };

    // 1) Continuous Live Delta badge (top-center, clear of mirror when mirror is enabled).
    if (s.has_live_delta) {
        const float y0 = s.show_mirror ? 86.0f : 22.0f;
        const float bw = 136.0f, bh = 30.0f, bx = 320.0f - bw * 0.5f;
        fill({bx, y0, bw, bh}, 12, 14, 18, o * 0.80f);
        draw_border({bx, y0, bw, bh}, o * 0.14f);

        const double sec = std::clamp(double(s.live_delta_ms) / 1000.0, -99.999, 99.999);
        char buf[24];
        std::snprintf(buf, sizeof buf, "%+.3f", sec);
        const bool ahead = s.live_delta_ms <= 0;
        const u32 col = ahead ? 0x8091E350u : 0x805C5FF2u; // emerald green / coral red (GS BGR)
        draw_text(font("hn_20R", 92), 320.0f, y0 + 18.0f, kCentered | kPlain, col, o, buf);

        // Center-anchored delta bar (-2.0s .. +2.0s).
        const float tx = bx + 12.0f, tw = bw - 24.0f, ty = y0 + bh - 6.0f, th = 3.0f;
        fill({tx, ty, tw, th}, 255, 255, 255, o * 0.12f);
        const float half_w = tw * 0.5f;
        const float frac = std::clamp(float(std::fabs(double(s.live_delta_ms))) / 2000.0f, 0.0f, 1.0f);
        const float fill_w = half_w * frac;
        if (fill_w > 0.5f) {
            if (ahead) fill({320.0f - fill_w, ty, fill_w, th}, 80, 227, 145, o * 0.95f);
            else fill({320.0f, ty, fill_w, th}, 242, 95, 92, o * 0.95f);
        }
        fill({319.5f, ty - 1.0f, 1.0f, th + 2.0f}, 255, 255, 255, o * 0.55f);
    }

    // 2) Sectors (S1/S2/S3) + Optimal Lap on top-right below Best/Last lap.
    if (!s.sectors.empty()) {
        const size_t count = std::min<size_t>(s.sectors.size(), 3);
        const bool has_opt = s.optimal_ms > 0;
        const float sw = 114.0f;
        const float row_h = 15.0f;
        const float sh = float(count) * row_h + (has_opt ? 22.0f : 8.0f);
        const float right_edge = race::place_x({0, 616, 0, 0, 0, 13, 0}, true);
        const float sx = right_edge - sw, sy = 104.0f;
        fill({sx, sy, sw, sh}, 12, 14, 18, o * 0.76f);
        draw_border({sx, sy, sw, sh}, o * 0.12f);

        auto format_sector = [](s64 ms) -> std::string {
            if (ms < 0) return "-";
            const s64 total = std::max<s64>(0, ms);
            const int mins = int(total / 60000);
            const int secs = int((total / 1000) % 60);
            const int rem = int(total % 1000);
            char b[24];
            if (mins > 0) std::snprintf(b, sizeof b, "%d'%02d.%03d", mins, secs, rem);
            else std::snprintf(b, sizeof b, "%d.%03d", secs, rem);
            return b;
        };

        const FontSpec f_lbl = font("hm_16", 72, 1);
        const FontSpec f_val = font("hn_20R", 72);
        for (size_t k = 0; k < count; ++k) {
            const auto& sec = s.sectors[k];
            const float ry = sy + 4.0f + float(k) * row_h;
            u8 dr = 115, dg = 120, db = 132;
            u32 val_col = 0x80C8C8C8u;
            if (sec.state == 1) dr = 192, dg = 116, db = 255, val_col = 0x80FF74C0u;      // purple: session best
            else if (sec.state == 2) dr = 80, dg = 227, db = 145, val_col = 0x8091E350u; // green: faster than ref
            else if (sec.state == 3) dr = 242, dg = 184, db = 75, val_col = 0x804BB8F2u; // amber: slower
            fill({sx + 8.0f, ry + 5.0f, 5.0f, 5.0f}, dr, dg, db, o * (sec.current_ms >= 0 ? 0.95f : 0.45f));
            char lbl[8];
            std::snprintf(lbl, sizeof lbl, "S%zu", k + 1);
            draw_text(f_lbl, sx + 18.0f, ry + 11.0f, 0, 0x809AA0AAu, o, lbl);
            draw_text(f_val, sx + sw - 8.0f, ry + 11.0f, kEndsAtPen | kPlain, sec.current_ms >= 0 ? val_col : 0x807A808Au, o, format_sector(sec.current_ms));
        }

        if (has_opt) {
            const float div_y = sy + 4.0f + float(count) * row_h + 2.0f;
            fill({sx + 8.0f, div_y, sw - 16.0f, 1.0f}, 255, 255, 255, o * 0.12f);
            const float oy = div_y + 13.0f;
            draw_text(f_lbl, sx + 8.0f, oy, 0, 0x809AA0AAu, o, "OPT");
            draw_text(f_val, sx + sw - 8.0f, oy, kEndsAtPen | kPlain, 0x80F0E6C8u, o, race::format_lap_time(s.optimal_ms));
        }
    }
}

// The driver's panel's bars (0x3A8968, from the speedometer's corner x, y): the brake (red, 0x800000F0) at
// x + 121 and the throttle (light blue, 0x80E3B896) at x + 195, `pedal_bar` 20 x 58 filled from y + 79.5 up by the
// pedal, the throttle's picture mirrored (its quad's u runs from the picture's width to 0, 0x3A8C04); the fuel gauge `fuel_a0` 38 x 64 at x - 22, y + 19 and over it `fuel_a1` lit from the bottom in ten steps
// of the fuel left (its top 60 - 5.2 n, 4 higher from the sixth), red under three steps, else light blue.
void RaceHud::Impl::draw_bars(const HudState& s, float x, float y) {
    const float o = s.opacity;
    auto lit = [&](const Picture& p, float x0, float top, float bottom, float w, u32 tint, bool mirrored = false) {
        if (!p.texture || bottom <= top) return;
        const float h = bottom - top;
        // (The bars' pictures are white where lit and the program's tint brightens past 0x80, which a
        // texture's colour can't: the tint itself is the colour, as the original's light blue shows.)
        const Rgba8 c = race::gs_color(tint, o);
        SDL_SetTextureColorMod(p.texture, u8(tint & 0xFF), u8((tint >> 8) & 0xFF), u8((tint >> 16) & 0xFF));
        SDL_SetTextureAlphaMod(p.texture, c.a);
        float tw = 0, th = 0;
        SDL_GetTextureSize(p.texture, &tw, &th);
        const float crop = p.h > 0 ? h * th / p.h : 0;
        const SDL_FRect src{0, th - crop, tw, crop};
        SDL_FRect dst = to_ui({x0, top, w, h});
        shape::fix(p.texture, dst);
        SDL_RenderTextureRotated(r, p.texture, &src, &dst, 0, nullptr, mirrored ? SDL_FLIP_HORIZONTAL : SDL_FLIP_NONE);
    };
    const Picture& bar = picture("pedal_bar");
    const float bottom = y + 23 - 1.5f + 58;
    lit(bar, x + 121, bottom - std::clamp(s.brake, 0.0f, 1.0f) * 58, bottom, 20, 0x800000F0u);
    lit(bar, x + 195, bottom - std::clamp(s.throttle, 0.0f, 1.0f) * 58, bottom, 20, 0x80E3B896u, true); // (its u from the picture's right edge to its left: the arc mirrored to the tachometer's side)
    // The fuel gauge with the panel's flag +0x1B: the followed car's tank more than 0 (RaceDisplay::vf2 0x39E598, 0x354E38),
    // 0 when the race counts no fuel (0x354AF8): as the chase views' gauge (`fuel_on`). (✔ the original's Ice Arena: none.)
    auto draw_arc = [&](float x0, const char* empty, const char* filled, float level, u32 tint, u32 low_tint) {
        const DisplayRect at{x0, y + 19, 38, 64};
        draw_picture(picture(empty), at, kNeutral, o);
        const int n = int(std::clamp(level, 0.0f, 1.0f) * 10 + 0.5f);
        if (n == 0) return;
        const float top = 60 - float(n) * 5.2f - (n >= 6 ? 4 : 0);
        lit(picture(filled), at.x, at.y + top, at.y + 64, 38, n < 3 ? low_tint : tint);
    };
    if (s.fuel_on) draw_arc(x - 22, "fuel_a0", "fuel_a1", s.fuel, kMeterBlue, 0x800000C8u);
    // The NOS arc starts 16 pixels in from the tachometer's right edge (x + 336).
    if (s.nitrous) draw_arc(x + 336 - 16, "nos_a0", "nos_a1", *s.nitrous, 0x800000F0u, 0x800000F0u);
}

void RaceHud::draw(Ui& ui, const HudState& s) {
    if (!ready()) return;
    // (a display faded out still shows its own words: FINISH and the points after the player's finish)
    const bool faded = s.opacity <= 0;
    if (faded && s.replay) return;
    impl_->cur = s.bspec && !s.replay && impl_->mode1.valid() ? &impl_->mode1 : s.total_display && impl_->total.valid() ? &impl_->total : &impl_->layout;
    // Touch screens: the parts at the bottom corners (the meters, the signs, the fuel) moved clear of the on-screen controls, by
    // where they were last drawn.
    const DisplayRect lower_right = race::take_lower_box(true), lower_left = race::take_lower_box(false);
    const bool touch = !s.split && !s.touch_controls.empty();
    const auto clear = [&](const DisplayRect& box, float dir) {
        const EdgeScope bottom(1);
        return touch && box.w > 0 ? clear_sideways(to_ui(box), s.touch_controls, dir) / scale() : 0.0f;
    };
    const float move_right = clear(lower_right, -1), move_left = clear(lower_left, 1);
    const TouchShiftScope shift(move_right, move_left);
    // Moved that far, a group that would reach the G meter in the middle (213 .. 427 of the canvas, 214 wide about 320, its top 24
    // above the panel's bottom) shrinks about its outer bottom corner, to 70 % at most; if it would still reach it, it goes up
    // clear of the meter's top.
    impl_->lower_shrink[0] = impl_->lower_shrink[1] = Shrink{};
    if (touch && !s.driver_view && !s.bspec) {
        constexpr float kGap = 6, kMiddleL = 320 - 107 - kGap, kMiddleR = 320 + 107 + kGap, kLeast = 0.7f;
        const float meter_top = float(Impl::panel_form(s).B) - 24 - kGap;
        const auto fit = [&](const DisplayRect& box, float outer, float room) {
            Shrink g{std::clamp(room / box.w, kLeast, 1.0f), outer, box.y + box.h, 0};
            if (box.w * g.k > room + 0.5f) g.dy = std::min(0.0f, meter_top - g.py);
            return g;
        };
        if (move_right > 0 && lower_right.w > 0) {
            const float outer = lower_right.x + lower_right.w - move_right; // (its right edge, moved)
            impl_->lower_shrink[1] = fit(lower_right, outer, outer - kMiddleR);
        }
        if (move_left > 0 && lower_left.w > 0) {
            const float outer = lower_left.x + move_left;
            impl_->lower_shrink[0] = fit(lower_left, outer, kMiddleL - outer);
        }
    }
    if (s.split) {
        // A two-player half's display: its canvas 640 x 240 (the first's 10 units lower: RaceSplitDisplayBase::vf9 0x3A29A0), or
        // 426.667 x 480 of the wide one. In a replay with its display off nothing shows (the logo's place is outside both).
        if (!split_ready() || (s.replay && !s.replay_display)) return;
        const OriginScope scope(s.split == 1 ? SDL_FPoint{0, s.half == 0 ? 10.0f : 240.0f} : SDL_FPoint{s.half == 0 ? 0.0f : 320.0f + game_area::side(), 0});
        const TextFrameScope frame(s.split == 1 ? race::stacked_frame(s.half, game_area::side()) : race::side_by_side_frame(game_area::side()));
        // (Side by side wider than 16:9: each half's top parts as at 16:9, at the half's sides and middle, clear of the in-car mirror.)
        struct HalfScope {
            bool on;
            explicit HalfScope(bool side_by_side) : on(side_by_side && game_area::side() > 320.0f / 3 + 0.01f) {
                if (on) race::set_wide_push(96), race::set_half_extra(game_area::side() - 320.0f / 3);
            }
            ~HalfScope() {
                if (on) race::set_wide_push(race::anchor_push(game_area::side())), race::set_half_extra(0);
            }
        };
        std::optional<HalfScope> half_scope(std::in_place, s.split == 2); // (the top parts and the words; the panel has its own form)
        impl_->cur = &impl_->split[s.split - 1];
        if (faded) return impl_->draw_words(s);
        if (s.replay)
            if (const DisplayPlace* p = impl_->cur->find(element::kReplaySign)) {
                const Impl::Picture& sign = impl_->picture("JP/replay");
                DisplayPlace at = *p;
                at.w = at.h = 0;
                impl_->draw_picture(sign, race::place_rect(at, sign.w, sign.h, true), kNeutral, s.opacity);
            }
        // (Stacked on a picture narrower than 4:3: the upper half's top parts and the lower half's panel at the picture's edges.)
        std::optional<EdgeScope> edge;
        if (s.split == 1 && s.half == 0) edge.emplace(-1);
        impl_->draw_map(s);
        impl_->draw_top(s);
        edge.reset();
        half_scope.reset();
        if (s.split == 1 && s.half == 1) edge.emplace(1);
        if (s.show_meter) impl_->draw_chase_panel(s);
        return;
    }
    const auto draw_logo = [&] {
        if (s.logo_opacity <= 0 || !impl_->course_logo.texture) return;
        const EdgeScope bottom(1);
        // The course's logo (member 0x11B0, its right bottom at (604, 441), color 0x80FFFFFF: RaceDisplay::vf9 0x39B9C8) under a
        // replay's opening card, and in a standing start's opening on its own fader, not the display's (❓ its size: the
        // picture's own, judged from the original's replay).
        const Impl::Picture& logo = impl_->course_logo;
        impl_->draw_picture(logo, race::place_rect({0, 604, 441, 0, 0, 1, 1}, logo.w, logo.h, true), kNeutral, (s.replay ? s.opacity : 1.0f) * std::clamp(s.logo_opacity, 0.0f, 1.0f));
    };
    if (faded) return draw_logo(), impl_->draw_words(s);
    if (s.replay && s.replay_cover > 0) ui.fill(0, 0, ui.width(), ui.height(), Color{0, 0, 0, u8(std::lround(255 * std::clamp(s.replay_cover, 0.0f, 1.0f)))});
    if (s.replay && s.card_opacity > 0) {
        // A replay's opening card (RaceDisplay::vf45, 0x39C838): the car's name in hb_24 at (320, 220),
        // the line "power  tires  race" in hm_16 at (320, 260), color 0x80C8C8C8.
        const float a = std::clamp(s.card_opacity, 0.0f, 1.0f);
        impl_->draw_text(impl_->font("hb_24", 100, 1), 320, 220, kCentered, kTextGray, s.opacity * a, s.card_title);
        impl_->draw_text(impl_->font("hm_16", 100, 1), 320, 260, kCentered, kTextGray, s.opacity * a, s.card_line);
    }
    std::optional<EdgeScope> edge; // (the parts below at the top or the bottom of the picture)
    edge.emplace(1);
    draw_logo();
    if (s.replay && !s.replay_display && s.caption_opacity > 0 && !s.caption_title.empty()) {
        // The music's caption at the bottom left: the piece's title, its artist smaller under
        // it (❓ the fonts, places and colour judged from the original's replay). Only with the display off (✔ the original's
        // replay: with the display on, no caption over the meters).
        const float a = s.opacity * std::clamp(s.caption_opacity, 0.0f, 1.0f);
        // (The original's note before the title is not in these fonts: not drawn.)
        const float left = race::place_rect({0, 42, 432, 0, 0, 4, 0}, 1, 1, true).x; // (the left side's on a wide screen)
        impl_->draw_text(impl_->font("hm_16", 90, 1), left, 432, 0, kTextGray, a, s.caption_title);
        if (!s.caption_artist.empty()) impl_->draw_text(impl_->font("hm_16", 70, 1), left, 449, 0, kTextGray, a, s.caption_artist);
    }
    // The playback mode's plate (RaceReplayModeDisplay 0x3AE5E0): black words on it in the middle, 13 down; over the place and
    // the laps (the replay's list draws it after them, 0x39F9C0).
    const auto draw_plate = [&] {
        if (!s.replay || s.mode_opacity <= 0 || s.mode_text.empty()) return;
        const EdgeScope top(-1);
        const DisplayPlace* p = impl_->layout.find(element::kReplayMode);
        const DisplayRect at = race::place_rect(p ? *p : DisplayPlace{element::kReplayMode, 20, 22, 132, 20, 4, 0}, 132, 20, true);
        // (✔ its color on the screen is 0x0086E6 as it is.)
        impl_->draw_picture(impl_->picture("replay_plate"), at, 0x80004373u, s.mode_opacity);
        // (The speed's words are the button font's: "%FGaiji HH".)
        std::string words = s.mode_text;
        const char* face = "hm_16";
        if (words.rfind("%FGaiji ", 0) == 0) words.erase(0, 8), face = "Gaiji";
        impl_->draw_menu_text(face, 1, at.x + at.w / 2, at.y + 13, gt3r::text::HAlign::Center, 0x80000000u, s.mode_opacity, words, at.w * 0.9f, 0.8f, 0.8f);
    };
    // A replay's car name (the text line 0x23DC, hn_20R#1*90,90 in 0x80C8C8C8): at (40, 441) tied to the left and the bottom, moved
    // by the panel's layout 1 (a replay showing the meters) to the middle at 430 (✔ the original's replays: the name at the
    // bottom left without the display, over the gear bar with it).
    const auto draw_car_name = [&](bool panel) {
        if (!s.replay || !s.show_car_name || s.car_name_opacity <= 0 || s.car_name.empty()) return;
        const DisplayPlace at = panel ? DisplayPlace{0, 320, 430, 240, 21, 2, 1} : DisplayPlace{0, 40, 441, 350, 21, 4, 1};
        impl_->draw_text(impl_->font("hn_20R", 90, 1), race::place_x(at, true), float(at.y), panel ? kCentered : 0, kTextGray, s.opacity * std::min(s.car_name_opacity, 1.0f), s.car_name);
    };
    if (s.replay_paused) {
        // SimplePause 0x3C3B08: a black strip to the bottom from 438 of 480 down, its line in the middle of 408 .. 448 of 448.
        const SDL_FRect c = canvas(1);
        ui.fill(0, c.y + c.h * 438 / 480, ui.width(), ui.height() - (c.y + c.h * 438 / 480), Color{0, 0, 0, 255});
        impl_->draw_menu_text("hn_14", 1, 320, 461, gt3r::text::HAlign::Center, 0x80A7A5A5u, 1, word("SimplePauseMessage"), 0, 1.07f, 1);
    }
    // A notice of the race's on the event line in a replay with its display off (the photo pause's refusal); with the display on,
    // the event line is the display's own (its lap and section lines too).
    if (s.replay && !s.replay_display && s.event_notice && s.event_opacity > 0 && !s.event.empty())
        if (const DisplayPlace* p = impl_->cur->find(element::kEventLine))
            impl_->draw_text(impl_->font("hn_20R"), race::place_x(*p, true), float(p->y), kCentered, kTextGray, s.event_opacity, s.event);
    if (s.replay && !s.replay_display) {
        // A replay with its display off (the Replay options' Screen Display: Off, the original's
        // default): the small Gran Turismo 4 logo, its right bottom at (604, 441) (member 0x1170), tied to the screen's right
        // side on a wide screen, ❓ at about 60 % (judged from the original's replay; its draw colour is not read).
        const Impl::Picture& logo = impl_->picture("JP/gt_logo_mini");
        if (const float a = s.caption_title.empty() ? s.replay_shown : s.mini_logo; logo.w > 0 && a > 0) impl_->draw_picture(logo, race::place_rect({0, 604, 441, 0, 0, 13, 1}, logo.w, logo.h, true), kNeutral, s.opacity * 0.6f * a);
        draw_car_name(false);
        return draw_plate();
    }
    if (s.replay && s.replay_shown <= 0) return draw_plate();
    edge.reset(), edge.emplace(-1);
    // The map, the place, the laps and the times by the options' parts; a replay's display draws them too (its list 0x39F878
    // by the display's parts +0x58: the options' word when the replay's display is on, RaceDisplay::vf56 0x3A2040), without
    // the REPLAY sign (its message is set up hidden, 0x39B6D4: ✔ the original's replay in Display shows none).
    impl_->draw_map(s);
    impl_->draw_top(s);
    draw_plate();
    edge.reset(), edge.emplace(1);
    draw_car_name(s.show_meter);
    if (s.bspec && !s.replay) {
        impl_->draw_bspec(s, s.tooltip.empty() ? word("Tool Tip1") : s.tooltip);
        return;
    }
    if (!s.tooltip.empty() && !s.replay) impl_->draw_tooltip(s.tooltip, s.opacity);
    if (!s.show_meter) return;
    if (s.compact_meter) impl_->draw_compact_meter(s);
    else if (s.driver_view) impl_->draw_driver_panel(s);
    else impl_->draw_chase_panel(s);
}

void RaceHud::Impl::draw_menu_text(const char* font_name, int variant, float x, float y, gt3r::text::HAlign align, u32 color, float opacity, const std::string& text,
                                   float max_width, float scale_x, float scale_y) {
    const FontSpec f = font(font_name, 100, variant);
    if (!f.font || text.empty() || opacity <= 0) return;
    menu::TextStyle st;
    st.font = f.font;
    st.scale_x = scale_x, st.scale_y = scale_y;
    if (const auto it = spacing.find(f.font->name); it != spacing.end()) st.spacing = it->second;
    if (const auto g = font_by_name.find("Gaiji"); g != font_by_name.end()) st.gaiji = g->second;
    st.button_colors = button_colors;
    st.kanji = kanji_face(f.font);
    st.align = align, st.valign = gt3r::text::VAlign::Baseline;
    if (max_width > 0) {
        // Squeezed sideways to fit (RaceMessageDisplay::vf5).
        for (int k = 0; k < 2; ++k)
            if (const float w = menu::layout_menu_text(text, st, 0, 0).width; w > max_width) st.scale_x *= max_width / w;
    }
    const Rgba8 c = text_color(color, opacity);
    st.color = {c.r, c.g, c.b, c.a};
    const menu::TextLayout lay = menu::layout_menu_text(text, st, x, y);
    const shape::Anchor anchor(to_ui(x, 0).x); // (a font drawn narrow for a 16:9 TV widens the line about its pen: picture_shape.h)
    for (const menu::PlacedGlyph& g : lay.glyphs) {
        if (!g.sw || !g.sh) continue;
        SDL_FRect src{float(g.sx), float(g.sy), float(g.sw), float(g.sh)};
        SDL_Texture* atlas = nullptr;
        if (!g.font) atlas = kanji_cell(st, f.variant, g, src);
        else {
            SDL_Texture*& a = atlases[{g.font, g.font == f.font ? f.variant : 1}];
            if (!a) a = make_texture(menu::shown_atlas(*g.font, g.font == f.font ? f.variant : 1));
            atlas = a;
            scale_to_atlas(src, *g.font, g.font == f.font ? f.variant : 1);
        }
        if (!atlas) continue;
        SDL_SetTextureColorMod(atlas, g.color.r, g.color.g, g.color.b);
        SDL_SetTextureAlphaMod(atlas, u8(float(g.color.a) * std::clamp(opacity, 0.0f, 1.0f)));
        const SDL_FRect dst = to_ui({g.x, g.y, g.w, g.h});
        shape::render_texture(r, atlas, &src, &dst);
    }
}

void RaceHud::draw_chip(float x, float y, float w, float h, const std::array<u32, 4>& word) {
    int n = 0;
    for (u32 v : word) n += (v >> 24) & 1;
    if (n <= 0) return;
    static const float ends[4][4] = {{1, 1, 1, 1}, {0.5f, 1, 1, 1}, {0.5f, 0.75f, 1, 1}, {0.5f, 0.75f, 0.875f, 1}};
    const bool reversed = (word[0] >> 27) & 1;
    float from = 0;
    for (int i = 0; i < n; ++i) {
        const float to = ends[n - 1][i];
        impl_->fill({x, y + h * (reversed ? 1 - to : from), w, h * (to - from)}, u8(word[size_t(i)]), u8(word[size_t(i)] >> 8), u8(word[size_t(i)] >> 16), 1);
        from = to;
    }
    impl_->draw_picture(impl_->picture((word[0] >> 25) & 1 ? "chip_metalic" : "chip_solid"), {x, y, w, h}, kNeutral, 1);
}

void RaceHud::draw_box(float x, float y, float w, float h, u32 color, float opacity) {
    impl_->fill({x, y, w, h}, u8(color), u8(color >> 8), u8(color >> 16), opacity * std::min(1.0f, float((color >> 24) & 0xFF) / 128.0f));
}

void RaceHud::draw_strip(const std::string& words) { impl_->draw_tooltip(words, 1); }

// RaceFuelMeter::vf6 (0x3A57A8): the empty bar, the full one over it in ten steps of the fuel left (5.2 wide each, from 15, the
// second half 4 further).
void RaceHud::Impl::draw_fuel(const HudState& s, const DisplayPlace& place) {
    if (s.fuel_on) draw_level(place, s.fuel, kMeterBlue, s.opacity);
}

void RaceHud::Impl::draw_level(const DisplayPlace& place, float level, u32 tint, float opacity) {
    draw_at("fuel_b0", place, kNeutral, opacity);
    const int n = int(std::clamp(level, 0.0f, 1.0f) * 10 + 0.5f);
    // (The lit bar is white where lit and the program's tint brightens past 0x80: the tint itself is the color, as the original shows.)
    const Picture& lit = picture("fuel_b1");
    draw_picture(lit, race::place_rect(place, lit.w, lit.h, true), tint, opacity, (float(n) * 5.2f + 15 + (n >= 6 ? 4 : 0)) / 86, true);
}

// RaceTooltipDisplay::vf5 (0x3AE138): a black strip 640 x 42 at the bottom, the line centered 22 down it, squeezed into 15/16 of
// its width.
void RaceHud::Impl::draw_tooltip(const std::string& words, float opacity) {
    fill({-game_area::side(), 438, 640 + 2 * game_area::side(), 42}, 0, 0, 0, opacity);
    draw_menu_text("hm_16", 1, 320, 460, gt3r::text::HAlign::Center, kTextGray, opacity, words, 600);
}

// The B-spec display (display mode 1, panel layout 2: docs/formats/race_display.md "B-spec"): the place, laps, map, the lap's time
// and the race's time at mode 1's places; the tires and the fuel; the speed's small plate (❓ its place judged from the original's
// B-spec race); the help strip. The commands' panel is the monitor's movie (screen_race.cpp, update_panel).
void RaceHud::Impl::draw_bspec(const HudState& s, const std::string& help) {
    const float o = s.opacity;
    // The tire diagram and the fuel bar at the bottom left (the reduced form: L + 26 and L + 74, the bar ❓ its
    // height judged from the original's B-spec display).
    draw_tires(s, {0, 26, 431, 40, 68, 4, 1});
    draw_fuel(s, {0, 74, 427, 86, 11, 4, 1});
    // The speed's small plate over the help strip.
    const int R = 640, B = 431;
    draw_at(mph ? "remote_speed_mph" : "remote_speed_kmph", {0, R - 26, B, 82, 28, 13, 1}, kNeutral, o);
    draw_text(font("GT4meter", 100, 1), race::place_x({0, R - 59, B - 8, 0, 0, 13, 1}, true), float(B - 8), kEndsAtPen, kMeterBlue, o, speed_text(s));
    // The help strip (member 0x2DA0: 0, 480, 640 x 42, its bottom at the bottom). Select Car's name takes the help line's place
    // while it shows (❓ the two lines' blend judged from the original's pictures: the name alone on the strip).
    if (!s.help) return;
    if (s.strip_name_opacity <= 0) return draw_tooltip(help, o);
    fill({-game_area::side(), 438, 640 + 2 * game_area::side(), 42}, 0, 0, 0, o);
    draw_menu_text("hm_16", 1, 320, 460, gt3r::text::HAlign::Center, kTextGray, o * (1 - s.strip_name_opacity), help, 600);
    draw_menu_text("hm_16", 1, 320, 460, gt3r::text::HAlign::Center, kTextGray, o * s.strip_name_opacity, s.strip_name, 600);
}

} // namespace gt4r
