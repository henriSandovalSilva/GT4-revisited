#pragma once

// Unified AAA settings UI primitives shared by SettingsScreen, VR settings, and the Pause VR panel.
// Follows ui-ux-guard: calm dark motorsport surfaces, 1px hairline borders, restrained GT Gold accent,
// custom switches/sliders, collapsible Advanced sections, and contextual 1-line explanations.

#include "gt4r/app/app.h"
#include "gt4r/app/drag_scroll.h"
#include "gt4r/app/page.h"

#include <algorithm>
#include <cmath>
#include <functional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace gt4r {

namespace ui_theme {
using gt3r::Color;

// Calibrated dark tonal hierarchy (high contrast >= 10:1 for VR readability at ~2m).
constexpr Color kCanvas        {11, 13, 19, 255};
constexpr Color kRail          {15, 18, 26, 255};
constexpr Color kSurface       {20, 24, 35, 255};
constexpr Color kSurfaceHover  {27, 33, 48, 255};
constexpr Color kSurfaceFocus  {32, 39, 57, 255};
constexpr Color kSurfaceMuted  {16, 19, 27, 255};
constexpr Color kContextBar    {14, 17, 25, 255};

constexpr Color kBorderHair    {255, 255, 255, 20};
constexpr Color kBorderSubtle  {255, 255, 255, 36};
constexpr Color kBorderFocus   {255, 196, 40, 150};
constexpr Color kBorderActive  {255, 196, 40, 205};

constexpr Color kAccent        {255, 196, 40, 255};
constexpr Color kAccentSoft    {255, 196, 40, 26};
constexpr Color kAccentMuted   {204, 168, 76, 255};
constexpr Color kEmerald       {82, 224, 142, 255};
constexpr Color kEmeraldTrack  {42, 126, 78, 255};
constexpr Color kSlateTrack    {44, 50, 66, 255};
constexpr Color kCoral         {240, 92, 82, 255};

constexpr Color kTextPrimary   {242, 244, 249, 255};
constexpr Color kTextSecondary {178, 186, 202, 255};
constexpr Color kTextMuted     {118, 126, 146, 255};
} // namespace ui_theme

struct SettingsRow {
    enum class Kind { Heading, Toggle, Choice, Slider, Action, Expand, Info };
    Kind kind = Kind::Info;
    std::string label;
    std::string value;
    std::string desc; // 1-line practical explanation shown in the contextual strip when focused
    std::string tag;  // short operational note (e.g. "ao reiniciar"), rendered with a dot, no noisy pill
    bool enabled = true;
    bool bad = false;
    bool on = false;       // Toggle state
    bool expanded = false; // Expand section state
    float fraction = 0.0f; // Slider 0..1
    std::function<void(int)> change;
    std::function<void(float)> slide;
    std::function<void()> press;
    std::function<void()> other;
    std::string press_hint;
    std::string other_hint;

    bool selectable() const { return kind != Kind::Info && kind != Kind::Heading && enabled; }
};

class SettingsList {
public:
    std::vector<SettingsRow> rows;
    int selected = -1;
    ListScroll scroll;

    SettingsRow& heading(std::string label) {
        SettingsRow r;
        r.kind = SettingsRow::Kind::Heading;
        r.label = std::move(label);
        return rows.emplace_back(std::move(r));
    }

    SettingsRow& info(std::string label, std::string value, std::string desc = {}) {
        SettingsRow r;
        r.kind = SettingsRow::Kind::Info;
        r.label = std::move(label);
        r.value = std::move(value);
        r.desc = std::move(desc);
        return rows.emplace_back(std::move(r));
    }

    SettingsRow& toggle(std::string label, bool now, std::string on_label, std::string off_label,
                        std::string desc, std::function<void(bool)> set) {
        SettingsRow r;
        r.kind = SettingsRow::Kind::Toggle;
        r.label = std::move(label);
        r.on = now;
        r.value = now ? std::move(on_label) : std::move(off_label);
        r.desc = std::move(desc);
        r.press = [now, set] { set(!now); };
        r.change = [now, set](int d) {
            if (d != 0) set(!now);
        };
        return rows.emplace_back(std::move(r));
    }

