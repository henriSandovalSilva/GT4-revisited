#pragma once

// Unified AAA V4 settings UI primitives for SettingsScreen and VR settings (Wave 15.2).
// Follows gt4r_aaa_menu_mockup.html V4 and ui-ux-guard:
//   - Flat motorsport rows on the left curtain separated by 1px hairlines (zero nested cards).
//   - Single focus indicator: GT Red vertical bar (2u) + kRowFocus fill.
//   - Custom V4 controls: state-switch bar, gauge-rail slider with white vertical tick,
//     clean square (r = 2u) stepper buttons, and collapsible Advanced toggle.
//   - Strictly uses gt3r::TextScale (Tab/Body/Meta); prompts restricted to TextScale::Meta.

#include "gt4r/app/app.h"
#include "gt4r/app/drag_scroll.h"
#include "gt4r/app/page.h"
#include "gt4r/app/ui/ui_tokens.h"

#include <algorithm>
#include <cmath>
#include <functional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace gt4r {

namespace settings_detail {

// ASCII + PT-BR UTF-8 uppercase helper for Barlow Condensed display headings, tabs, and switches.
inline std::string to_upper_utf8(std::string_view s) {
    std::string out;
    out.reserve(s.size());
    for (size_t i = 0; i < s.size(); ++i) {
        const unsigned char c = static_cast<unsigned char>(s[i]);
        if (c >= 'a' && c <= 'z') {
            out.push_back(static_cast<char>(c - 'a' + 'A'));
        } else if (c == 0xC3 && i + 1 < s.size()) {
            const unsigned char n = static_cast<unsigned char>(s[i + 1]);
            // UTF-8 Latin-1 Supplement lowercase block U+00E0..U+00FE (except U+00F7 division sign).
            if (n >= 0xA0 && n <= 0xBE && n != 0xB7) {
                out.push_back(static_cast<char>(0xC3));
                out.push_back(static_cast<char>(n - 0x20));
                ++i;
            } else {
                out.push_back(static_cast<char>(c));
            }
        } else {
            out.push_back(static_cast<char>(c));
        }
    }
    return out;
}

} // namespace settings_detail

struct SettingsRow {
    enum class Kind { Heading, Toggle, Choice, Slider, Action, Expand, Info };
    Kind kind = Kind::Info;
    std::string label;
    std::string value;
    std::string desc; // 1-line practical explanation shown in the footer context-note when focused
    std::string tag;  // short operational note (e.g. "ao reiniciar"), rendered with a quiet dot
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

    const SettingsRow* focused_row() const {
        if (selected >= 0 && selected < int(rows.size())) return &rows[size_t(selected)];
        return nullptr;
    }

    std::string focused_description() const {
        if (const SettingsRow* r = focused_row()) return r->desc;
        return {};
    }

