#pragma once

// Configurable UI language for the app's settings screens ([ui] language in config.ini).
// Default is Brazilian Portuguese ("pt-br"); "en" switches all labels, tabs and hints to English immediately.

#include "base/config.h"

#include <string>

namespace gt4r {

enum class UiLang { PtBr, En };

inline UiLang ui_lang(const gt3r::IniDocument& cfg) {
    const std::string v = gt3r::to_lower(cfg.get("ui", "language").value_or("pt-br"));
    return (v == "en" || v == "english" || v == "en-us") ? UiLang::En : UiLang::PtBr;
}

inline bool ui_pt(const gt3r::IniDocument& cfg) { return ui_lang(cfg) == UiLang::PtBr; }

inline const char* tr(bool pt, const char* pt_br, const char* en) { return pt ? pt_br : en; }

} // namespace gt4r