    SettingsRow& choice(std::string label, const std::vector<std::string>& names, size_t now,
                        std::string desc, std::function<void(size_t)> set) {
        SettingsRow r;
        r.kind = SettingsRow::Kind::Choice;
        r.label = std::move(label);
        r.desc = std::move(desc);
        const size_t n = names.size();
        now = n ? std::min(now, n - 1) : 0;
        r.value = n ? names[now] : std::string();
        r.change = [n, now, set = std::move(set)](int d) {
            if (n > 1) set(size_t((long(now) + d + long(n)) % long(n)));
        };
        return rows.emplace_back(std::move(r));
    }

    SettingsRow& pick(std::string label, const std::vector<std::pair<std::string, std::string>>& options,
                      const std::string& now, std::string desc, std::function<void(const std::string&)> set) {
        std::vector<std::string> names, values;
        size_t at = 0;
        for (const auto& [value, name] : options) {
            if (value == now) at = names.size();
            names.push_back(name);
            values.push_back(value);
        }
        return choice(std::move(label), names, at, std::move(desc), [values, set = std::move(set)](size_t i) { set(values[i]); });
    }

    SettingsRow& slider(std::string label, float now, float lo, float hi, float step,
                        const std::function<std::string(float)>& text, std::string desc,
                        std::function<void(float)> set) {
        SettingsRow r;
        r.kind = SettingsRow::Kind::Slider;
        r.label = std::move(label);
        r.value = text(now);
        r.desc = std::move(desc);
        r.fraction = hi > lo ? std::clamp((now - lo) / (hi - lo), 0.0f, 1.0f) : 0.0f;
        const auto stepped = [lo, hi, step](float v) { return std::clamp(std::round(v / step) * step, lo, hi); };
        r.change = [now, step, stepped, set](int d) { set(stepped(now + float(d) * step)); };
        r.slide = [now, lo, hi, stepped, set](float f) {
            if (const float v = stepped(lo + (hi - lo) * std::clamp(f, 0.0f, 1.0f)); v != now) set(v);
        };
        return rows.emplace_back(std::move(r));
    }

    SettingsRow& action(std::string label, std::string value, std::string hint, std::string desc,
                        std::function<void()> press) {
        SettingsRow r;
        r.kind = SettingsRow::Kind::Action;
        r.label = std::move(label);
        r.value = std::move(value);
        r.desc = std::move(desc);
        r.press = std::move(press);
        r.press_hint = std::move(hint);
        return rows.emplace_back(std::move(r));
    }

    SettingsRow& expand(std::string label, std::string summary, bool is_open, std::string desc,
                        std::function<void()> on_toggle) {
        SettingsRow r;
        r.kind = SettingsRow::Kind::Expand;
        r.label = std::move(label);
        r.value = std::move(summary);
        r.expanded = is_open;
        r.desc = std::move(desc);
        r.press = std::move(on_toggle);
        return rows.emplace_back(std::move(r));
    }

    void append(SettingsList&& other) {
        for (SettingsRow& r : other.rows) rows.push_back(std::move(r));
        other.rows.clear();
    }

    std::string focused_description() const {
        if (selected >= 0 && selected < int(rows.size())) return rows[size_t(selected)].desc;
        return {};
    }

    struct Done {
        bool changed = false;
        bool above = false;
        bool left_edge = false;
    };

    void ensure_selection() {
        const int count = int(rows.size());
        selected = std::min(selected, count - 1);
        if (selected < 0 || !rows[size_t(selected)].selectable()) {
            const int was = std::max(0, selected);
            selected = -1;
            for (int i = was; i < count && selected < 0; ++i)
                if (rows[size_t(i)].selectable()) selected = i;
            for (int i = std::min(was, count) - 1; i >= 0 && selected < 0; --i)
                if (rows[size_t(i)].selectable()) selected = i;
        }
    }

