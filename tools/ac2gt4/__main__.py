"""CLI entry point: python -m tools.ac2gt4 car <dir> | track <dir>."""

from __future__ import annotations

import argparse
import json
import sys
from pathlib import Path
from typing import List, Optional

from .acd_parser import load_car_data
from .ai_parser import generate_checkpoints_from_ai_line, parse_fast_lane, write_ai_line_csv
from .glb_writer import ConversionReport, convert_car_kn5_to_glb, convert_track_kn5_to_glb
from .ini_gen import generate_car_ini, generate_course_ini, generate_mod_ini, sanitize_label
from .kn5_parser import EncryptedKn5Error, Kn5Error, parse_kn5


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


def _find_track_kn5(track_dir: Path, layout: Optional[str] = None) -> Path:
    """Locate the main track .kn5 (either via models_<layout>.ini or largest .kn5)."""
    candidates = sorted(track_dir.glob("*.kn5"))
    if not candidates:
        raise FileNotFoundError(f"No .kn5 file found in {track_dir}")
    if layout:
        for p in candidates:
            if layout.lower() in p.stem.lower():
                return p
    # Prefer the largest .kn5 (main track mesh rather than small props/map)
    return max(candidates, key=lambda p: p.stat().st_size)


def _find_fast_lane(track_dir: Path, layout: Optional[str] = None) -> Optional[Path]:
    search_paths: List[Path] = []
    if layout:
        search_paths.append(track_dir / layout / "ai" / "fast_lane.ai")
    search_paths.append(track_dir / "ai" / "fast_lane.ai")
    for p in search_paths:
        if p.is_file():
            return p
    for p in track_dir.glob("*/ai/fast_lane.ai"):
        if p.is_file():
            return p
    return None


def _read_track_name(track_dir: Path, fallback: str) -> str:
    for ui_path in (track_dir / "ui" / "ui_track.json", *track_dir.glob("ui/*/ui_track.json")):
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
    donor: str = "formula_gt_04",
    max_tex: int = 1024,
    wheel: Optional[str] = None,
) -> ConversionReport:
    car_data = load_car_data(car_dir)
    car_label = sanitize_label(label or car_dir.name, fallback="ac_car")
    kn5_path = _find_car_kn5(car_dir)
    kn5 = parse_kn5(kn5_path)

    cars_out = out_dir / "cars"
    cars_out.mkdir(parents=True, exist_ok=True)
    glb_path = cars_out / f"{car_label}.glb"
    ini_path = cars_out / f"{car_label}.ini"

    report = convert_car_kn5_to_glb(kn5, glb_path, max_tex_dim=max_tex)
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


def convert_track_dir(
    track_dir: Path,
    out_dir: Path,
    label: Optional[str] = None,
    donor: str = "tsukuba",
    layout: Optional[str] = None,
    max_tex: int = 2048,
) -> ConversionReport:
    track_label = sanitize_label(label or track_dir.name, fallback="ac_track")
    track_name = _read_track_name(track_dir, track_label)
    kn5_path = _find_track_kn5(track_dir, layout=layout)
    kn5 = parse_kn5(kn5_path)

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

    report = convert_track_kn5_to_glb(
        kn5,
        glb_path,
        max_tex_dim=max_tex,
        synthetic_checkpoints=synth_cps,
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
    p_car.add_argument("--donor", type=str, default="formula_gt_04", help="GT4 donor car label")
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

    lbl = sanitize_label(args.label or src.name)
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
                f"steering_wheel={rep.has_steering_wheel}, interior={rep.has_interior})"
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
