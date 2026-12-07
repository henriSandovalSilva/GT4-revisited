"""CLI entry point: python -m tools.ac2gt4 car <dir> | track <dir>."""

from __future__ import annotations

import argparse
import configparser
import hashlib
import json
import math
import sys
from pathlib import Path
from typing import Dict, List, Optional, Tuple

from .acd_parser import load_car_data
from .ai_parser import generate_checkpoints_from_ai_line, parse_fast_lane, write_ai_line_csv
from .glb_writer import ConversionReport, convert_car_kn5_to_glb, convert_track_kn5_to_glb, parse_surfaces_ini_text
from .ini_gen import DEFAULT_CAR_DONOR, generate_car_ini, generate_course_ini, generate_mod_ini, sanitize_label
from .kn5_parser import EncryptedKn5Error, Kn5Error, Kn5File, Kn5Material, Kn5Node, Kn5Texture, parse_kn5


def _find_car_kn5(car_dir: Path) -> Path:
    """Locate the main (highest-detail) .kn5 in an AC car directory."""
    candidates = sorted(car_dir.glob("*.kn5"))
    if not candidates:
        raise FileNotFoundError(f"No .kn5 file found in {car_dir}")
    # Prefer non-collider, non-LOD_B/C/D files
    for p in candidates:
        stem_l = p.stem.lower()
        if "collider" in stem_l:
            continue
        if any(stem_l.endswith(suf) for suf in ("_lod_b", "_lod_c", "_lod_d", "_b", "_c", "_d")):
            continue
        return p
    return candidates[0]


def _find_car_lod_kn5s(car_dir: Path, main_kn5: Path) -> Dict[str, Path]:
    """Locate native AC car LOD_B (lod1) and LOD_C (lod2) .kn5 files alongside main_kn5."""
    candidates = [
        p for p in sorted(car_dir.glob("*.kn5"))
        if p != main_kn5 and "collider" not in p.stem.lower()
    ]
    if not candidates:
        return {}

    base_stem = main_kn5.stem.lower()
    for suf in ("_lod_a", "_a"):
        if base_stem.endswith(suf):
            base_stem = base_stem[: -len(suf)]
            break

    by_stem = {p.stem.lower(): p for p in candidates}
    found: Dict[str, Path] = {}
    for lod_name, suffixes in (("lod1", ("_lod_b", "_b")), ("lod2", ("_lod_c", "_c"))):
        match: Optional[Path] = None
        for suf in suffixes:
            exact = by_stem.get(f"{base_stem}{suf}")
            if exact is not None:
                match = exact
                break
        if match is None:
            for suf in suffixes:
                for p in candidates:
                    if p.stem.lower().endswith(suf):
                        match = p
                        break
                if match is not None:
                    break
        if match is not None:
            found[lod_name] = match
    return found


def _find_track_kn5(track_dir: Path, layout: Optional[str] = None) -> Path:
    """Locate the main track .kn5 (fallback when no models.ini is present)."""
    candidates = sorted(track_dir.glob("*.kn5"))
    if not candidates:
        raise FileNotFoundError(f"No .kn5 file found in {track_dir}")
    if layout:
        for p in candidates:
            if layout.lower() in p.stem.lower():
                return p
    # Prefer the largest .kn5 (main track mesh rather than small props/map)
    return max(candidates, key=lambda p: p.stat().st_size)


def _parse_vec3(raw: str) -> Tuple[float, float, float]:
    parts = [s.strip() for s in raw.split(",") if s.strip()]
    if len(parts) != 3:
        return (0.0, 0.0, 0.0)
    try:
        return (float(parts[0]), float(parts[1]), float(parts[2]))
    except ValueError:
        return (0.0, 0.0, 0.0)