    void scroll_to(int row_idx) {
        if (row_idx < 0 || row_idx >= int(rows.size())) return;
        selected = row_idx;
        scroll.keep(selected, int(rows.size()), std::max(1, shown_));
    }

    Done update(App& app, bool allow_pad = true) {
        Done done;
        const int count = int(rows.size());
        ensure_selection();

        const auto press_row = [&](SettingsRow& r) {
            if (r.press) r.press();
            else if (r.change) r.change(1);
            else return;
            done.changed = true;
        };

        if (allow_pad) {
            const gt3r::MenuInput& m = app.menu();
            if (selected < 0) {
                done.above = m.vertical() < 0;
                done.left_edge = m.horizontal() < 0;
            } else if (const int v = m.vertical()) {
                const int before = selected;
                move(v);
                if (selected == before && v < 0) done.above = true;
                scroll.keep(selected, count, shown_);
                bool first = true;
                for (int i = 0; i < selected; ++i) first = first && !rows[size_t(i)].selectable();
                if (first) scroll.first = 0;
            } else if (SettingsRow& r = rows[size_t(selected)]; m.horizontal() != 0) {
                if (r.change) {
                    r.change(m.horizontal());
                    done.changed = true;
                } else if (m.horizontal() < 0) {
                    done.left_edge = true;
                }
            } else if (m.pressed(gt3r::PadButton::Cross)) {
                press_row(r);
            } else if (m.pressed(gt3r::PadButton::Square) && r.other) {
                r.other();
                done.changed = true;
            }
        }
        if (done.changed || done.above || done.left_edge) return done;

        using Pointer = gt3r::PointerInput::Action;
        for (const Pointer& a : app.pointer()) {
            if (a.kind == Pointer::Kind::Wheel) {
                if (!area_.contains(a.x, a.y)) continue;
                const int most = std::max(0, count - shown_);
                const int step = int(std::lround(a.wheel > 0 ? std::max(1.0f, a.wheel) : std::min(-1.0f, a.wheel)));
                scroll.first = std::clamp(scroll.first - step, 0, most);
                continue;
            }
            if ((a.kind == Pointer::Kind::Drag || a.kind == Pointer::Kind::DragEnd) && dragging_ < 0) {
                bool on_slider = false;
                if (!drag_.active()) {
                    for (const Place& p : places_) {
                        if (p.row < count && rows[size_t(p.row)].slide && p.track.w > 0 &&
                            gt3r::UiRect{p.track.x - 8, p.r.y, p.track.w + 16, p.r.h}.contains(a.sx, a.sy)) {
                            on_slider = true;
                            break;
                        }
                    }
                }
                if (drag_.active() || !on_slider) {
                    if (const int by = drag_.feed(a, area_, kRow))
                        scroll.first = std::clamp(scroll.first - by, 0, std::max(0, count - shown_));
                    continue;
                }
            }
            if (a.kind == Pointer::Kind::DragEnd) dragging_ = -1;
            if (a.kind == Pointer::Kind::Drag) {
                if (dragging_ < 0) {
                    for (const Place& p : places_) {
                        if (p.row < count && rows[size_t(p.row)].slide && p.track.w > 0 &&
                            gt3r::UiRect{p.track.x - 8, p.r.y, p.track.w + 16, p.r.h}.contains(a.sx, a.sy)) {
                            dragging_ = selected = p.row;
                            break;
                        }
                    }
                }
                if (dragging_ >= 0 && dragging_ < count) {
                    for (const Place& p : places_) {
                        if (p.row == dragging_ && rows[size_t(p.row)].slide) {
                            rows[size_t(p.row)].slide((a.x - p.track.x) / p.track.w);
                            done.changed = true;
                        }
                    }
                }
                if (done.changed) return done;
                continue;
            }
            if (a.kind != Pointer::Kind::Hover && a.kind != Pointer::Kind::Click) continue;
            for (const Place& p : places_) {
                if (p.row >= count || !p.r.contains(a.x, a.y) || !rows[size_t(p.row)].selectable()) continue;
                selected = p.row;
                if (a.kind == Pointer::Kind::Hover) break;
                SettingsRow& r = rows[size_t(p.row)];
                if (r.slide) {
                    if (gt3r::UiRect{p.track.x - 8, p.r.y, p.track.w + 16, p.r.h}.contains(a.x, a.y)) {
                        r.slide((a.x - p.track.x) / p.track.w);
                        done.changed = true;
                    }
                } else if (r.kind == SettingsRow::Kind::Choice && r.change && p.back.contains(a.x, a.y)) {
                    r.change(-1);
                    done.changed = true;
                } else if (r.kind == SettingsRow::Kind::Choice && r.change && p.forward.contains(a.x, a.y)) {
                    r.change(1);
                    done.changed = true;
                } else {
                    press_row(r);
                }
                return done;
            }
        }
        return done;
    }

