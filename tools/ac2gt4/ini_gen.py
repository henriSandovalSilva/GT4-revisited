"""Generators for GT4 Revisited mod.ini, cars/<label>.ini, and courses/<label>.ini."""

from __future__ import annotations

import re
from pathlib import Path
from typing import List, Optional, Sequence, Tuple

from .acd_parser import CarData


def sanitize_label(raw: str, fallback: str = "ac_mod") -> str:
    """Convert any folder/name string into a valid GT4 label (a-z, 0-9, _, max 40 chars)."""
    s = re.sub(r"[^a-z0-9_]+", "_", raw.lower()).strip("_")
    s = re.sub(r"_+", "_", s)
    if not s:
        s = fallback
    return s[:40]


def _downsample_curve(curve: Sequence[Tuple[float, float]], max_points: int = 24) -> List[Tuple[float, float]]:
    """Keep at most 24 sorted unique 100-RPM-bucket points for GT4 mod_cars.cpp."""
    if not curve:
        return []
    ordered = sorted((r, t) for r, t in curve if r >= 0 and t >= 0)
    dedup: List[Tuple[float, float]] = []
    last_bucket = -1
    for rpm, nm in ordered:
        bucket = int(round(rpm / 100.0))
        if bucket <= last_bucket or bucket > 255:
            continue
        last_bucket = bucket
        dedup.append((float(bucket * 100), nm))
    if len(dedup) <= max_points:
        return dedup
    step = (len(dedup) - 1) / float(max_points - 1)
    return [dedup[int(round(i * step))] for i in range(max_points)]


def generate_mod_ini(mod_name: str, description: str = "") -> str:
    lines = [
        "[mod]",
        f"name = {mod_name}",
    ]
    if description:
        clean_desc = " ".join(description.split())[:200]
        lines.append(f"description = {clean_desc}")
    return "\n".join(lines) + "\n"


DEFAULT_CAR_DONOR = "formula_gran_turismo_04"

CAR_DONOR_ALIASES = {
    "formula_gt_04": "formula_gran_turismo_04",
    "m3_gtr_race_01": "m3_gtr_alms_01",
    "787b_91": "_787b_91",
}

_OPEN_WHEEL_TOKENS = {
    "f1", "formula", "f2000", "f2002", "f2004", "248f1", "312t", "f04", "r26",
    "indy", "indycar", "gp2", "f2", "f3", "openwheel", "monoposto", "mp4",
    "fw14", "rb19", "rb20", "sf23", "sf24", "w14", "w15",
}
_CLOSED_CAR_EXCLUSIONS = {"gtr", "f1gtr", "longtail", "gt3", "gt4", "gt2", "gt1", "tcr", "wtcr", "dtm", "wrc", "coupe", "avant", "sedan", "street"}


def normalize_car_donor(donor: str) -> str:
    """Resolve known GT4 donor label typos/aliases to exact GT4 cardb labels."""
    return CAR_DONOR_ALIASES.get(donor, donor)


def is_open_wheel_car(car: CarData, label: str = "") -> bool:
    """Return True only for open-wheel / Formula single-seaters (never GT3/street/closed cars)."""
    raw_sources = [label, car.folder_name, car.name, car.ui_class, *car.ui_tags]
    tokens = [
        tok.lower()
        for src in raw_sources
        for tok in re.split(r"[^A-Za-z0-9]+", src)
        if tok
    ]
    tok_set = set(tokens)
    joined = " ".join(tokens)

    # Explicit closed-cockpit car markers (e.g. McLaren F1 GTR Longtail, BMW M4 GT3, Audi R8)
    if tok_set & _CLOSED_CAR_EXCLUSIONS:
        return False
    if "mclaren" in tok_set and "f1" in tok_set and "mp4" not in joined:
        return False
    if "open wheel" in joined or "lotus 49" in joined:
        return True
    if tok_set & _OPEN_WHEEL_TOKENS:
        return True
    return False


