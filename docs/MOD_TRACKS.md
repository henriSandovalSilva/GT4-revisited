# Custom Tracks (Mod Courses)

GT4 Revisited loads custom circuits natively from a mod folder using a small `.ini` definition paired with a binary glTF 2.0 (`.glb`) exported from Blender. Custom tracks run on GT4's real physics simulation (surface grip, curbs, grass, gravel, pit lane, walls, lap timing, and VR rendering) without modifying `GT4.VOL`.

## Directory Layout

Place each custom track inside any enabled mod under `<user data>/mods/<mod-id>/`:

```text
mods/
  spa_francorchamps/
    mod.ini
    courses/
      spa_francorchamps.ini
      spa_francorchamps.glb
      spa_francorchamps_ai.csv   # optional: AI racing line for 6-car races
```

The `Vfs` automatically discovers every `courses/*.ini` file in enabled mods. When two mods define the same course label, the higher-priority mod wins. Labels cannot overwrite a disc course label.

## Track Definition (`courses/<label>.ini`)

```ini
[course]
label = spa_francorchamps
name = Circuit de Spa-Francorchamps
donor = tsukuba
glb = courses/spa_francorchamps.glb
ai_line = courses/spa_francorchamps_ai.csv
surface = dry
max_cars = 6

[environment]
far_clip = 2500
sun_elevation = 38
sun_azimuth = 135
sun_color = 1.0, 0.96, 0.90
ambient_color = 0.38, 0.42, 0.48
sky_color = 0.35, 0.58, 0.90
horizon_color = 0.70, 0.78, 0.88
ground_color = 0.20, 0.22, 0.18
fog_color = 0.70, 0.78, 0.88
fog_distance = 1600
fog_min = 0.35
shadow_alpha = 0.55
shadow_length = 1.2
night = 0
```

### `[course]` keys

| Key | Required | Default | Notes |
| --- | --- | --- | --- |
| `label` | No | `.ini` filename stem | Lowercase `a-z`, `0-9`, `_` (max 40 chars). |
| `name` | No | `label` | Display name injected into `COURSE_NAME_<lang>` and `<lang>_StrDB`. |
| `donor` | No | `tsukuba` | Disc course whose `COURSE` row is cloned. |
| `glb` (or `model`) | Yes | - | Path to the `.glb`, resolved relative to the mod root (or the `.ini` folder). |
| `ai_line` (or `ai_file`) | No | - | Optional path to an `ai_line.csv` or GT4 `.ad` binary file for computer opponents (resolved like `glb`). |
| `surface` | No | donor's | Overrides `COURSE +0x10`: `dry` (`0`), `wet` (`1`), `dirt` (`2`), `snow` (`3`). |
| `max_cars` | No | donor's | Overrides `COURSE +0x11` (`1` to `6`). |

### `[environment]` keys

All keys are optional and synthesize an `Env0` block + `SunParams`. Colors accept either normalized RGB (`0.35, 0.58, 0.90`), 0-255 RGB (`90, 148, 230`), or hex (`#5A94E6`).

- `far_clip`: camera far plane in meters (default `2000`).
- `sun_elevation`, `sun_azimuth`: sun angles in degrees (defaults `38`, `135`).
- `sun_color`, `ambient_color`: directional and ambient lighting for scenery and cars.
- `sky_color`, `horizon_color`, `ground_color`: car reflection fallback and procedural sky dome gradient (used when no `SKY_*` mesh is in the `.glb`).
- `fog_color`, `fog_distance`, `fog_min`: exponential fog (`fog_min >= 1.0` disables fog).
- `shadow_alpha`, `shadow_length`: car planar shadow intensity and stretch.
- `night`: `1` enables car headlamps and night flags (default `0`).

> **Quest 3 performance:** `road_reflection` and `glow_filter` are disabled by default on custom tracks to keep 72/90 FPS headroom in standalone VR.

## Blender `.glb` Export & Naming Convention