def _euler_pos_matrix(
    pos: Tuple[float, float, float],
    rot_deg: Tuple[float, float, float],
) -> Tuple[float, ...]:
    """Build column-major 4x4 matrix for AC models.ini POSITION and ROTATION (degrees, Y*X*Z)."""
    rx, ry, rz = (math.radians(a) for a in rot_deg)
    cx, sx = math.cos(rx), math.sin(rx)
    cy, sy = math.cos(ry), math.sin(ry)
    cz, sz = math.cos(rz), math.sin(rz)
    # R = Ry * Rx * Rz (column-major)
    m00 = cy * cz + sy * sx * sz
    m01 = cx * sz
    m02 = -sy * cz + cy * sx * sz
    m10 = -cy * sz + sy * sx * cz
    m11 = cx * cz
    m12 = sy * sz + cy * sx * cz
    m20 = sy * cx
    m21 = -sx
    m22 = cy * cx
    return (
        m00, m01, m02, 0.0,
        m10, m11, m12, 0.0,
        m20, m21, m22, 0.0,
        pos[0], pos[1], pos[2], 1.0,
    )


def _parse_models_ini(
    track_dir: Path,
    layout: Optional[str] = None,
) -> List[Tuple[Path, Tuple[float, float, float], Tuple[float, float, float]]]:
    """Parse AC models_<layout>.ini or models.ini for [MODEL_*] KN5 entries."""
    ini_candidates: List[Path] = []
    if layout:
        ini_candidates.append(track_dir / f"models_{layout}.ini")
    ini_candidates.append(track_dir / "models.ini")
    if not layout:
        ini_candidates.append(track_dir / "models_gp.ini")
    models_ini = next((p for p in ini_candidates if p.is_file()), None)
    if models_ini is None:
        return []

    cfg = configparser.ConfigParser(strict=False, interpolation=None)
    cfg.read_string(models_ini.read_text(encoding="utf-8", errors="replace"))
    entries: List[Tuple[Path, Tuple[float, float, float], Tuple[float, float, float]]] = []
    for section in cfg.sections():
        if not section.upper().startswith("MODEL_"):
            continue
        file_rel = cfg.get(section, "FILE", fallback="").strip()
        if not file_rel:
            continue
        kn5_path = track_dir / file_rel
        if not kn5_path.is_file():
            continue
        pos = _parse_vec3(cfg.get(section, "POSITION", fallback="0,0,0"))
        rot = _parse_vec3(cfg.get(section, "ROTATION", fallback="0,0,0"))
        entries.append((kn5_path, pos, rot))
    return entries


def _offset_material_ids(node: Kn5Node, offset: int) -> None:
    if offset and node.material_id >= 0:
        node.material_id += offset
    for child in node.children:
        _offset_material_ids(child, offset)