    void render(gt3r::Ui& ui, const gt3r::UiRect& area, bool focused = true, float hover_x = -1.0f, float hover_y = -1.0f) {
        using namespace ui_theme;
        area_ = area;
        shown_ = std::max(1, int(area.h / kRow));
        places_.clear();
        const int count = int(rows.size());
        scroll.first = std::clamp(scroll.first, 0, std::max(0, count - shown_));

        for (int i = scroll.first; i < std::min(count, scroll.first + shown_); ++i) {
            const SettingsRow& r = rows[size_t(i)];
            const float y = std::floor(area.y + float(i - scroll.first) * kRow);

            if (r.kind == SettingsRow::Kind::Heading) {
                const std::string heading = gt3r::Ui::clip(r.label, std::max(0.0f, area.w - 12));
                ui.text(area.x + 2, y + 7, heading, kAccentMuted);
                const float lx = area.x + 10 + gt3r::Ui::text_width(heading);
                const float lw = (area.right() - 8) - lx;
                if (lw > 12.0f) ui.fill(lx, y + 11, lw, 1, kBorderHair);
                continue;
            }

            const gt3r::UiRect box{area.x, y + 1, area.w - 7, kRow - 3};
            const bool on = focused && i == selected;
            const bool hov = hover_x >= 0 && box.contains(hover_x, hover_y) && r.selectable();

            if (r.kind == SettingsRow::Kind::Expand) {
                const Color bg = on ? kSurfaceFocus : hov ? kSurfaceHover : kRail;
                ui.fill_round(box.x, box.y, box.w, box.h, 5, bg);
                ui.frame_round(box.x, box.y, box.w, box.h, 5, 1, on ? kBorderFocus : kBorderSubtle);
                if (on) ui.fill_round(box.x + 1, box.y + 3, 2, box.h - 6, 1, kAccent);
                const char* arrow = r.expanded ? "v" : ">";
                ui.text(box.x + 10, box.y + 5, arrow, on ? kAccent : kTextMuted);
                float exp_right = box.right() - 10;
                if (!r.value.empty()) {
                    ui.text_right(exp_right, box.y + 5, r.value, kTextMuted);
                    exp_right -= gt3r::Ui::text_width(r.value) + 8;
                }
                const float exp_max = std::max(0.0f, exp_right - (box.x + 22));
                ui.text(box.x + 22, box.y + 5, gt3r::Ui::clip(r.label, exp_max), on ? kTextPrimary : kTextSecondary);
                places_.push_back({box, {}, {}, {}, i});
                continue;
            }

            if (r.kind != SettingsRow::Kind::Info) {
                const Color bg = on ? kSurfaceFocus : hov ? kSurfaceHover : r.enabled ? kSurface : kSurfaceMuted;
                ui.fill_round(box.x, box.y, box.w, box.h, 5, bg);
                if (on) {
                    ui.frame_round(box.x, box.y, box.w, box.h, 5, 1, kBorderFocus);
                    ui.fill_round(box.x + 1, box.y + 3, 2, box.h - 6, 1, kAccent);
                } else if (hov) {
                    ui.frame_round(box.x, box.y, box.w, box.h, 5, 1, kBorderSubtle);
                } else if (r.enabled) {
                    ui.frame_round(box.x, box.y, box.w, box.h, 5, 1, kBorderHair);
                }
            }

            const Color label_col = on ? kTextPrimary
                                  : r.kind == SettingsRow::Kind::Info ? kTextMuted
                                  : r.enabled ? kTextPrimary
                                              : kTextMuted;
            const Color value_col = r.bad ? kCoral
                                  : on ? kTextPrimary
                                  : r.kind == SettingsRow::Kind::Info ? kTextSecondary
                                  : r.enabled ? kTextSecondary
                                              : kTextMuted;

            Place p{box, {}, {}, {}, i};
            float right = box.right() - 10;
            const float text_y = box.y + 5;
            const float label_w = gt3r::Ui::text_width(r.label);
            float room = std::max(44.0f, right - box.x - 14 - label_w - 22);

            if (r.kind == SettingsRow::Kind::Toggle) {
                const float sw = 28.0f, sh = 12.0f;
                const float sx = right - sw;
                const float sy = std::floor(box.y + (box.h - sh) * 0.5f);
                const Color track = !r.enabled ? kSurfaceMuted : r.on ? kEmeraldTrack : kSlateTrack;
                ui.fill_round(sx, sy, sw, sh, sh * 0.5f, track);
                ui.frame_round(sx, sy, sw, sh, sh * 0.5f, 1,
                               !r.enabled ? kBorderHair : r.on ? Color{82, 224, 142, 140} : kBorderSubtle);
                const float kr = 4.2f;
                const float kx = r.on ? (sx + sw - 6.0f) : (sx + 6.0f);
                ui.fill_circle(kx, sy + sh * 0.5f, kr, r.enabled ? kTextPrimary : kTextMuted);
                right = sx - 8;
                if (!r.value.empty()) {
                    const std::string val = gt3r::Ui::elide(r.value, std::max(36.0f, room - sw - 12));
                    ui.text_right(right, text_y, val, r.on && r.enabled ? kTextPrimary : kTextMuted);
                    right -= gt3r::Ui::text_width(val) + 8;
                }
            } else if (r.kind == SettingsRow::Kind::Slider) {
                const float tw = 108.0f;
                p.track = {right - tw, box.y, tw, box.h};
                const float cy = box.y + box.h * 0.5f;
                const float th = 3.5f;
                ui.fill_round(p.track.x, cy - th * 0.5f, tw, th, th * 0.5f, kSlateTrack);
                const Color fill_c = !r.enabled ? kTextMuted : on ? kAccent : kAccentMuted;
                ui.fill_round(p.track.x, cy - th * 0.5f, std::max(th, tw * std::clamp(r.fraction, 0.0f, 1.0f)), th, th * 0.5f, fill_c);
                const float kx = p.track.x + tw * std::clamp(r.fraction, 0.0f, 1.0f);
                if (on && r.enabled) ui.fill_circle(kx, cy, 7.0f, Color{255, 196, 40, 48});
                ui.fill_circle(kx, cy, 4.2f, r.enabled ? kTextPrimary : kTextMuted);
                right = p.track.x - 10;
                const std::string val = gt3r::Ui::elide(r.value, std::max(40.0f, room - tw - 12));
                ui.text_right(right, text_y, val, value_col);
                right -= gt3r::Ui::text_width(val) + 8;
            } else if (r.kind == SettingsRow::Kind::Choice) {
                const bool show_arrows = r.enabled && (on || hov);
                if (show_arrows) {
                    ui.text_right(right, text_y, ">", on ? kAccent : kTextSecondary);
                    p.forward = {right - 16, box.y, box.right() - right + 16, box.h};
                    right -= 12;
                }
                const std::string val = gt3r::Ui::elide(r.value, room);
                ui.text_right(right, text_y, val, value_col);
                float left = right - gt3r::Ui::text_width(val);
                if (show_arrows) {
                    ui.text_right(left - 5, text_y, "<", on ? kAccent : kTextSecondary);
                    p.back = {left - 22, box.y, 22, box.h};
                    left -= 16;
                }
                right = left - 6;
            } else if (r.kind == SettingsRow::Kind::Action) {
                if (r.enabled) {
                    ui.text_right(right, text_y, ">", on ? kAccent : kTextMuted);
                    right -= 12;
                }
                if (!r.value.empty()) {
                    const std::string val = gt3r::Ui::elide(r.value, std::max(40.0f, room - 12));
                    ui.text_right(right, text_y, val, value_col);
                    right -= gt3r::Ui::text_width(val) + 8;
                }
            } else { // Info
                if (!r.value.empty()) {
                    const std::string val = gt3r::Ui::elide(r.value, room);
                    ui.text_right(right, text_y, val, value_col);
                    right -= gt3r::Ui::text_width(val) + 8;
                }
            }

            const float label_max = std::max(0.0f, right - (box.x + 10));
            const std::string shown_label = gt3r::Ui::clip(r.label, label_max);
            ui.text(box.x + 10, text_y, shown_label, label_col);

            // Quiet dot + clean amber text for operational tags (e.g. "ao reiniciar"), zero noisy pills.
            if (!r.tag.empty()) {
                const float tw = std::ceil(gt3r::Ui::text_width(r.tag));
                const float tx = right - tw;
                const float shown_w = gt3r::Ui::text_width(shown_label);
                if (tx > box.x + 18 + shown_w + 10) {
                    ui.fill_circle(tx - 6.0f, box.y + box.h * 0.5f, 2.2f, kAccent);
                    ui.text(tx, text_y, r.tag, kAccentMuted);
                }
            }

            places_.push_back(p);
        }

        ui.scrollbar(area, float(count) * kRow, float(scroll.first) * kRow);
    }