Export as **glTF Binary (`.glb`)** with **+Y Up** enabled (Blender's default) and **Apply Modifiers** on. Textures must be **embedded PNG** (up to 4096x4096).

### Node Prefixes (case-insensitive)

| Prefix | Role | Visible? | Notes |
| --- | --- | --- | --- |
| `COL_ASPHALT*` | Tarmac collision | No | Material `0`. |
| `COL_CONCRETE*` / `COL_ROAD*` | Concrete collision | No | Material `1`. |
| `COL_DIRT*` | Dirt collision | No | Material `2` (soft). |
| `COL_GRAVEL*` / `COL_SAND*` | Gravel trap collision | No | Material `3` (soft). |
| `COL_GRASS*` | Grass runoff collision | No | Material `4` (soft). |
| `COL_SNOW*` / `COL_ICE*` | Snow/ice collision | No | Material `5`. |
| `COL_CURB*` / `COL_KERB*` | Rumble strip collision | No | Material `10`. |
| `COL_PIT*` | Pit lane collision | No | Material `0` with pit flag (`kind bit 0`). |
| `COL_WET_<SURFACE>*` | Wet variant | No | Adds wet flag (`kind bit 1`) to any surface above (e.g. `COL_WET_ASPHALT`). |
| `WALL_*` | Track barriers | No | Vertical ribbon meshes; face normals should point **toward the track**. Bottom edges are chained and indexed per nearby road triangle for GT4 wall physics. |
| `START_0` .. `START_5` | Start grid slots | No | Empties (or meshes). Position snaps to road height; Blender local `+Y` (glTF `-Z`) is the car's forward direction. |
| `CP_0`, `CP_1`, ... `CP_N` | Lap checkpoints | No | At least 3 required in lap order. Empties (local `X` scale = half-width, default `30 m`) or wide gate meshes spanning the track. |
| `AI_LINE` / `AI_LINE_0..N` | AI racing line (optional) | No | Mesh/polyline vertices in lap order, or ordered Empties (`X` scale = half-width, default `3.5 m`). Used when `ai_line` is not set in `.ini`. |
| `SKY_*` | Custom sky dome | Yes | Drawn around the camera without fog. If omitted, a gradient sky dome is generated from `[environment]`. |
| *(anything else)* | Visual scenery | Yes | **Each glTF node stays a separate mesh** for per-node frustum culling on Quest 3. |

### AI Opponents (`ai_line.csv`, `.ad`, or `.glb` `AI_LINE`)

To race against up to 5 computer opponents on a custom track, supply AI driving data in any of three ways (checked in order; if none exist, the track falls back safely to solo driving):

1. **`[course] ai_line = ...` (or `ai_file`)** in `courses/<label>.ini`, pointing to either an `ai_line.csv` file or a native GT4 binary `.ad` file.
2. **VFS `crs/<label>.ad`** placed in the mod's `crs/` folder.
3. **Embedded `AI_LINE` / `AI_LINE_0..N`** nodes inside the `.glb`.

#### `ai_line.csv` format

UTF-8 CSV with an optional header row (`#` and `;` comment lines and blank lines are ignored):

```csv
x,y,z,left_w,right_w,speed_mps
12.40,0.00,-15.20,5.5,4.2,48.5
12.65,0.00,-23.80,5.4,4.3,51.0
```

- **`x,y,z`** (required, metres): racing line point in the same glTF 2.0 / `Runway` world coordinate frame (`+Y` up) as the `.glb`.
- **`left_w,right_w`** (optional, default `3.5,3.5`, metres): free drivable width to the left and right of the racing line. GT4 Revisited uses these to synthesize left (`line 2`) and right (`line 1`) passing lines safely inside the track.
- **`speed_mps`** (optional, default `0`, m/s): reference speed (`0` lets GT4's native physics compute corner speeds per car from arc curvature, tire grip, and downforce).
- **Order & density**: samples in forward lap order starting after `CP_0`, without duplicating the first point at the end (minimum 4 points; 3–15 m spacing works best).

### Practical Authoring Tips (Spa & Interlagos)

1. **Keep `COL_*` under 65,535 vertices and triangles:** GT4's `Runway` uses 16-bit indices. A clean 2-4 m longitudinal subdivision on the drivable surface easily fits a 7 km circuit like Spa (~15k-30k triangles).
2. **Split visual scenery into sectors:** Instead of joining the whole track into one mesh in Blender, keep separate objects per sector (e.g. `VIS_EauRouge`, `VIS_Kemmel`, `VIS_Stavelot`, `VIS_Trees_01`) so Quest 3 frustum culling skips everything behind the camera.
3. **Use baked or unlit materials where possible:** Materials with `KHR_materials_unlit` (Blender's Background/Emission shader in glTF) render at full speed without per-vertex lighting overhead; standard Principled BSDF materials are lit by `[environment]` sun + ambient.
4. **Where to launch:** Open **Quick Race -> Arcade -> Single Race** or **Quick Race -> Custom race -> Course**; loaded custom tracks appear alongside disc circuits.