    struct Done {
        bool changed = false;
        bool above = false;
        bool pointer_focused = false;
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
                }
            } else if (m.pressed(gt3r::PadButton::Cross)) {
                press_row(r);
            } else if (m.pressed(gt3r::PadButton::Square) && r.other) {
                r.other();
                done.changed = true;
            }
        }
        if (done.changed || done.above) return done;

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
                            gt3r::UiRect{p.track.x - 6.0f, p.r.y, p.track.w + 12.0f, p.r.h}.contains(a.sx, a.sy)) {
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
                            gt3r::UiRect{p.track.x - 6.0f, p.r.y, p.track.w + 12.0f, p.r.h}.contains(a.sx, a.sy)) {
                            dragging_ = selected = p.row;
                            done.pointer_focused = true;
                            break;
                        }
                    }
                }
                if (dragging_ >= 0 && dragging_ < count) {
                    for (const Place& p : places_) {
                        if (p.row == dragging_ && rows[size_t(p.row)].slide) {
                            rows[size_t(p.row)].slide((a.x - p.track.x) / p.track.w);
                            done.changed = true;
                            done.pointer_focused = true;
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
                done.pointer_focused = true;
                if (a.kind == Pointer::Kind::Hover) break;
                SettingsRow& r = rows[size_t(p.row)];
                if (r.slide) {
                    if (gt3r::UiRect{p.track.x - 6.0f, p.r.y, p.track.w + 12.0f, p.r.h}.contains(a.x, a.y)) {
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
        using namespace ui_v4;
        area_ = area;
        shown_ = std::max(1, int(area.h / kRow));
        places_.clear();
        const int count = int(rows.size());
        scroll.first = std::clamp(scroll.first, 0, std::max(0, count - shown_));

        const float body_h = gt3r::Ui::text_scaled_height(TextScale::Body);
        const float tab_h = gt3r::Ui::text_scaled_height(TextScale::Tab);
        const float meta_h = gt3r::Ui::text_scaled_height(TextScale::Meta);
        const bool has_scroll = count > shown_;
        const float row_w = std::max(40.0f, area.w - (has_scroll ? 7.0f : 0.0f));

        // Compute one uniform stepper width across all enabled Choice rows so every '<' and '>'
        // button aligns vertically in a single crisp column (including longer values like "Automática (100%)").
        constexpr float kArrowS = 15.0f;
        constexpr float kStepperGap = 4.0f;
        constexpr float kBaseStepperW = 118.0f;
        const float max_stepper_w = std::max(kBaseStepperW, std::min(row_w * 0.50f, 154.0f));
        float stepper_col_w = kBaseStepperW;
        for (const SettingsRow& rr : rows) {
            if (rr.kind == SettingsRow::Kind::Choice && rr.enabled && rr.change) {
                const float vw = std::ceil(gt3r::Ui::text_scaled_width(rr.value, TextScale::Tab));
                const float need = vw + kArrowS * 2.0f + kStepperGap * 2.0f + 8.0f;
                stepper_col_w = std::max(stepper_col_w, std::min(need, max_stepper_w));
            }
        }

        for (int i = scroll.first; i < std::min(count, scroll.first + shown_); ++i) {
            const SettingsRow& r = rows[size_t(i)];
            const float y = std::floor(area.y + float(i - scroll.first) * kRow);

            // Group heading (.s-group-label): clean uppercase Meta in kInk3, zero card or rule noise.
            if (r.kind == SettingsRow::Kind::Heading) {
                const std::string up = settings_detail::to_upper_utf8(r.label);
                const std::string heading = gt3r::Ui::clip_scaled(up, std::max(0.0f, row_w - 14.0f), TextScale::Meta);
                const float hy = std::floor(y + kRow - meta_h - 4.0f);
                ui.text_scaled(area.x + 7.0f, hy, heading, TextScale::Meta, kInk3);
                continue;
            }

            const gt3r::UiRect box{area.x, y, row_w, kRow};
            const bool on = focused && i == selected;
            const bool hov = hover_x >= 0.0f && box.contains(hover_x, hover_y) && r.selectable();

            // Flat curtain row fill + single GT Red focus bar (zero rounded cards around rows).
            if (on) {
                ui.fill(box.x, box.y, box.w, box.h - 1.0f, kRowFocus);
                ui.fill(box.x, box.y + 4.0f, kFocusBarW, box.h - 9.0f, kGtRed);
            } else if (hov) {
                ui.fill(box.x, box.y, box.w, box.h - 1.0f, kRowHover);
            }
            ui.fill(box.x, box.bottom() - 1.0f, box.w, 1.0f, kHair1);

            const float cy = box.y + (box.h - 1.0f) * 0.5f;
            const float body_y = std::floor(cy - body_h * 0.5f);
            const float tab_y = std::floor(cy - tab_h * 0.5f);
            const float meta_y = std::floor(cy - meta_h * 0.5f);

            // Collapsible Advanced section (.adv-toggle).
            if (r.kind == SettingsRow::Kind::Expand) {
                float right = box.right() - 7.0f;
                const char* sign = r.expanded ? "-" : "+";
                ui.text_scaled_right(right, tab_y, sign, TextScale::Tab, on ? kGtRed : (hov ? kInk1 : kInk2));
                right -= std::ceil(gt3r::Ui::text_scaled_width(sign, TextScale::Tab)) + 8.0f;
                if (!r.value.empty()) {
                    const std::string meta = settings_detail::to_upper_utf8(r.value);
                    ui.text_scaled_right(right, meta_y, meta, TextScale::Meta, kInk3);
                    right -= std::ceil(gt3r::Ui::text_scaled_width(meta, TextScale::Meta)) + 8.0f;
                }
                const std::string up_lbl = settings_detail::to_upper_utf8(r.label);
                const float exp_max = std::max(0.0f, right - (box.x + 7.0f));
                ui.text_scaled(box.x + 7.0f, tab_y, gt3r::Ui::clip_scaled(up_lbl, exp_max, TextScale::Tab),
                               TextScale::Tab, (on || hov) ? kInk1 : kInk2);
                places_.push_back({box, {}, {}, {}, i});
                continue;
            }

            Place p{box, {}, {}, {}, i};
            const RowRenderCtx ctx{box, cy, tab_y, tab_h, stepper_col_w, hover_x, hover_y, on, hov};
            const float right = render_row_control(ui, r, ctx, p);

            constexpr Color kDisabledLabel{180, 192, 212, 255};
            const Color label_col = !r.enabled                        ? kDisabledLabel
                                  : r.kind == SettingsRow::Kind::Info ? kInk2
                                                                      : kInk1;
            const float label_max = std::max(0.0f, right - (box.x + 7.0f));
            const std::string shown_label = gt3r::Ui::clip_scaled(r.label, label_max, TextScale::Body);
            ui.text_scaled(box.x + 7.0f, body_y, shown_label, TextScale::Body, label_col);

            // Quiet operational note (e.g. "ao reiniciar"): small dot + Meta ink, zero pill.
            if (!r.tag.empty()) {
                const float tw = std::ceil(gt3r::Ui::text_scaled_width(r.tag, TextScale::Meta));
                const float tx = right - tw;
                const float shown_w = gt3r::Ui::text_scaled_width(shown_label, TextScale::Body);
                if (tx > box.x + 14.0f + shown_w + 8.0f) {
                    ui.fill_circle(tx - 5.0f, cy, 1.8f, kInk2);
                    ui.text_scaled(tx, meta_y, r.tag, TextScale::Meta, kInk3);
                }
            }

            places_.push_back(p);
        }

        if (has_scroll) {
            const float track_x = std::floor(area.right() - 2.0f);
            constexpr float kTrackW = 1.5f;
            const float track_h = std::max(12.0f, float(shown_) * kRow - 2.0f);
            const float thumb_h = std::max(14.0f, track_h * (float(shown_) / float(count)));
            const int max_first = std::max(1, count - shown_);
            const float frac = std::clamp(float(scroll.first) / float(max_first), 0.0f, 1.0f);
            const float thumb_y = std::floor(area.y + (track_h - thumb_h) * frac);
            ui.fill(track_x, area.y, kTrackW, track_h, Color{255, 255, 255, 16});
            ui.fill_round(track_x, thumb_y, kTrackW, thumb_h, 0.75f, Color{255, 255, 255, 72});
        }
    }

    static constexpr float kRow = 24.0f;

private:
    struct Place {
        gt3r::UiRect r, back, forward, track;
        int row = 0;
    };

    struct RowRenderCtx {
        gt3r::UiRect box;
        float cy = 0.0f;
        float tab_y = 0.0f;
        float tab_h = 0.0f;
        float stepper_w = 118.0f;
        float hover_x = -1.0f;
        float hover_y = -1.0f;
        bool on = false;
        bool hov = false;
    };

    static float render_row_control(gt3r::Ui& ui, const SettingsRow& r, const RowRenderCtx& c, Place& p) {
        using namespace ui_v4;
        constexpr Color kDisabledValue{206, 215, 230, 255};
        const Color value_col = r.bad ? kCoral : (r.enabled ? kInk1 : kDisabledValue);
        float right = c.box.right() - 7.0f;
        const float label_w = gt3r::Ui::text_scaled_width(r.label, TextScale::Body);
        const float max_ctrl_w = std::max(88.0f, c.box.w * 0.52f);
        const float room = std::min(max_ctrl_w, std::max(60.0f, right - (c.box.x + 7.0f) - std::min(label_w, c.box.w * 0.48f) - 10.0f));

        if (r.kind == SettingsRow::Kind::Toggle) {
            constexpr float kBarW = 18.0f;
            constexpr float kBarH = 3.5f;
            const float bx = right - kBarW;
            const float by = std::floor(c.cy - kBarH * 0.5f);
            ui.fill(bx, by, kBarW, kBarH, kTrackBg);
            const float half_w = kBarW * 0.5f;
            ui.fill(r.on ? (bx + half_w) : bx, by, half_w, kBarH, (!r.enabled || !r.on) ? kInk3 : kGtRed);
            right = bx - 5.0f;
            if (!r.value.empty()) {
                const std::string up_val = settings_detail::to_upper_utf8(r.value);
                const std::string val = gt3r::Ui::elide_scaled(up_val, std::max(34.0f, room - kBarW - 6.0f), TextScale::Tab);
                ui.text_scaled_right(right, c.tab_y, val, TextScale::Tab, (!r.enabled || !r.on) ? kInk3 : kInk1);
                right -= std::ceil(gt3r::Ui::text_scaled_width(val, TextScale::Tab)) + 6.0f;
            }
            return right;
        }

        if (r.kind == SettingsRow::Kind::Slider) {
            constexpr float kTrackW = 84.0f;
            constexpr float kRailH = 3.5f;
            constexpr float kTickW = 1.5f;
            constexpr float kTickH = 7.5f;
            p.track = {right - kTrackW, c.box.y, kTrackW, c.box.h};
            const float ry = std::floor(c.cy - kRailH * 0.5f);
            const float frac = std::clamp(r.fraction, 0.0f, 1.0f);
            ui.fill(p.track.x, ry, kTrackW, kRailH, kTrackBg);
            if (frac > 0.0f) {
                ui.fill(p.track.x, ry, std::max(1.5f, kTrackW * frac), kRailH, !r.enabled ? kInk3 : (c.on ? kGtRed : kInk1));
            }
            const float tx = std::floor(p.track.x + kTrackW * frac - kTickW * 0.5f);
            ui.fill(tx, std::floor(c.cy - kTickH * 0.5f), kTickW, kTickH, r.enabled ? kWhite : kInk3);
            right = p.track.x - 7.0f;
            const std::string val = gt3r::Ui::elide_scaled(r.value, std::max(34.0f, room - kTrackW - 8.0f), TextScale::Tab);
            ui.text_scaled_right(right, c.tab_y, val, TextScale::Tab, value_col);
            return right - std::ceil(gt3r::Ui::text_scaled_width(val, TextScale::Tab)) - 6.0f;
        }

        if (r.kind == SettingsRow::Kind::Choice) {
            if (r.enabled && r.change) {
                constexpr float kArrowS = 15.0f;
                constexpr float kGap = 4.0f;
                const float ay = std::floor(c.cy - kArrowS * 0.5f);
                const float stepper_w = std::min(c.stepper_w, std::max(72.0f, c.box.w - 84.0f));
                const float sx = right - stepper_w;

                p.back = {sx, ay, kArrowS, kArrowS};
                p.forward = {right - kArrowS, ay, kArrowS, kArrowS};
                const bool hov_back = c.hover_x >= 0.0f && p.back.contains(c.hover_x, c.hover_y);
                const bool hov_fwd = c.hover_x >= 0.0f && p.forward.contains(c.hover_x, c.hover_y);

                auto draw_arrow = [&](const gt3r::UiRect& ar, const char* sym, bool ahov) {
                    ui.fill_round(ar.x, ar.y, ar.w, ar.h, kRadius, ahov ? kTrackBg : kRowHover);
                    ui.frame_round(ar.x, ar.y, ar.w, ar.h, kRadius, 1.0f, ahov ? kHair3 : kHair2);
                    ui.text_scaled_center_in(ar.x, ar.w, std::floor(ar.y + (ar.h - c.tab_h) * 0.5f), sym,
                                             TextScale::Tab, ahov ? kInk1 : kInk2);
                };
                draw_arrow(p.back, "<", hov_back);
                draw_arrow(p.forward, ">", hov_fwd);

                const float vx = p.back.right() + kGap;
                const float vw = std::max(20.0f, p.forward.x - kGap - vx);
                ui.text_scaled_center_in(vx, vw, c.tab_y, gt3r::Ui::elide_scaled(r.value, vw, TextScale::Tab), TextScale::Tab, value_col);
                return sx - 6.0f;
            }
            const std::string val = gt3r::Ui::elide_scaled(r.value, room, TextScale::Tab);
            ui.text_scaled_right(right, c.tab_y, val, TextScale::Tab, value_col);
            return right - std::ceil(gt3r::Ui::text_scaled_width(val, TextScale::Tab)) - 6.0f;
        }

        if (r.kind == SettingsRow::Kind::Action) {
            if (r.enabled) {
                ui.text_scaled_right(right, c.tab_y, ">", TextScale::Tab, c.on ? kGtRed : (c.hov ? kInk1 : kInk3));
                right -= std::ceil(gt3r::Ui::text_scaled_width(">", TextScale::Tab)) + 6.0f;
            }
            if (!r.value.empty()) {
                const std::string val = gt3r::Ui::elide_scaled(r.value, std::max(40.0f, room - 10.0f), TextScale::Tab);
                const Color act_col = r.bad ? kCoral : (!r.enabled ? kInk3 : (c.on ? kInk1 : kInk2));
                ui.text_scaled_right(right, c.tab_y, val, TextScale::Tab, act_col);
                right -= std::ceil(gt3r::Ui::text_scaled_width(val, TextScale::Tab)) + 6.0f;
            }
            return right;
        }

        // Info
        if (!r.value.empty()) {
            const std::string val = gt3r::Ui::elide_scaled(r.value, room, TextScale::Tab);
            ui.text_scaled_right(right, c.tab_y, val, TextScale::Tab, r.bad ? kCoral : kInk1);
            right -= std::ceil(gt3r::Ui::text_scaled_width(val, TextScale::Tab)) + 6.0f;
        }
        return right;
    }

    void move(int d) {
        for (int i = selected + d; i >= 0 && i < int(rows.size()); i += d) {
            if (rows[size_t(i)].selectable()) {
                selected = i;
                break;
            }
        }
    }
    std::vector<Place> places_;
    gt3r::UiRect area_{};
    int shown_ = 1;
    int dragging_ = -1;
    DragScroll drag_;
};

} // namespace gt4r
