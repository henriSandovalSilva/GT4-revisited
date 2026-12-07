#pragma once

// Binary glTF 2.0 (.glb) course loader for custom tracks (docs/MOD_TRACKS.md).
//
// Splits a Blender-exported or AC-converted .glb into:
// - visual scenery (spatially batched by ~120 m XZ sector and material for compact frustum
//   culling and low draw-call counts on Quest 3),
// - optional sky dome (SKY_* nodes, or a procedural gradient dome from ModCourseDef),
// - GT4 Runway collision road (COL_* meshes with KD-tree + clusters),
// - GT4 wall chains (WALL_* meshes, indexed per road triangle for sim::Walls),
// - start grid places (START_0..5) and lap checkpoints (CP_0..N),
// - synthetic Env0 block and SunParams built from the track's .ini [environment].

#include "gt4r/base/types.h"
#include "gt4r/formats/course/ai_line.h"
#include "gt4r/formats/course/runway.h"
#include "gt4r/formats/db/mod_courses.h"

#include "race/sun_glare.h"
#include "scene/model.h"

#include <optional>
#include <string>

namespace gt4r::course {

struct GltfCourse {
    gt3r::scene::Model scenery;
    gt3r::scene::Model sky;
    Runway road;
    Bytes env0;
    gt3r::race::SunParams env;
    std::optional<AiData> ai_data; // optional AI driving line from AI_LINE* nodes in the .glb
};

// Synthesizes a valid Env0 section (0x1800 bytes) from `def`'s [environment] fields, with
// glow filter disabled (Quest 3 performance).
Bytes make_synthetic_env0(const db::ModCourseDef& def);

// Loads a custom course from binary glTF bytes + its ModCourseDef. Throws FormatError on
// invalid GLB or missing road geometry.
GltfCourse load_gltf_course(ByteSpan glb_bytes, const db::ModCourseDef& def, const std::string& name);

} // namespace gt4r::course
