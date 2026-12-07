# ac2gt4: Assetto Corsa to GT4 Revisited Converter

`tools/ac2gt4` converts open (unencrypted) Assetto Corsa car and track mods directly into native GT4 Revisited mod folders (`.glb`, `cars/*.ini`, `courses/*.ini`, `ai_line.csv`, and `mod.ini`) tuned for standalone VR on Meta Quest 3.

## Requirements

- Python 3.10+
- Pillow (`pip install pillow`) for decoding DDS/PNG/JPG/TGA textures into Quest 3 capped PNGs.

## Usage

Run from the `gt4-revisited` repository root:

```bash
# Convert a car (supports unpacked data/ or packed data.acd)
python -m tools.ac2gt4 car /path/to/ac/content/cars/my_f1_car -o mods/my_f1_car --donor formula_gt_04 --max-tex 1024

# Convert a track (including ai/fast_lane.ai -> courses/<label>_ai.csv)
python -m tools.ac2gt4 track /path/to/ac/content/tracks/spa -o mods/spa --donor tsukuba --max-tex 2048
```

Encrypted KN5 files (`__AC_SHADERS_PATCH_KN5ENC_v1__`) are detected and rejected cleanly with exit code `3`.

## Node Mapping

### Cars

| Assetto Corsa KN5 | GT4 Revisited `.glb` | Behavior |
| --- | --- | --- |
| `STEER_HR` / `STEER_LR` | `steering_wheel` | Preserves local pivot at `(0, 0, 0)` and separates from `COCKPIT_HR` if nested. |
| `COCKPIT_HR` / `COCKPIT_LR` | `interior` | Drawn for the player car in close/VR views; skipped on distant AI cars. |
| `WHEEL_*`, `DRIVER*`, `COLLIDER*` | *(removed)* | GT4 uses its own wheel, driver, and physics collision models. |

Physics metadata from `data.acd` or `data/` (`car.ini`, `engine.ini`, `power.lut`, `drivetrain.ini`, `tyres.ini`, `aero.ini`, `cameras.ini`/`driver3d.ini`, and `ui/ui_car.json`) populates `cars/<label>.ini`. Pass `--wheel <label>` to emit `[model] wheel = <label>`.

### Tracks

| Assetto Corsa KN5 | GT4 Revisited `.glb` | Notes |
| --- | --- | --- |
| `1ROAD*` | `COL_ASPHALT_*` + `VIS_*` | Physics asphalt + separate visual node if renderable. |
| `1PIT*` | `COL_PIT_*` + `VIS_*` | Pit lane flag (`kind bit 0`). |
| `1KERB*` / `1CURB*` | `COL_CURB_*` + `VIS_*` | Rumble strip material `10`. |
| `1GRASS*` | `COL_GRASS_*` + `VIS_*` | Grass runoff material `4`. |
| `1SAND*` / `1GRAVEL*` | `COL_GRAVEL_*` + `VIS_*` | Gravel trap material `3`. |
| `1WALL*` | `WALL_*` + `VIS_*` | Barrier wall chains + visual wall if renderable. |
| `AC_START_<N>` | `START_<N>` | Rotated 180° around local Y so AC `+Z` forward matches GT4 `-Z` forward. |
| `AC_TIME_<N>_L` + `_R` | `CP_<N>` | Paired into checkpoint gate (minimum 25 m half-width). |
| Visual scenery | Separate glTF nodes | Kept unmerged for per-node frustum culling on Quest 3. |

#### Automatic Guards

- **65,535-vertex collision ceiling:** GT4's `Runway` uses 16-bit vertex indices and writes 3 unshared vertices per collision triangle (21,845 triangles max). If `COL_*` exceeds this budget, `ac2gt4` warns and decimates collision meshes automatically while prioritizing asphalt and curbs over runoff.
- **AI line & synthetic checkpoints:** If `ai/fast_lane.ai` is present, `ac2gt4` exports `courses/<label>_ai.csv` (`x,y,z,left_w,right_w,speed_mps` in glTF/Runway coordinates) and wires `ai_line = courses/<label>_ai.csv` in `courses/<label>.ini`. When a track has fewer than 3 `AC_TIME_*` gates, `ac2gt4` samples `CP_0..N` gates along `fast_lane.ai` so lap timing and `course_distance` stay continuous through corners.

## Tests

```bash
python -m unittest tools/ac2gt4/test_ac2gt4.py
# or
pytest tools/ac2gt4/test_ac2gt4.py
```