    std::string hint(bool pt) const {
        if (selected < 0 || selected >= int(rows.size())) return {};
        const SettingsRow& r = rows[size_t(selected)];
        std::string out;
        if (r.kind == SettingsRow::Kind::Toggle) out = pt ? "{Cross}: alternar" : "{Cross}: toggle";
        else if (r.kind == SettingsRow::Kind::Expand) out = r.expanded ? (pt ? "{Cross}: recolher" : "{Cross}: collapse") : (pt ? "{Cross}: expandir" : "{Cross}: expand");
        else if (r.change) out = r.slide ? (pt ? "{Left/Right}: ajustar" : "{Left/Right}: adjust")
                                         : (pt ? "{Left/Right}: alterar" : "{Left/Right}: change");
        if (r.press && !r.press_hint.empty()) out += (out.empty() ? "" : "  ") + ("{Cross}: " + r.press_hint);
        if (r.other && !r.other_hint.empty()) out += (out.empty() ? "" : "  ") + ("{Square}: " + r.other_hint);
        return out;
    }

    static constexpr float kRow = 22.0f;

private:
    void move(int d) {
        for (int i = selected + d; i >= 0 && i < int(rows.size()); i += d) {
            if (rows[size_t(i)].selectable()) {
                selected = i;
                break;
            }
        }
    }

    struct Place {
        gt3r::UiRect r, back, forward, track;
        int row = 0;
    };
    std::vector<Place> places_;
    gt3r::UiRect area_{};
    int shown_ = 1;
    int dragging_ = -1;
    DragScroll drag_;
};

} // namespace gt4r
