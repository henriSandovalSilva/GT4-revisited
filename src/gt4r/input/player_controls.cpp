#include "gt4r/input/player_controls.h"

#include "base/config.h"
#include "input/touch_controls.h"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <optional>
#include <string_view>

namespace gt4r::input {

using gt3r::PadAxis;
using gt3r::PadButton;
using gt3r::PadState;

WheelSettings WheelSettings::load(const gt3r::IniDocument& ini) {
    WheelSettings w;
    if (const auto v = ini.get("wheel", "kind")) w.wheel = *v == "driving_force" || *v == "gt_force" ? 2 : 3;
    if (const auto v = ini.get("wheel", "rotation"))
        if (const float r = float(std::atof(v->c_str())); r > 0) w.rotation = std::clamp(r, 90.0f, 1440.0f);
    return w;
}

void WheelSettings::save(gt3r::IniDocument& ini) const {
    ini.set("wheel", "kind", wheel == 2 ? "driving_force" : "driving_force_pro");
    ini.set("wheel", "rotation", std::to_string(int(std::lround(rotation))));
}

std::string engine_word(std::string_view word) { return word == "original" ? "gt3" : std::string(word); }
std::string our_word(std::string_view engine) { return engine == "gt3" ? "original" : std::string(engine); }

void translate_config(gt3r::IniDocument& ini) {
    constexpr std::pair<const char*, const char*> kWords[] = {{"player1", "race"}, {"player1", "rumble"}, {"player2", "race"}, {"player2", "rumble"}, {"ffb", "wheel_mode"}};
    for (const auto& [section, key] : kWords)
        if (const auto v = ini.get(section, key); v && *v == "original") ini.set(section, key, engine_word(*v));
}

void save_config(const gt3r::InputManager& input, gt3r::IniDocument& ini) {
    input.save(ini);
    constexpr std::pair<const char*, const char*> kWords[] = {{"player1", "race"}, {"player1", "rumble"}, {"player2", "race"}, {"player2", "rumble"}, {"ffb", "wheel_mode"}};
    for (const auto& [section, key] : kWords)
        if (const auto v = ini.get(section, key)) ini.set(section, key, our_word(*v));
}

void register_extra_controls() {
    gt3r::clear_extra_controls();
    gt3r::name_extra_control(kNitrousControl, "Nitrous");
    gt3r::add_extra_control_default(kNitrousControl, "wheel", true, "joy.button6");
}

bool nitrous_held(const gt3r::InputManager& input, int player) {
    return input.race_pad(player).extra_down(kNitrousControl) || input.pad(player).extra_down(kNitrousControl);
}

namespace {

// The race pad's control that does what an action does (modern_input); nullopt: none does.
std::optional<gt3r::PadTarget> race_target(ButtonAction a) {
    gt3r::PadTarget t;
    t.kind = gt3r::PadTarget::Kind::Button;
    switch (a) {
    case ButtonAction::SteerLeft: t.button = PadButton::Left; break;
    case ButtonAction::SteerRight: t.button = PadButton::Right; break;
    case ButtonAction::ShiftDown: t.button = PadButton::L2; break;
    case ButtonAction::ShiftUp: t.button = PadButton::R2; break;
    case ButtonAction::Accel: t.button = PadButton::Cross; break;
    case ButtonAction::Brake: t.button = PadButton::Square; break;
    case ButtonAction::SideBrake: t.button = PadButton::Circle; break;
    case ButtonAction::ReverseGear: t.button = PadButton::Triangle; break;
    case ButtonAction::Special: t.button = PadButton::Down; break;
    case ButtonAction::PlayView: t.button = PadButton::R1; break;
    case ButtonAction::BackView: t.button = PadButton::L1; break;
    case ButtonAction::Ghost: t.button = PadButton::Up; break;
    case ButtonAction::Pause: t.button = PadButton::Start; break;
    default: return std::nullopt;
    }
    return t;
}
std::optional<gt3r::PadTarget> race_target(AxisAction a, gt3r::InputSource::Half half) {
    switch (a) {
    case AxisAction::Steer: {
        gt3r::PadTarget t;
        t.kind = gt3r::PadTarget::Kind::Axis, t.axis = PadAxis::LX, t.half = half;
        return t;
    }
    case AxisAction::ShiftDown: return race_target(ButtonAction::ShiftDown);
    case AxisAction::ShiftUp: return race_target(ButtonAction::ShiftUp);
    case AxisAction::Accel: return race_target(ButtonAction::Accel);
    case AxisAction::Brake: return race_target(ButtonAction::Brake);
    case AxisAction::SideBrake: return race_target(ButtonAction::SideBrake);
    case AxisAction::ReverseGear: return race_target(ButtonAction::ReverseGear);
    default: return std::nullopt;
    }
}

// The settings' names of the pad's buttons and sticks (button_names, axis_names).
std::string_view settings_name(PadButton b) {
    switch (b) {
    case PadButton::Left: return "LEFT";
    case PadButton::Right: return "RIGHT";
    case PadButton::Up: return "UP";
    case PadButton::Down: return "DOWN";
    case PadButton::Triangle: return "TRIANGLE";
    case PadButton::Circle: return "CIRCLE";
    case PadButton::Cross: return "CROSS";
    case PadButton::Square: return "SQUARE";
    case PadButton::L1: return "L1";
    case PadButton::R1: return "R1";
    case PadButton::L2: return "L2";
    case PadButton::R2: return "R2";
    case PadButton::L3: return "L3";
    case PadButton::R3: return "R3";
    case PadButton::Start: return "START";
    case PadButton::Select: return "SELECT";
    default: return "";
    }
}
std::string settings_name(PadAxis a, gt3r::InputSource::Half half) {
    std::string n = a == PadAxis::LX ? "LX" : a == PadAxis::LY ? "LY" : a == PadAxis::RX ? "RX" : "RY";
    if (half != gt3r::InputSource::Half::Full) n += half == gt3r::InputSource::Half::Negative ? "F" : "L"; // (F left or up)
    return n;
}

// The keys the player's button configuration of a device gives an action, pressed on the port.
void press_keys(GamePort& port, const PortConfig& config, Device d, ButtonAction action) {
    const std::span<const std::string_view> names = button_names(d);
    for (const std::string& key : keys_with(config.of(d), d, action))
        for (size_t i = 0; i < names.size(); ++i)
            if (names[i] == key)
                if (const int bit = button_bit(d, i); bit > 0) port.set(bit);
}

} // namespace

std::vector<gt3r::Binding> original_race_copy(const gt3r::Binding& menu) {
    using Half = gt3r::InputSource::Half;
    static const DeviceConfig original = default_config(Device::DualShock2);
    const gt3r::PadTarget& t = menu.target;
    const auto as = [&menu](const gt3r::PadTarget& to) {
        gt3r::Binding b = menu;
        b.target = to;
        return b;
    };
    if (t.kind == gt3r::PadTarget::Kind::Button) {
        if (t.button == PadButton::Start) return {menu}; // (the pause is the port's menu button, whatever the configuration)
        const auto to = race_target(ButtonAction(get_button(original, Device::DualShock2, settings_name(t.button))));
        if (!to) return {};
        return {as(*to)};
    }
    if (t.kind != gt3r::PadTarget::Kind::Axis) return {menu};
    const auto axis = [&](Half half) { return AxisAction(get_axis(original, Device::DualShock2, settings_name(t.axis, half))); };
    std::vector<gt3r::Binding> out;
    if (t.half != Half::Full) {
        // A key or a half of a stick on a half: what that half does, else the whole axis' action that way.
        AxisAction a = axis(t.half);
        if (a == AxisAction::None) a = axis(Half::Full);
        if (const auto to = race_target(a, t.half)) out.push_back(as(*to));
        return out;
    }
    // A whole stick: its own action, and each half's on that half of it.
    if (const auto to = race_target(axis(Half::Full), Half::Full)) out.push_back(as(*to));
    for (const Half half : {Half::Negative, Half::Positive})
        if (const auto to = race_target(axis(half), half)) {
            gt3r::Binding b = as(*to);
            if (b.source.half == Half::Full) b.source.half = half;
            out.push_back(b);
        }
    return out;
}

void register_original_race_copy() { gt3r::set_menu_race_copy(original_race_copy); }

bool take_touch_camera(const gt3r::TouchControls& controls, gt3r::PadState& pad) {
    if (controls.layout() != gt3r::TouchLayout::Driving) return false;
    const auto& w = controls.widgets();
    if (std::none_of(w.begin(), w.end(), [](const gt3r::TouchControls::Widget& c) { return c.active && std::string_view(c.key) == "drive.camera"; }))
        return false;
    pad.buttons &= u16(~(1u << unsigned(PadButton::R1)));
    pad.pressure[size_t(PadButton::R1)] = 0;
    return true;
}

bool console_layout(const gt3r::InputManager& input, int player) { return input.race_uses_menu_pad(player); }

GamePort pad_port(const PadState& menu, const PadState& race) {
    GamePort port;
    port.pad = GamePort::Pad::DualShock; // (a pad without a DualShock 2's pressures: its buttons are pressed or not)
    port.buttons = u64(menu.buttons) << kPadSelect;
    for (PadAxis a : {PadAxis::LX, PadAxis::LY, PadAxis::RX, PadAxis::RY}) {
        const size_t at = a == PadAxis::RX ? 0 : a == PadAxis::RY ? 1 : a == PadAxis::LX ? 2 : 3;
        const PadState& from = a == PadAxis::LX ? race : menu; // (the steering's dead zone and curve are the race's)
        port.axis[at] = from.axis(a);
        port.fine[at] = from.axis_fine(a);
    }
    port.make_halves();
    // Ours: a half over the whole of a byte (0 .. 255, not the console's 0 .. 127), so a stick pushed fully reaches the full
    // pedal. The program reads a half through the pressures' table, where 127 is half the travel.
    for (size_t i = 16; i < 24; ++i) port.axis[i] = s16((port.axis[i] * 255 + 63) / 127);
    // A button pressed part way (an analog source on it: a trigger, a stick, a pedal) is its travel; pressed fully, the button.
    constexpr PadButton kTravel[12] = {PadButton::Left,  PadButton::Right, PadButton::Up, PadButton::Down, PadButton::Triangle, PadButton::Circle,
                                       PadButton::Cross, PadButton::Square, PadButton::L1, PadButton::R1,  PadButton::L2,       PadButton::R2};
    for (size_t i = 0; i < 12; ++i)
        if (menu.down(kTravel[i]) && menu.press(kTravel[i]) < 255) port.travel[i] = float(menu.press(kTravel[i])) / 255.0f;
    return port;
}

GamePort wheel_port(const PadState& menu, const PadState& race, const WheelSettings& wheel) {
    GamePort port;
    port.wheel = wheel.wheel;
    port.axis[24] = wheel_axis(wheel.wheel, race.axis_fine(PadAxis::LX), wheel.rotation);
    port.axis[25] = race.down(PadButton::Cross) ? race.press(PadButton::Cross) : 0;
    port.axis[26] = race.down(PadButton::Square) ? race.press(PadButton::Square) : 0;
    // (Cross and Square are the pedals; the two paddles are the wheel layout's L1 and R1)
    constexpr std::pair<PadButton, int> kButtons[] = {
        {PadButton::Left, kWheelLeft}, {PadButton::Right, kWheelRight}, {PadButton::Up, kWheelUp}, {PadButton::Down, kWheelDown}, {PadButton::Triangle, kWheelTriangle},
        {PadButton::Circle, kWheelCircle}, {PadButton::L1, kWheelL}, {PadButton::R1, kWheelR}, {PadButton::L3, kWheelL3}, {PadButton::R3, kWheelR3}, {PadButton::Start, kWheelStart}};
    for (const auto& [button, bit] : kButtons)
        if (race.down(button)) port.set(bit);
    // (a lever: the Driving Force Pro's, or the Driving Force's lower paddles)
    if (race.down(PadButton::R2)) port.set(wheel.wheel == 3 ? kWheelShiftUp : kWheelR2);
    if (race.down(PadButton::L2)) port.set(wheel.wheel == 3 ? kWheelShiftDown : kWheelL2);
    if (menu.down(PadButton::Select)) port.set(kWheelSelect);
    return port;
}

RaceInput modern_input(const PadState& menu, const PadState& race) {
    RaceInput in;
    const auto axis = [](u8 pressure) { return s32(pressure) * 32767 / 255; };
    if (race.down(PadButton::Left)) press(in, ButtonAction::SteerLeft);
    if (race.down(PadButton::Right)) press(in, ButtonAction::SteerRight);
    if (in.frame.steer == 0) move(in, 2, AxisAction::Steer, s32(std::lround(std::clamp(race.axis_fine(PadAxis::LX), -1.0f, 1.0f) * 32767.0f)));
    if (race.down(PadButton::Cross)) move(in, 2, AxisAction::Accel, axis(race.press(PadButton::Cross)));
    if (race.down(PadButton::Square)) move(in, 2, AxisAction::Brake, axis(race.press(PadButton::Square)));
    if (race.down(PadButton::Circle)) press(in, ButtonAction::SideBrake);
    if (race.down(PadButton::Triangle)) {
        if (const u8 p = race.press(PadButton::Triangle); p < 255) move(in, 2, AxisAction::ReverseGear, axis(p));
        else press(in, ButtonAction::ReverseGear);
    }
    if (race.down(PadButton::R2)) press(in, ButtonAction::ShiftUp);
    if (race.down(PadButton::L2)) press(in, ButtonAction::ShiftDown);
    if (race.down(PadButton::R1)) press(in, ButtonAction::PlayView);
    if (race.down(PadButton::L1)) press(in, ButtonAction::BackView);
    if (race.down(PadButton::Up)) press(in, ButtonAction::Ghost);
    // The nitrous: the direction buttons' Down or the left stick pressed (menu R1 / VR right grip cycles HUD presets).
    if (race.down(PadButton::Down) || menu.down(PadButton::L3)) press(in, ButtonAction::Special);
    if (menu.down(PadButton::Select)) press(in, ButtonAction::PlayView);
    if (race.down(PadButton::Start)) press(in, ButtonAction::Pause);
    in.stick = {race.axis_fine(PadAxis::LX), -race.axis_fine(PadAxis::LY), race.axis_fine(PadAxis::RX), -race.axis_fine(PadAxis::RY)};
    return in;
}

RaceInput read_player(const gt3r::InputManager& input, int player, const WheelSettings& wheel, Mode mode) {
    const PortConfig config; // (the game's own assignments; a saved game's are not read)
    const PadState &menu = input.pad(player), &race = input.race_pad(player);
    const bool nitrous = nitrous_held(input, player);
    if (input.wheel_steering(player)) {
        GamePort port = wheel_port(menu, race, wheel);
        if (nitrous) press_keys(port, config, wheel.wheel == 2 ? Device::Jaguar : Device::Cheetah, ButtonAction::Special);
        return read_port(port, config, mode);
    }
    if (console_layout(input, player)) {
        GamePort port = pad_port(menu, race);
        if (nitrous) press_keys(port, config, Device::DualShock2, ButtonAction::Special);
        return read_port(port, config, mode);
    }
    if (mode == Mode::Watch) return {};
    RaceInput in = modern_input(menu, race);
    if (nitrous) press(in, ButtonAction::Special);
    if (mode == Mode::DriveNoDirections && (in.frame.flags & 1) == 0) in.frame.steer = 0;
    return in;
}

} // namespace gt4r::input