def _load_track_kn5(track_dir: Path, layout: Optional[str] = None) -> Kn5File:
    """Load and merge all track .kn5 files from models[_<layout>].ini, or single .kn5 fallback."""
    entries = _parse_models_ini(track_dir, layout=layout)
    if not entries:
        return parse_kn5(_find_track_kn5(track_dir, layout=layout))
    if len(entries) == 1 and entries[0][1] == (0.0, 0.0, 0.0) and entries[0][2] == (0.0, 0.0, 0.0):
        return parse_kn5(entries[0][0])

    merged_textures: List[Kn5Texture] = []
    seen_tex: Dict[str, int] = {}
    seen_tex_by_hash: Dict[Tuple[str, bytes], str] = {}
    merged_materials: List[Kn5Material] = []
    root_children: List[Kn5Node] = []
    version = 5

    for kn5_idx, (kn5_path, pos, rot) in enumerate(entries):
        sub = parse_kn5(kn5_path)
        version = max(version, sub.version)
        local_rename: Dict[str, str] = {}
        for tex in sub.textures:
            key = tex.name.lower()
            if key not in seen_tex:
                seen_tex[key] = len(merged_textures)
                merged_textures.append(tex)
                if tex.data:
                    seen_tex_by_hash[(key, hashlib.sha256(tex.data).digest())] = tex.name
            else:
                existing = merged_textures[seen_tex[key]]
                if not tex.data:
                    continue
                if not existing.data:
                    merged_textures[seen_tex[key]] = tex
                    seen_tex_by_hash[(key, hashlib.sha256(tex.data).digest())] = tex.name
                elif existing.data != tex.data:
                    digest = hashlib.sha256(tex.data).digest()
                    reused = seen_tex_by_hash.get((key, digest))
                    if reused is not None:
                        if reused.lower() != key:
                            local_rename[key] = reused
                    else:
                        disambig = f"kn5_{kn5_idx}_{tex.name}"
                        suffix = 1
                        while disambig.lower() in seen_tex:
                            disambig = f"kn5_{kn5_idx}_{suffix}_{tex.name}"
                            suffix += 1
                        seen_tex[disambig.lower()] = len(merged_textures)
                        seen_tex_by_hash[(key, digest)] = disambig
                        merged_textures.append(Kn5Texture(name=disambig, active=tex.active, data=tex.data))
                        local_rename[key] = disambig

        if local_rename:
            for mat in sub.materials:
                for mapping in mat.textures:
                    renamed = local_rename.get(mapping.texture.lower())
                    if renamed is not None:
                        mapping.texture = renamed

        mat_offset = len(merged_materials)
        merged_materials.extend(sub.materials)
        _offset_material_ids(sub.root, mat_offset)

        if pos != (0.0, 0.0, 0.0) or rot != (0.0, 0.0, 0.0):
            wrapper = Kn5Node(
                node_class=1,
                name=f"MODEL_{kn5_path.stem}",
                matrix=_euler_pos_matrix(pos, rot),
                children=[sub.root],
            )
            root_children.append(wrapper)
        else:
            root_children.append(sub.root)

    return Kn5File(
        version=version,
        textures=merged_textures,
        materials=merged_materials,
        root=Kn5Node(node_class=1, name="AC_MODELS_ROOT", children=root_children),
    )


def _find_fast_lane(track_dir: Path, layout: Optional[str] = None) -> Optional[Path]:
    search_paths: List[Path] = []
    if layout:
        search_paths.append(track_dir / layout / "ai" / "fast_lane.ai")
    search_paths.append(track_dir / "ai" / "fast_lane.ai")
    if not layout:
        search_paths.append(track_dir / "gp" / "ai" / "fast_lane.ai")
    for p in search_paths:
        if p.is_file():
            return p
    for p in track_dir.glob("*/ai/fast_lane.ai"):
        if p.is_file():
            return p
    return None


def _load_surface_rules(track_dir: Path, layout: Optional[str] = None):
    candidates: List[Path] = []
    if layout:
        candidates.append(track_dir / layout / "data" / "surfaces.ini")
    candidates.append(track_dir / "data" / "surfaces.ini")
    if not layout:
        candidates.append(track_dir / "gp" / "data" / "surfaces.ini")
    for p in candidates:
        if p.is_file():
            return parse_surfaces_ini_text(p.read_text(encoding="utf-8", errors="replace"))
    for p in track_dir.glob("*/data/surfaces.ini"):
        if p.is_file():
            return parse_surfaces_ini_text(p.read_text(encoding="utf-8", errors="replace"))
    return []


def _read_track_name(track_dir: Path, fallback: str, layout: Optional[str] = None) -> str:
    candidates: List[Path] = []
    if layout:
        candidates.append(track_dir / "ui" / layout / "ui_track.json")
    candidates.append(track_dir / "ui" / "ui_track.json")
    candidates.extend(track_dir.glob("ui/*/ui_track.json"))
    for ui_path in candidates:
        if ui_path.is_file():
            try:
                data = json.loads(ui_path.read_text(encoding="utf-8", errors="replace"))
                if data.get("name"):
                    return str(data["name"]).strip()
            except json.JSONDecodeError:
                pass
    return fallback.replace("_", " ").title()


