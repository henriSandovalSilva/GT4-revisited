#pragma once

// A course's file for the computer drivers, crs/<name>.ad (docs/formats/course.md "The drivers'
// file"): the driving lines and the driver parameter sets. The lines' points are in the
// simulation's frame (x, y across the ground, the course's z = -y), as the file has them; what the
// race adds to them when it loads them (heights, distances, slopes) is the drivers' (sim/ai).

#include "gt4r/base/types.h"

#include <array>
#include <optional>
#include <span>
#include <string_view>
#include <vector>

namespace gt4r::course {

struct Runway;

using gt3r::s8;

// One sample of a custom track's driving line in course world / glTF coordinates (+Y up, metres).
struct AiSample {
    float x = 0, y = 0, z = 0; // world position (metres)
    float left_w = 3.5f;       // drivable width to the left of the line (metres, >= 0)
    float right_w = 3.5f;      // drivable width to the right of the line (metres, >= 0)
    float speed_mps = 0.0f;    // optional reference speed (m/s; 0 = curvature-driven)
};

struct AiLinePoint {
    u8 kind = 0;          // the stretch from this point: 0 straight, 1 an arc of `radius`
    s8 brake_adjust = 0;  // the braking distance's adjustment (percent)
    s8 speed_adjust = 0;  // the arc's speed adjustment (km/h); -128: the point is passed over
    float x = 0, y = 0;   // simulation frame (metres)
    float radius = 0;     // the arc's signed radius (metres; 0 on a straight)
    float heading = 0;    // radians: the direction (-sin h, cos h) in (x, y)
    u16 segment = 0xFFFF; // the road segment as the file has it (0xFFFF: none)
};

struct AiData {
    static constexpr int kLines = 8;     // the race's line numbers 0..7 (0 is never used)
    static constexpr int kClasses = 4;   // driver sets: one per driveline class
    static constexpr size_t kSetSize = 0x80;
    using Set = std::array<u8, kSetSize>;

    enum class Format { Floats, Fixed }; // "ADLN" with 0x40-byte points; the older 0x28-byte fixed point
    Format format = Format::Floats;
    std::array<std::vector<AiLinePoint>, kLines> lines; // by the race's line number
    std::array<std::optional<Set>, kClasses> sets;      // slots 2..5

    // The file's table of 32 section offsets, slot 1 the lines.
    static bool looks_like(ByteSpan file);
    // Throws FormatError.
    static AiData parse(ByteSpan file);

    // Builds AiData (main line 6 + optional left/right passing lines 2/1) from world-space (+Y up)
    // samples in forward lap order. When `road` is provided, aligns the loop to start right after
    // CP_0 with strictly increasing course distance. Returns nullopt if fewer than 4 valid points.
    static std::optional<AiData> from_samples(std::span<const AiSample> samples, const Runway* road = nullptr);

    // Parses an ai_line.csv file (`x,y,z[,left_w[,right_w[,speed_mps]]]`) into AiData.
    // Returns nullopt if fewer than 4 valid points.
    static std::optional<AiData> from_csv(std::string_view csv, const Runway* road = nullptr);
};

} // namespace gt4r::course