def select_car_donor(car: CarData, label: str = "") -> str:
    """Select an appropriate verified GT4 disc donor for an AC car.

    Never assigns formula_gran_turismo_04 to closed-cockpit GT3/TCR/WRC/street cars.
    """
    if is_open_wheel_car(car, label=label):
        return "formula_gran_turismo_04"

    raw_sources = [label, car.folder_name, car.name, car.ui_class, *car.ui_tags]
    tokens = {
        tok.lower()
        for src in raw_sources
        for tok in re.split(r"[^A-Za-z0-9]+", src)
        if tok
    }

    if tokens & {"wrc", "rally"}:
        return "impreza_wrc_03"
    if car.drive_type == "FF" or (tokens & {"tcr", "wtcr", "btcc"}):
        return "gathers_civic_98"
    if car.drive_type == "AWD":
        return "rs6_avant_02"
    if car.drive_type in ("MR", "RR") or (tokens & {"mclaren", "f1gtr", "720", "720s", "r8", "458", "488", "huracan", "gallardo", "nsx"}):
        return "mclaren_f1_gtr_long_97"
    return "m3_gtr_alms_01"


def generate_car_ini(
    label: str,
    car: CarData,
    glb_rel_path: str,
    donor: Optional[str] = None,
    has_interior: bool = False,
    wheel_label: Optional[str] = None,
    thumb_rel_path: Optional[str] = None,
    wheelbase_mm: Optional[int] = None,
    front_track_mm: Optional[int] = None,
    rear_track_mm: Optional[int] = None,
    ride_height_mm: Optional[int] = None,
    length_mm: Optional[int] = None,
    width_mm: Optional[int] = None,
    height_mm: Optional[int] = None,
    front_weight_pct: Optional[int] = None,
    seat_override: Optional[Tuple[float, float, float]] = None,
) -> str:
    """Generate cars/<label>.ini compatible with src/gt4r/formats/db/mod_cars.cpp."""
    resolved_donor = normalize_car_donor(donor) if donor else select_car_donor(car, label=label)
    lines: List[str] = [
        "[car]",
        f"label = {label}",
        f"name = {car.name or label}",
        f"donor = {resolved_donor}",
        "category = racing",
    ]
    if car.brand:
        lines.append(f"maker = {car.brand}")
    if car.year and 1900 <= car.year <= 2100:
        lines.append(f"year = {car.year}")

    # [dealer]
    if thumb_rel_path:
        lines.append("")
        lines.append("[dealer]")
        lines.append(f"thumb = {thumb_rel_path}")
        lines.append(f"picture = {thumb_rel_path}")

    # [body]
    wb_mm = wheelbase_mm
    if wb_mm is None and car.wheelbase_m:
        wb_mm = int(round(car.wheelbase_m * 1000.0))
    ft_mm = front_track_mm
    if ft_mm is None and car.front_track_m:
        ft_mm = int(round(car.front_track_m * 1000.0))
    rt_mm = rear_track_mm
    if rt_mm is None and car.rear_track_m:
        rt_mm = int(round(car.rear_track_m * 1000.0))
    fw_pct = front_weight_pct
    if fw_pct is None and car.cg_location is not None:
        fw_pct = int(round(car.cg_location * 100.0))

    body_lines: List[str] = []
    if car.weight_kg and car.weight_kg >= 100:
        body_lines.append(f"weight_kg = {int(round(car.weight_kg))}")
    if fw_pct is not None and 1 <= fw_pct <= 99:
        body_lines.append(f"front_weight_pct = {fw_pct}")
    if length_mm is not None and 1500 <= length_mm <= 7000:
        body_lines.append(f"length_mm = {int(length_mm)}")
    if width_mm is not None and 1000 <= width_mm <= 2800:
        body_lines.append(f"width_mm = {int(width_mm)}")
    if height_mm is not None and 700 <= height_mm <= 2500:
        body_lines.append(f"height_mm = {int(height_mm)}")
    if wb_mm is not None and 1500 <= wb_mm <= 4500:
        body_lines.append(f"wheelbase_mm = {int(wb_mm)}")
    if ft_mm is not None and 1000 <= ft_mm <= 2500:
        body_lines.append(f"front_track_mm = {int(ft_mm)}")
    if rt_mm is not None and 1000 <= rt_mm <= 2500:
        body_lines.append(f"rear_track_mm = {int(rt_mm)}")
    if ride_height_mm is not None and 30 <= ride_height_mm <= 300:
        body_lines.append(f"ride_height_mm = {int(ride_height_mm)}")
    if car.cd and 0.1 <= car.cd <= 2.5:
        body_lines.append(f"cd = {car.cd:.3f}")
    if body_lines:
        lines.append("")
        lines.append("[body]")
        lines.extend(body_lines)

    # [powertrain]
    pt_lines: List[str] = []
    if car.idle_rpm and 300 <= car.idle_rpm <= 8000:
        pt_lines.append(f"idle_rpm = {int(round(car.idle_rpm))}")
    if car.max_rpm and 1000 <= car.max_rpm <= 25500:
        pt_lines.append(f"max_rpm = {int(round(car.max_rpm))}")
    curve = _downsample_curve(car.power_curve, max_points=24)
    if len(curve) >= 2:
        pts_str = " ".join(f"{int(r)}:{t:.1f}" for r, t in curve)
        pt_lines.append(f"curve = {pts_str}")
    if pt_lines:
        lines.append("")
        lines.append("[powertrain]")
        lines.extend(pt_lines)

    # [drivetrain]
    dt_lines: List[str] = [f"drive = {car.drive_type}"]
    if car.gears:
        dt_lines.append("gears = " + " ".join(f"{g:.3f}" for g in car.gears[:11]))
    if car.final_drive and car.final_drive > 0:
        dt_lines.append(f"final_drive = {car.final_drive:.3f}")
    if car.reverse_gear and car.reverse_gear > 0:
        dt_lines.append(f"reverse = {car.reverse_gear:.3f}")
    lines.append("")
    lines.append("[drivetrain]")
    lines.extend(dt_lines)

    # [tires]
    if car.front_tire or car.rear_tire:
        lines.append("")
        lines.append("[tires]")
        if car.front_tire:
            lines.append(f"front = {car.front_tire}")
        if car.rear_tire:
            lines.append(f"rear = {car.rear_tire}")

    # [model]
    lines.append("")
    lines.append("[model]")
    lines.append(f"file = {glb_rel_path}")
    if wheel_label:
        lines.append(f"wheel = {wheel_label}")

    # [cockpit]
    lines.append("")
    lines.append("[cockpit]")
    seat = seat_override if seat_override is not None else car.driver_eyes
    if seat:
        x, y, z = seat
        lines.append(f"seat = {x:.3f}, {y:.3f}, {z:.3f}")
    lines.append(f"has_interior = {1 if has_interior else 0}")
    lines.append("hide_driver_in_vr = 1")

    return "\n".join(lines) + "\n"


