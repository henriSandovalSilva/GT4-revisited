#pragma once

// Real car specifications extracted from ModCarDef + SpecDb (ENGINE, CHASSIS, DRIVETRAIN, GENERIC_CAR).
// Operational truth (ui-ux-guard): every metric is std::optional and stays std::nullopt when unknown
// or absent in the database. Never fabricates 0 or synthetic values.

#include "gt4r/base/types.h"

#include <optional>
#include <string>

namespace gt4r::db {
class SpecDb;
}

namespace gt4r {

struct CarSpecs {
    std::optional<int> power_ps;            // metric horsepower (cv / PS), nullopt when unknown
    std::optional<int> power_hp;            // mechanical horsepower (HP), nullopt when unknown
    std::optional<int> torque_nm;           // peak torque in N*m, nullopt when unknown
    std::optional<int> weight_kg;           // curb/race weight in kg, nullopt when unknown
    std::optional<float> kg_per_ps;         // weight_kg / power_ps; nullopt unless both are real and > 0
    std::optional<std::string> drivetrain;  // "FR", "FF", "4WD", "MR", "RR"; nullopt when unknown
    std::optional<int> year;                // model year; nullopt when absent/0
    std::optional<int> category;            // GENERIC_CAR category: 0 normal, 1 racing, 2 tuning, 3 concept
    std::optional<std::string> aspiration;  // e.g. "NA", "Turbo" (omits "-" / "----")
    std::optional<std::string> layout;      // engine layout text if real
    std::optional<std::string> displacement;
    bool is_mod = false;
    bool is_electric = false;

    // Formatted display strings (returns "—" when metric is unavailable, never "0").
    std::string power_value(bool pt) const;     // "785" (cv in PT-BR, hp in EN) or "—"
    const char* power_unit(bool pt) const { return pt ? "cv" : "hp"; }
    std::string power_text(bool pt) const;      // "785 cv" / "774 hp" or "—"
    std::string weight_value() const;           // "605" or "—"
    std::string weight_text() const;            // "605 kg" or "—"
    std::string drivetrain_text() const;        // "MR" or "—"
    std::string ratio_text(bool pt) const;      // "0,77 kg/cv" / "0.78 kg/hp" or "—"
    std::string category_label(bool pt) const;  // empty if category unknown

    // Normalized 0..1 bar fractions for Selector performance bars (nullopt when underlying metric is absent).
    std::optional<float> power_bar_fraction() const;
    std::optional<float> lightness_bar_fraction() const; // higher = lighter car
    std::optional<float> ratio_bar_fraction() const;     // higher = better power-to-weight
};

// Reads real specifications for `car_label` from `ModCarDef` (if mod) and `SpecDb` tables.
// Safe to call with null `db` or unknown `car_label` (returns all-nullopt CarSpecs).
CarSpecs read_car_specs(db::SpecDb* db, const std::string& car_label);

} // namespace gt4r
