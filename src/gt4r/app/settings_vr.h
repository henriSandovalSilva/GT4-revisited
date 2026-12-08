#pragma once

// Settings > VR & Display in a VR headset's build (settings_vr.cpp): curated VR profile cards at the top,
// everyday HUD & Comfort controls in the primary list, and technical graphics/hardware knobs under Advanced.

#include "gt4r/app/app.h"
#include "gt4r/app/ui/settings_ui.h"

#include <string>
#include <vector>

namespace gt4r {

struct VrProfileCard {
    std::string title;    // "Ultra", "Alto", "Performance", "Personalizado"
    std::string headline; // "72 Hz", "90 Hz"
    std::string spec;     // "115% · 4x MSAA"
    std::string desc;     // 1-line contextual explanation for the bottom strip
    bool active = false;
};

struct VrProfileState {
    bool vr_active = false;
    bool needs_restart = false;
    int active_index = -1; // 0..2 preset, 3 custom
    std::string status_chip; // live measured readout for header, e.g. "72 Hz · 4x MSAA"
    std::vector<VrProfileCard> cards;
};

#if GT3R_XR
VrProfileState vr_profile_state(App& app, bool pt);
void vr_apply_profile(App& app, int index);
std::string vr_active_profile_label(App& app, bool pt);
void vr_display_rows(App& app, SettingsList& primary, SettingsList& advanced);
#else
inline VrProfileState vr_profile_state(App&, bool) { return {}; }
inline void vr_apply_profile(App&, int) {}
inline std::string vr_active_profile_label(App&, bool) { return {}; }
inline void vr_display_rows(App&, SettingsList&, SettingsList&) {}
#endif

} // namespace gt4r