def convert_car_dir(
    car_dir: Path,
    out_dir: Path,
    label: Optional[str] = None,
    donor: str = DEFAULT_CAR_DONOR,
    max_tex: int = 1024,
    wheel: Optional[str] = None,
) -> ConversionReport:
    car_data = load_car_data(car_dir)
    car_label = sanitize_label(label or car_dir.name, fallback="ac_car")
    kn5_path = _find_car_kn5(car_dir)
    kn5 = parse_kn5(kn5_path)

    lod_kn5s: Dict[str, Kn5File] = {}
    lod_warnings: List[str] = []
    for lod_name, lod_path in _find_car_lod_kn5s(car_dir, kn5_path).items():
        try:
            lod_kn5s[lod_name] = parse_kn5(lod_path)
        except (Kn5Error, OSError) as exc:
            lod_warnings.append(f"Skipped {lod_name} ({lod_path.name}): {exc}")

    cars_out = out_dir / "cars"
    cars_out.mkdir(parents=True, exist_ok=True)
    glb_path = cars_out / f"{car_label}.glb"
    ini_path = cars_out / f"{car_label}.ini"

    report = convert_car_kn5_to_glb(
        kn5, glb_path, max_tex_dim=max_tex, lod_kn5s=lod_kn5s or None
    )
    report.warnings.extend(lod_warnings)
    ini_text = generate_car_ini(
        label=car_label,
        car=car_data,
        glb_rel_path=f"cars/{car_label}.glb",
        donor=donor,
        has_interior=report.has_interior,
        wheel_label=wheel,
    )
    ini_path.write_text(ini_text, encoding="utf-8", newline="\n")

    mod_ini_path = out_dir / "mod.ini"
    if not mod_ini_path.exists():
        mod_ini_path.write_text(
            generate_mod_ini(car_data.name or car_label, car_data.description),
            encoding="utf-8",
            newline="\n",
        )
    return report


def _default_track_label(track_dir: Path, layout: Optional[str]) -> str:
    layout_clean = layout.strip() if layout else ""
    if layout_clean:
        return f"{track_dir.name}_{layout_clean}"
    return track_dir.name


def convert_track_dir(
    track_dir: Path,
    out_dir: Path,
    label: Optional[str] = None,
    donor: str = "tsukuba",
    layout: Optional[str] = None,
    max_tex: int = 2048,
) -> ConversionReport:
    track_label = sanitize_label(label or _default_track_label(track_dir, layout), fallback="ac_track")
    track_name = _read_track_name(track_dir, track_label, layout=layout)
    kn5 = _load_track_kn5(track_dir, layout=layout)

    courses_out = out_dir / "courses"
    courses_out.mkdir(parents=True, exist_ok=True)
    glb_path = courses_out / f"{track_label}.glb"
    ini_path = courses_out / f"{track_label}.ini"

    ai_rel: Optional[str] = None
    synth_cps = None
    fast_lane_path = _find_fast_lane(track_dir, layout=layout)
    if fast_lane_path is not None:
        ai_points = parse_fast_lane(fast_lane_path)
        ai_csv_path = courses_out / f"{track_label}_ai.csv"
        write_ai_line_csv(ai_points, ai_csv_path)
        ai_rel = f"courses/{track_label}_ai.csv"
        synth_cps = generate_checkpoints_from_ai_line(ai_points)

    surface_rules = _load_surface_rules(track_dir, layout=layout)
    report = convert_track_kn5_to_glb(
        kn5,
        glb_path,
        max_tex_dim=max_tex,
        synthetic_checkpoints=synth_cps,
        extra_col_rules=surface_rules,
    )

    ini_text = generate_course_ini(
        label=track_label,
        name=track_name,
        glb_rel_path=f"courses/{track_label}.glb",
        ai_line_rel_path=ai_rel,
        donor=donor,
    )
    ini_path.write_text(ini_text, encoding="utf-8", newline="\n")

    mod_ini_path = out_dir / "mod.ini"
    if not mod_ini_path.exists():
        mod_ini_path.write_text(
            generate_mod_ini(track_name, f"Converted from Assetto Corsa ({track_dir.name})"),
            encoding="utf-8",
            newline="\n",
        )
    return report