def generate_course_ini(
    label: str,
    name: str,
    glb_rel_path: str,
    ai_line_rel_path: Optional[str] = None,
    donor: str = "tsukuba",
    surface: str = "dry",
    max_cars: int = 6,
) -> str:
    """Generate courses/<label>.ini compatible with src/gt4r/formats/db/mod_courses.cpp."""
    lines: List[str] = [
        "[course]",
        f"label = {label}",
        f"name = {name or label}",
        f"donor = {donor}",
        f"glb = {glb_rel_path}",
    ]
    if ai_line_rel_path:
        lines.append(f"ai_line = {ai_line_rel_path}")
    lines.extend([
        f"surface = {surface}",
        f"max_cars = {max(1, min(6, max_cars))}",
        "",
        "[environment]",
        "far_clip = 2500",
        "sun_elevation = 38",
        "sun_azimuth = 135",
        "sun_color = 1.0, 0.96, 0.90",
        "ambient_color = 0.38, 0.42, 0.48",
        "sky_color = 0.35, 0.58, 0.90",
        "horizon_color = 0.70, 0.78, 0.88",
        "ground_color = 0.20, 0.22, 0.18",
        "fog_color = 0.70, 0.78, 0.88",
        "fog_distance = 1600",
        "fog_min = 0.35",
        "shadow_alpha = 0.55",
        "shadow_length = 1.2",
        "night = 0",
    ])
    return "\n".join(lines) + "\n"
