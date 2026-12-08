#pragma once

// Official AAA V4 Visual Language tokens and reusable widgets for GT4 Revisited VR (Wave 15.2).
// Calibrated for 640x360 logical coordinates (1u = 2px at 720p, 3px at 1080p, 4px at 1440p)
// matching gt4r_aaa_menu_mockup.html V4 and ui-ux-guard:
//   - Dry motorsport surfaces (r = 2.0u), 1px hairlines, zero blur, zero nested cards.
//   - Strictly 5 fixed typographic scales (gt3r::TextScale); prompts locked to TextScale::Meta.
//   - Single focus indicator in GT Red; applied/active states use white hairline + emerald dot.

#include "app/ui.h"

#include <SDL3/SDL_render.h>

#include <algorithm>
#include <cmath>
#include <initializer_list>
#include <span>
#include <string_view>
#include <vector>

namespace gt4r::ui_v4 {

using gt3r::Color;
using gt3r::GradStop;
using gt3r::TextScale;
using gt3r::Ui;
using gt3r::UiRect;

// ---------------------------------------------------------------------------
// Official V4 color palette

// Brand & semantic accents
constexpr Color kGtRed          {220,  30,  45, 255}; // #DC1E2D — focus, primary CTA, active underline
constexpr Color kGtRedBright    {240,  42,  58, 255}; // #F02A3A — CTA top gradient
constexpr Color kGtRedHoverTop  {255,  56,  72, 255}; // #FF3848 — CTA hover/focus top
constexpr Color kGtRedHoverBot  {217,  30,  45, 255}; // #D91E2D — CTA hover/focus bottom
constexpr Color kGtBlue         { 34, 128, 236, 255}; // #2280EC — Polyphony stripe pair
constexpr Color kGtEmerald      { 52, 224, 134, 255}; // #34E086 — applied profile / live ON dot
constexpr Color kCoral          {240,  92,  82, 255}; // #F05C52 — errors only

// Typography ink hierarchy (high contrast for VR at ~2 m)
constexpr Color kInk1           {245, 247, 251, 255}; // #F5F7FB
constexpr Color kInk2           {203, 212, 226, 255}; // #CBD4E2
constexpr Color kInk3           {155, 167, 188, 255}; // #9BA7BC
constexpr Color kWhite          {255, 255, 255, 255};

// Surfaces & interactive row tints (dry corners r = 2.0f, zero blur)
constexpr Color kCanvas         {  6,   8,  12, 255}; // #06080C
constexpr Color kPlateDark      {  6,   9,  15, 204}; // rgba(6, 9, 15, 0.80)
constexpr Color kTileBg         { 11,  15,  23, 230}; // rgba(11, 15, 23, 0.90)
constexpr Color kTileHover      { 20,  26,  38, 240}; // rgba(20, 26, 38, 0.94)
constexpr Color kTileActive     { 26,  33,  47, 250}; // rgba(26, 33, 47, 0.98)
constexpr Color kDrawerBg       { 10,  14,  22, 255}; // #0A0E16 (opaque, zero ghosting)
constexpr Color kRowHover       {255, 255, 255,  15}; // rgba(255, 255, 255, 0.06)
constexpr Color kRowFocus       {255, 255, 255,  27}; // rgba(255, 255, 255, 0.105)
constexpr Color kChipActive     {255, 255, 255,  20}; // rgba(255, 255, 255, 0.08)
constexpr Color kAppliedBg      {255, 255, 255,  17}; // rgba(255, 255, 255, 0.065)
constexpr Color kAppliedLine    {245, 247, 251, 184}; // rgba(245, 247, 251, 0.72)
constexpr Color kTrackBg        {255, 255, 255,  41}; // rgba(255, 255, 255, 0.16)
constexpr Color kGlyphBg        {255, 255, 255,  20}; // rgba(255, 255, 255, 0.08)

// Hairlines & button edges
constexpr Color kHair1          {255, 255, 255,  26}; // 10%
constexpr Color kHair2          {255, 255, 255,  48}; // 19%
constexpr Color kHair3          {255, 255, 255,  92}; // 36%
constexpr Color kBtnBorder      {255, 255, 255,  61}; // 24%
constexpr Color kBtnTopHighlight{255, 255, 255, 112}; // 44%
constexpr Color kBtnFocusRing   {255, 255, 255, 165};

// Geometry & layout constants (640x360 logical scale, 0.5x of 720p mockup)
constexpr float kRadius         = 2.0f;
constexpr float kMarginX        = 22.0f; // 3.4% of 640
constexpr float kTopY           = 8.0f;  // 2.2% of 360
constexpr float kTopStripH      = 20.0f;
constexpr float kBtnRaceH       = 25.0f;
constexpr float kFocusBarW      = 2.0f;
constexpr float kFocusTopH      = 2.0f;
constexpr float kSkewDeg        = -16.0f;

// ---------------------------------------------------------------------------
// Small crisp vector helpers (SDL_RenderGeometry)

inline void draw_play_icon(Ui& ui, float x, float y, float w, float h, Color c) {
    if (w <= 0.0f || h <= 0.0f || c.a == 0) return;
    const SDL_FColor fc{c.r / 255.0f, c.g / 255.0f, c.b / 255.0f, c.a / 255.0f};
    const SDL_Vertex verts[3] = {
        {{x, y}, fc, {0.0f, 0.0f}},
        {{x + w, y + h * 0.5f}, fc, {0.0f, 0.0f}},
        {{x, y + h}, fc, {0.0f, 0.0f}},
    };
    SDL_SetRenderDrawBlendMode(ui.renderer(), SDL_BLENDMODE_BLEND);
    SDL_RenderGeometry(ui.renderer(), nullptr, verts, 3, nullptr, 0);
}

inline void draw_circle_ring(Ui& ui, float cx, float cy, float r, float thickness, Color c) {
    if (r <= 0.0f || thickness <= 0.0f || c.a == 0) return;
    constexpr int kSegs = 20;
    constexpr float kTwoPi = 6.28318530718f;
    const float r_in = std::max(0.0f, r - thickness);
    const SDL_FColor fc{c.r / 255.0f, c.g / 255.0f, c.b / 255.0f, c.a / 255.0f};
    SDL_Vertex verts[(kSegs + 1) * 2];
    int indices[kSegs * 6];
    for (int i = 0; i <= kSegs; ++i) {
        const float a = float(i) * kTwoPi / float(kSegs);
        const float ca = std::cos(a);
        const float sa = std::sin(a);
        verts[i * 2 + 0] = {{cx + ca * r, cy + sa * r}, fc, {0.0f, 0.0f}};
        verts[i * 2 + 1] = {{cx + ca * r_in, cy + sa * r_in}, fc, {0.0f, 0.0f}};
    }
    for (int i = 0; i < kSegs; ++i) {
        const int b = i * 2;
        indices[i * 6 + 0] = b + 0;
        indices[i * 6 + 1] = b + 1;
        indices[i * 6 + 2] = b + 2;
        indices[i * 6 + 3] = b + 2;
        indices[i * 6 + 4] = b + 1;
        indices[i * 6 + 5] = b + 3;
    }
    SDL_SetRenderDrawBlendMode(ui.renderer(), SDL_BLENDMODE_BLEND);
    SDL_RenderGeometry(ui.renderer(), nullptr, verts, (kSegs + 1) * 2, indices, kSegs * 6);
}

// ---------------------------------------------------------------------------
// Directional scrims (1:1 stops with V4 CSS, pure SDL_RenderGeometry, 0 blur)

inline void draw_scrim_hub(Ui& ui) {
    const float w = ui.width();
    const float h = ui.height();
    // Left hero readability scrim (keeps left column text & specs crisp over floor markings)
    ui.fill_scrim_h(0.0f, 0.0f, w, h, {
        {0.00f, {5, 7, 11, 248}},
        {0.26f, {5, 7, 11, 236}},
        {0.38f, {5, 7, 11, 178}},
        {0.49f, {5, 7, 11,  56}},
        {0.62f, {5, 7, 11,   0}},
    });
    // Bottom dock grounding scrim (top-down: 65%..100%)
    ui.fill_scrim_v(0.0f, 0.0f, w, h, {
        {0.65f, {4, 6, 10,   0}},
        {0.83f, {4, 6, 10, 196}},
        {1.00f, {4, 6, 10, 248}},
    });
    // Top chrome contrast scrim
    ui.fill_scrim_v(0.0f, 0.0f, w, h, {
        {0.00f, {4, 6, 10, 236}},
        {0.11f, {4, 6, 10, 124}},
        {0.24f, {4, 6, 10,   0}},
    });
}

inline void draw_scrim_selector_track(Ui& ui) {
    const float w = ui.width();
    const float h = ui.height();
    ui.fill_scrim_h(0.0f, 0.0f, w, h, {
        {0.00f, {5, 7, 11, 235}},
        {0.31f, {5, 7, 11, 143}},
        {0.54f, {5, 7, 11,  15}},
        {0.66f, {5, 7, 11,   0}},
    });
    ui.fill_scrim_v(0.0f, 0.0f, w, h, {
        {0.44f, {4, 6, 10,   0}},
        {0.55f, {4, 6, 10,  56}},
        {0.71f, {4, 6, 10, 224}},
        {1.00f, {4, 6, 10, 247}},
    });
    ui.fill_scrim_v(0.0f, 0.0f, w, h, {
        {0.00f, {4, 6, 10, 224}},
        {0.11f, {4, 6, 10,  89}},
        {0.22f, {4, 6, 10,   0}},
    });
}

inline void draw_scrim_selector_car(Ui& ui) {
    const float w = ui.width();
    const float h = ui.height();
    ui.fill_scrim_h(0.0f, 0.0f, w, h, {
        {0.00f, {5, 7, 11, 246}},
        {0.28f, {5, 7, 11, 224}},
        {0.41f, {5, 7, 11, 122}},
        {0.53f, {5, 7, 11,  28}},
        {0.63f, {5, 7, 11,   0}},
    });
    ui.fill_scrim_v(0.0f, 0.0f, w, h, {
        {0.45f, {4, 6, 10,   0}},
        {0.56f, {4, 6, 10,  56}},
        {0.72f, {4, 6, 10, 228}},
        {1.00f, {4, 6, 10, 248}},
    });
    ui.fill_scrim_v(0.0f, 0.0f, w, h, {
        {0.00f, {4, 6, 10, 230}},
        {0.11f, {4, 6, 10,  96}},
        {0.22f, {4, 6, 10,   0}},
    });
}

inline void draw_scrim_settings(Ui& ui) {
    const float w = ui.width();
    const float h = ui.height();
    // Left curtain backing (~97% opaque all the way to the panel edge, smooth reveal of 3D stage on right)
    ui.fill_scrim_h(0.0f, 0.0f, w, h, {
        {0.00f, {5, 7, 11, 251}},
        {0.57f, {5, 7, 11, 247}},
        {0.65f, {5, 7, 11, 176}},
        {0.78f, {5, 7, 11,  34}},
        {0.90f, {5, 7, 11,   0}},
        {1.00f, {5, 7, 11,   0}},
    });
    ui.fill_scrim_v(0.0f, 0.0f, w, h, {
        {0.00f, {5, 7, 11, 238}},
        {0.11f, {5, 7, 11, 114}},
        {0.22f, {5, 7, 11,   0}},
    });
    ui.fill_scrim_v(0.0f, 0.0f, w, h, {
        {0.84f, {5, 7, 11,   0}},
        {1.00f, {5, 7, 11, 242}},
    });
}

// ---------------------------------------------------------------------------
// Brand lockup: Polyphony-inspired slanted red/blue stripes + "GT4 REVISITED VR"

inline UiRect draw_brand_lockup(Ui& ui, float x, float y, bool show_vr_suffix = true) {
    const float stripe_w = 2.5f;
    const float stripe_h = 10.0f;
    const float text_h = Ui::text_scaled_height(TextScale::Tab);
    const float row_h = std::max(stripe_h, text_h);
    const float sy = std::floor(y + (row_h - stripe_h) * 0.5f);
    const float ty = std::floor(y + (row_h - text_h) * 0.5f);

    ui.fill_skew_rect(x + 1.5f, sy, stripe_w, stripe_h, kGtRed, kSkewDeg);
    ui.fill_skew_rect(x + 5.5f, sy, stripe_w, stripe_h, kGtBlue, kSkewDeg);

    const float tx = x + 13.0f;
    const std::string_view main_mark = "GT4 REVISITED";
    ui.text_scaled(tx, ty, main_mark, TextScale::Tab, kInk1);
    float total_w = 13.0f + Ui::text_scaled_width(main_mark, TextScale::Tab);

    if (show_vr_suffix) {
        const float vx = x + total_w + 3.0f;
        ui.text_scaled(vx, ty, "VR", TextScale::Tab, kInk3);
        total_w += 3.0f + Ui::text_scaled_width("VR", TextScale::Tab);
    }

    return UiRect{x, y, std::ceil(total_w), std::ceil(row_h)};
}

// ---------------------------------------------------------------------------
// Primary GT Red racing CTA ("Correr" / "Ir para Pista")

inline void draw_btn_race(Ui& ui, const UiRect& r, std::string_view label,
                          bool focused, bool hovered = false, bool pressed = false) {
    const float dy = pressed ? 0.5f : 0.0f;
    const UiRect b{r.x, r.y + dy, r.w, r.h};

    const bool hot = focused || hovered;
    const Color fill_c = pressed ? Color{186, 22, 34, 255}
                       : hot     ? kGtRedBright
                                 : kGtRed;

    // Solid motorsport fill + single clean outer focus ring separated by a crisp dark gap (no inner double border).
    if (focused) {
        ui.frame_round(b.x - 1.5f, b.y - 1.5f, b.w + 3.0f, b.h + 3.0f, kRadius + 0.5f, 1.5f, Color{6, 8, 12, 235});
        ui.frame_round(b.x - 3.0f, b.y - 3.0f, b.w + 6.0f, b.h + 6.0f, kRadius + 1.5f, 1.5f, Color{255, 255, 255, 235});
    }

    ui.fill_round(b.x, b.y, b.w, b.h, kRadius, fill_c);
    if (!focused) {
        ui.frame_round(b.x, b.y, b.w, b.h, kRadius, 1.0f, hovered ? kBtnFocusRing : kBtnBorder);
    }

    const float icon_w = 6.0f;
    const float icon_h = 7.0f;
    const float gap = 6.0f;
    const float tw = Ui::text_scaled_width(label, TextScale::Tab);
    const float th = Ui::text_scaled_height(TextScale::Tab);
    const float content_w = icon_w + gap + tw;
    const float cx = std::floor(b.x + (b.w - content_w) * 0.5f);
    const float iy = std::floor(b.y + (b.h - icon_h) * 0.5f);
    const float ty = std::floor(b.y + (b.h - th) * 0.5f);

    draw_play_icon(ui, cx, iy, icon_w, icon_h, kWhite);
    ui.text_scaled(cx + icon_w + gap, ty, label, TextScale::Tab, kWhite);
}

// ---------------------------------------------------------------------------
// Controller / keyboard pad glyph badge (strictly TextScale::Meta, >= 13.7px text at 720p)

inline float measure_pad_glyph(std::string_view label, bool circle = false) {
    const float tw = Ui::text_scaled_width(label, TextScale::Meta);
    if (circle) return std::max(14.0f, std::ceil(tw) + 6.0f);
    return std::max(16.0f, std::ceil(tw) + 8.0f);
}

inline float draw_pad_glyph(Ui& ui, float x, float cy, std::string_view label, bool circle = false) {
    const float th = Ui::text_scaled_height(TextScale::Meta);
    const Color bg{255, 255, 255, 28};
    const Color border{255, 255, 255, 76};
    if (circle) {
        const float h = 14.0f;
        const float w = measure_pad_glyph(label, true);
        const float r = h * 0.5f;
        const float y = std::floor(cy - r);
        ui.fill_round(x, y, w, h, r, bg);
        ui.frame_round(x, y, w, h, r, 1.0f, border);
        ui.text_scaled_center_in(x, w, std::floor(cy - th * 0.5f), label, TextScale::Meta, kInk1);
        return w;
    }
    const float h = 13.5f;
    const float w = measure_pad_glyph(label, false);
    const float y = std::floor(cy - h * 0.5f);
    ui.fill_round(x, y, w, h, kRadius, bg);
    ui.frame_round(x, y, w, h, kRadius, 1.0f, border);
    ui.text_scaled_center_in(x, w, std::floor(cy - th * 0.5f), label, TextScale::Meta, kInk1);
    return w;
}

inline float draw_prompt_pair(Ui& ui, float x, float cy, std::string_view glyph,
                              std::string_view label, bool circle = false) {
    const float gw = draw_pad_glyph(ui, x, cy, glyph, circle);
    const float gap = 4.0f;
    const float th = Ui::text_scaled_height(TextScale::Meta);
    ui.text_scaled(x + gw + gap, std::floor(cy - th * 0.5f), label, TextScale::Meta, kInk2);
    return gw + gap + std::ceil(Ui::text_scaled_width(label, TextScale::Meta));
}

// ---------------------------------------------------------------------------
// Top-right high-contrast control strip (VR room switcher / filters / PT-BR EN)

struct TopStripState {
    int active = -1;
    int focused = -1;
    int hovered = -1;
};

inline UiRect draw_top_strip(Ui& ui, float right_x, float y, std::span<const std::string_view> items,
                             TopStripState state, std::vector<UiRect>* out_rects = nullptr) {
    if (out_rects) out_rects->clear();
    if (items.empty()) return UiRect{right_x, y, 0.0f, kTopStripH};

    constexpr float kPadX = 7.0f;
    constexpr float kGap = 1.0f;
    constexpr float kOuterPad = 2.0f;
    const float h = kTopStripH;
    const float inner_h = h - kOuterPad * 2.0f;
    const float th = Ui::text_scaled_height(TextScale::Meta);

    std::vector<float> widths;
    widths.reserve(items.size());
    float total_w = kOuterPad * 2.0f;
    for (size_t i = 0; i < items.size(); ++i) {
        const float cw = std::ceil(Ui::text_scaled_width(items[i], TextScale::Meta)) + kPadX * 2.0f;
        widths.push_back(cw);
        total_w += cw;
        if (i + 1 < items.size()) total_w += kGap;
    }

    const float sx = std::floor(right_x - total_w);
    const UiRect strip{sx, y, total_w, h};
    ui.fill_round(strip.x, strip.y, strip.w, strip.h, kRadius, kPlateDark);
    ui.frame_round(strip.x, strip.y, strip.w, strip.h, kRadius, 1.0f, kHair2);

    float cx = strip.x + kOuterPad;
    const float cy = strip.y + kOuterPad;
    if (out_rects) out_rects->reserve(items.size());
    for (size_t i = 0; i < items.size(); ++i) {
        const UiRect cr{cx, cy, widths[i], inner_h};
        const bool is_active = (int(i) == state.active);
        const bool is_focused = (int(i) == state.focused);
        const bool is_hovered = (int(i) == state.hovered);

        if (is_focused) {
            ui.fill(cr.x, cr.y, cr.w, cr.h, kRowFocus);
            ui.frame(cr.x, cr.y, cr.w, cr.h, kHair3);
        } else if (is_active) {
            ui.fill(cr.x, cr.y, cr.w, cr.h, kChipActive);
        } else if (is_hovered) {
            ui.fill(cr.x, cr.y, cr.w, cr.h, kRowHover);
        }

        if (is_active) {
            const float ul_pad = std::min(4.0f, cr.w * 0.2f);
            ui.fill(cr.x + ul_pad, cr.bottom() - 1.5f, cr.w - ul_pad * 2.0f, 1.5f, kGtRed);
        }

        const Color tc = (is_active || is_focused || is_hovered) ? kInk1 : kInk2;
        ui.text_scaled_center_in(cr.x, cr.w, std::floor(cr.y + (cr.h - th) * 0.5f), items[i], TextScale::Meta, tc);

        if (out_rects) out_rects->push_back(cr);
        cx += widths[i] + kGap;
    }

    return strip;
}

inline UiRect draw_top_strip(Ui& ui, float right_x, float y, std::initializer_list<std::string_view> items,
                             TopStripState state, std::vector<UiRect>* out_rects = nullptr) {
    return draw_top_strip(ui, right_x, y, std::span<const std::string_view>(items.begin(), items.size()),
                          state, out_rects);
}

// ---------------------------------------------------------------------------
// Shared V4 accents (kicker, livery flag, nav-back, performance bar)

inline void draw_kicker(Ui& ui, float x, float y, std::string_view label) {
    const float th = Ui::text_scaled_height(TextScale::Meta);
    const float bar_w = 11.0f;
    const float bar_h = 2.0f;
    ui.fill_skew_rect(x, std::floor(y + (th - bar_h) * 0.5f), bar_w, bar_h, kGtRed, kSkewDeg);
    ui.text_scaled(x + bar_w + 5.0f, y, label, TextScale::Meta, kInk2);
}

inline float draw_livery_flag(Ui& ui, float x, float y, Color c1, Color c2, float h = 8.0f) {
    const float sw = 3.0f;
    ui.fill_skew_rect(x + 1.0f, y, sw, h, c1, kSkewDeg);
    ui.fill_skew_rect(x + 1.0f + sw, y, sw, h, c2, kSkewDeg);
    return sw * 2.0f + 2.5f;
}

inline UiRect draw_nav_back(Ui& ui, float x, float y, std::string_view label,
                            bool hovered = false, std::string_view glyph = "B") {
    const float h = kTopStripH;
    const float cy = y + h * 0.5f;
    const float gw = draw_pad_glyph(ui, x, cy, glyph, true);
    const float gap = 5.0f;
    const float th = Ui::text_scaled_height(TextScale::Tab);
    const float tx = x + gw + gap;
    ui.text_scaled(tx, std::floor(cy - th * 0.5f), label, TextScale::Tab, hovered ? kInk1 : kInk2);
    const float tw = std::ceil(Ui::text_scaled_width(label, TextScale::Tab));
    const float total_w = gw + gap + tw + 9.0f;
    // Right hairline divider matching V4 .nav-back
    ui.fill(x + total_w - 1.0f, y + 3.0f, 1.0f, h - 6.0f, kHair2);
    return UiRect{x, y, total_w, h};
}

inline void draw_perf_bar(Ui& ui, float x, float y, float w, float fraction, bool accent = false) {
    const float h = 3.0f;
    ui.fill(x, y, w, h, kTrackBg);
    const float f = std::clamp(fraction, 0.0f, 1.0f);
    if (f > 0.0f) {
        ui.fill(x, y, std::max(2.0f, w * f), h, accent ? kGtRed : kInk1);
    }
}

} // namespace gt4r::ui_v4