def main(argv: Optional[List[str]] = None) -> int:
    parser = argparse.ArgumentParser(
        prog="python -m tools.ac2gt4",
        description="Convert open Assetto Corsa car/track mods into GT4 Revisited format for Meta Quest 3.",
    )
    sub = parser.add_subparsers(dest="cmd", required=True)

    p_car = sub.add_parser("car", help="Convert an Assetto Corsa car folder")
    p_car.add_argument("source", type=Path, help="Path to AC car folder (containing .kn5 and data/ or data.acd)")
    p_car.add_argument("-o", "--out", type=Path, default=None, help="Output mod directory (default: ./out_<label>)")
    p_car.add_argument("--label", type=str, default=None, help="Override GT4 car label")
    p_car.add_argument("--donor", type=str, default=DEFAULT_CAR_DONOR, help="GT4 donor car label")
    p_car.add_argument("--wheel", type=str, default=None, help="Optional [model] wheel label")
    p_car.add_argument("--max-tex", type=int, default=1024, help="Max PNG texture dimension (default: 1024)")

    p_trk = sub.add_parser("track", help="Convert an Assetto Corsa track folder")
    p_trk.add_argument("source", type=Path, help="Path to AC track folder (containing .kn5 and optional ai/fast_lane.ai)")
    p_trk.add_argument("-o", "--out", type=Path, default=None, help="Output mod directory (default: ./out_<label>)")
    p_trk.add_argument("--label", type=str, default=None, help="Override GT4 course label")
    p_trk.add_argument("--donor", type=str, default="tsukuba", help="GT4 donor course label")
    p_trk.add_argument("--layout", type=str, default=None, help="Optional AC track layout subfolder")
    p_trk.add_argument("--max-tex", type=int, default=2048, help="Max PNG texture dimension (default: 2048)")

    args = parser.parse_args(argv)
    src: Path = args.source
    if not src.is_dir():
        print(f"error: source directory does not exist: {src}", file=sys.stderr)
        return 2

    default_lbl = _default_track_label(src, args.layout) if args.cmd == "track" else src.name
    lbl = sanitize_label(args.label or default_lbl)
    out_dir: Path = args.out or (Path.cwd() / f"out_{lbl}")

    try:
        if args.cmd == "car":
            rep = convert_car_dir(
                src,
                out_dir,
                label=args.label,
                donor=args.donor,
                max_tex=args.max_tex,
                wheel=args.wheel,
            )
            print(
                f"ac2gt4 car OK -> {out_dir} "
                f"(meshes={rep.meshes_written}, textures={rep.textures_written}, "
                f"steering_wheel={rep.has_steering_wheel}, interior={rep.has_interior}, "
                f"lods={rep.lods_written})"
            )
        else:
            rep = convert_track_dir(
                src,
                out_dir,
                label=args.label,
                donor=args.donor,
                layout=args.layout,
                max_tex=args.max_tex,
            )
            print(
                f"ac2gt4 track OK -> {out_dir} "
                f"(meshes={rep.meshes_written}, textures={rep.textures_written}, "
                f"col_tris={rep.col_triangles_after}, starts={rep.start_markers}, checkpoints={rep.checkpoints})"
            )
        for w in rep.warnings:
            print(f"warning: {w}", file=sys.stderr)
        return 0
    except EncryptedKn5Error as exc:
        print(f"error: {exc}", file=sys.stderr)
        return 3
    except (Kn5Error, FileNotFoundError, ValueError) as exc:
        print(f"error: {exc}", file=sys.stderr)
        return 1


if __name__ == "__main__":
    raise SystemExit(main())
