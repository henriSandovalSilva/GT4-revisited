"""CLI entry point: python -m tools.ac2gt4 car <dir> | track <dir>."""

from __future__ import annotations

import argparse
import configparser
import hashlib
import json
import math
import re
import sys
from pathlib import Path
from typing import Dict, List, Optional, Tuple

from .acd_parser import CarData, _format_tire_size, load_car_data, parse_ac_ini
from .ai_parser import AiPoint, generate_checkpoints_from_ai_line, parse_fast_lane, write_ai_line_csv
from .glb_writer import (
    ConversionReport,
    convert_car_kn5_to_glb,
    convert_track_kn5_to_glb,
    parse_ext_config_hide_patterns,
    parse_surfaces_ini_text,
)
from .ini_gen import DEFAULT_CAR_DONOR, generate_car_ini, generate_course_ini, generate_mod_ini, sanitize_label
from .kn5_parser import EncryptedKn5Error, Kn5Error, Kn5File, Kn5Material, Kn5Node, Kn5Texture, parse_kn5
from .tex_opt import make_car_thumbnail_png


_SKIN_EXTS = {".dds", ".png", ".jpg", ".jpeg", ".tga", ".bmp"}
_SKIN_UI_IGNORE = {"preview.jpg", "preview.png", "preview.dds", "livery.png", "livery.jpg"}
_GENERIC_BRAND_TOKENS = {
    "car", "cars", "team", "racing", "motorsport", "formula", "asw", "mod",
    "gt2", "gt3", "gt4", "tcr", "wtcr", "dtm", "wrc", "lms", "evo", "cup",
    "stage", "rhd", "lhd", "acc", "trr", "t78", "ks", "msf", "vhe", "gue", "cky",
}


def _find_car_lods_from_ini(car_dir: Path, car_data: Optional[CarData]) -> Tuple[Optional[Path], Dict[str, Path]]:
    """Read AC data/lods.ini [LOD_0..2] FILE entries when available."""
    if car_data is None or "lods.ini" not in car_data.raw_files:
        return (None, {})
    ini = parse_ac_ini(car_data.raw_files["lods.ini"])
    main_kn5: Optional[Path] = None
    lods: Dict[str, Path] = {}
    for sec_name, slot in (("lod_0", "main"), ("lod_1", "lod1"), ("lod_2", "lod2")):
        fname = ini.get(sec_name, {}).get("file", "").strip().replace("\\", "/")
        if not fname:
            continue
        p = car_dir / fname
        if not p.is_file():
            # Case-insensitive fallback inside car_dir
            target_l = Path(fname).name.lower()
            p = next((c for c in sorted(car_dir.glob("*.kn5")) if c.name.lower() == target_l), p)
        if p.is_file() and "collider" not in p.stem.lower():
            if slot == "main":
                main_kn5 = p
            elif p != main_kn5:
                lods[slot] = p
    return (main_kn5, lods)


def _find_car_kn5(car_dir: Path, car_data: Optional[CarData] = None) -> Path:
    """Locate the main (highest-detail) .kn5 in an AC car directory."""
    ini_main, _ = _find_car_lods_from_ini(car_dir, car_data)
    if ini_main is not None:
        return ini_main
    candidates = sorted(car_dir.glob("*.kn5"))
    if not candidates:
        raise FileNotFoundError(f"No .kn5 file found in {car_dir}")
    # Prefer non-collider, non-LOD_B/C/D, non-LodB/C/D and non-LOD_1/2/3 files
    lod_suffixes = (
        "_lod_b", "_lod_c", "_lod_d", "_lodb", "_lodc", "_lodd",
        "_b", "_c", "_d", "_lod_1", "_lod_2", "_lod_3",
    )
    for p in candidates:
        stem_l = p.stem.lower()
        if "collider" in stem_l:
            continue
        if any(stem_l.endswith(suf) for suf in lod_suffixes):
            continue
        return p
    return candidates[0]


def _find_car_lod_kn5s(
    car_dir: Path,
    main_kn5: Path,
    car_data: Optional[CarData] = None,
) -> Dict[str, Path]:
    """Locate native AC car LOD1 (LOD_B / LOD_1) and LOD2 (LOD_C / LOD_2) .kn5 files."""
    _, ini_lods = _find_car_lods_from_ini(car_dir, car_data)
    found: Dict[str, Path] = {k: v for k, v in ini_lods.items() if v != main_kn5}
    if "lod1" in found and "lod2" in found:
        return found

    candidates = [
        p for p in sorted(car_dir.glob("*.kn5"))
        if p != main_kn5 and "collider" not in p.stem.lower()
    ]
    if not candidates:
        return found

    base_stem = main_kn5.stem.lower()
    for suf in ("_lod_a", "_loda", "_lod_0", "_lod0", "_a", "_0"):
        if base_stem.endswith(suf):
            base_stem = base_stem[: -len(suf)]
            break

    by_stem = {p.stem.lower(): p for p in candidates}
    for lod_name, suffixes in (
        ("lod1", ("_lod_b", "_lodb", "_lod_1", "_lod1", "_b")),
        ("lod2", ("_lod_c", "_lodc", "_lod_2", "_lod2", "_c")),
    ):
        if lod_name in found:
            continue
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


def _kn5_referenced_texture_names(kn5: Kn5File) -> Tuple[set[str], set[str]]:
    names = {t.name.lower() for t in kn5.textures if t.name}
    for m in kn5.materials:
        for tm in m.textures:
            if tm.texture:
                names.add(tm.texture.lower())
    stems = {Path(n).stem.lower() for n in names}
    return (names, stems)


def _select_car_skin(
    car_dir: Path,
    kn5: Kn5File,
    car_data: Optional[CarData],
    requested_skin: Optional[str] = None,
) -> Optional[Path]:
    """Select an AC skin folder under car_dir/skins/ (explicit --skin or smart default)."""
    if requested_skin is not None and requested_skin.strip().lower() == "none":
        return None
    skins_dir = car_dir / "skins"
    if not skins_dir.is_dir():
        if requested_skin:
            raise FileNotFoundError(f"Requested skin '{requested_skin}' not found: no skins/ directory in {car_dir}")
        return None

    skin_dirs = sorted(p for p in skins_dir.iterdir() if p.is_dir())
    if not skin_dirs:
        if requested_skin:
            raise FileNotFoundError(f"Requested skin '{requested_skin}' not found: skins/ is empty in {car_dir}")
        return None

    if requested_skin:
        req_l = requested_skin.strip().lower()
        for sd in skin_dirs:
            if sd.name.lower() == req_l:
                return sd
        matches = [sd for sd in skin_dirs if req_l in sd.name.lower()]
        if matches:
            return matches[0]
        avail = ", ".join(sd.name for sd in skin_dirs[:10])
        raise FileNotFoundError(f"Requested skin '{requested_skin}' not found in {skins_dir} (available: {avail})")

    kn5_names, kn5_stems = _kn5_referenced_texture_names(kn5)

    # Extract brand/model tokens to prefer e.g. Ferrari skin over BMW skin in multi-team F1 packs
    raw_tokens: List[str] = []
    for src in (car_dir.name, car_data.brand if car_data else "", car_data.name if car_data else ""):
        raw_tokens.extend(t.lower() for t in re.split(r"[^A-Za-z0-9]+", src) if len(t) >= 3)
    brand_tokens = {t for t in raw_tokens if t not in _GENERIC_BRAND_TOKENS and not t.isdigit()}

    scored: List[Tuple[Tuple[int, int, int, int, str], Path]] = []
    for sd in skin_dirs:
        match_count = 0
        for fp in sd.iterdir():
            if not fp.is_file() or fp.suffix.lower() not in _SKIN_EXTS:
                continue
            fl = fp.name.lower()
            if fl in kn5_names:
                match_count += 1
            elif fl not in _SKIN_UI_IGNORE and fp.stem.lower() in kn5_stems:
                match_count += 1
        if match_count == 0:
            continue

        skinname = ""
        team = ""
        priority = 9999
        ui_skin = sd / "ui_skin.json"
        if ui_skin.is_file():
            try:
                meta = json.loads(ui_skin.read_text(encoding="utf-8", errors="replace"))
                skinname = str(meta.get("skinname") or "").strip().lower()
                team = str(meta.get("team") or "").strip().lower()
                if meta.get("priority") is not None:
                    try:
                        priority = int(meta["priority"])
                    except (ValueError, TypeError):
                        pass
            except json.JSONDecodeError:
                pass

        sdl = sd.name.lower()
        is_default = ("default" in sdl) or (skinname == "default")
        haystack = f"{sdl} {team} {skinname}"
        matches_brand = any(tok in haystack for tok in brand_tokens) if brand_tokens else False
        tier = 0 if (is_default and matches_brand) else (1 if matches_brand else (2 if is_default else 3))
        score = (tier, 0 if is_default else 1, priority, -match_count, sdl)
        scored.append((score, sd))

    if not scored:
        return None
    scored.sort(key=lambda item: item[0])
    return scored[0][1]


def _select_track_skin(track_dir: Path, requested_skin: Optional[str] = None) -> Optional[Path]:
    """Select an AC track skin folder under track_dir/skins/ (defaults to skins/default if present)."""
    if requested_skin is not None and requested_skin.strip().lower() == "none":
        return None
    skins_dir = track_dir / "skins"
    if not skins_dir.is_dir():
        if requested_skin:
            raise FileNotFoundError(f"Requested track skin '{requested_skin}' not found: no skins/ in {track_dir}")
        return None

    if requested_skin:
        req_l = requested_skin.strip().lower()
        candidates = [p for p in skins_dir.iterdir() if p.is_dir()]
        cm_dir = skins_dir / "cm_skins"
        if cm_dir.is_dir():
            candidates.extend(p for p in cm_dir.iterdir() if p.is_dir())
        for sd in sorted(candidates):
            if sd.name.lower() == req_l:
                return sd
        for sd in sorted(candidates):
            if req_l in sd.name.lower():
                return sd
        raise FileNotFoundError(f"Requested track skin '{requested_skin}' not found in {skins_dir}")

    default_dir = skins_dir / "default"
    if default_dir.is_dir():
        has_img = any(fp.is_file() and fp.suffix.lower() in _SKIN_EXTS for fp in default_dir.iterdir())
        if has_img:
            return default_dir
    return None


def _apply_skin_to_kn5(kn5: Kn5File, skin_dir: Path) -> int:
    """Overlay matching texture files from skin_dir onto kn5.textures in-place. Returns count applied."""
    ext_rank = {".dds": 0, ".png": 1, ".tga": 2, ".bmp": 3, ".jpg": 4, ".jpeg": 5}
    by_name: Dict[str, Path] = {}
    by_stem: Dict[str, Path] = {}
    for fp in sorted(skin_dir.iterdir()):
        if not fp.is_file() or fp.suffix.lower() not in _SKIN_EXTS:
            continue
        fl = fp.name.lower()
        by_name[fl] = fp
        if fl not in _SKIN_UI_IGNORE:
            st = fp.stem.lower()
            prev = by_stem.get(st)
            if prev is None or ext_rank.get(fp.suffix.lower(), 9) < ext_rank.get(prev.suffix.lower(), 9):
                by_stem[st] = fp

    applied = 0
    seen_names: set[str] = set()
    for tex in kn5.textures:
        tl = tex.name.lower()
        seen_names.add(tl)
        src = by_name.get(tl) or by_stem.get(Path(tex.name).stem.lower())
        if src is not None:
            data = src.read_bytes()
            if data:
                tex.data = data
                tex.active = 1
                applied += 1

    # Also satisfy material texture references that were absent from kn5.textures
    for mat in kn5.materials:
        for tm in mat.textures:
            if not tm.texture:
                continue
            tl = tm.texture.lower()
            if tl in seen_names:
                continue
            src = by_name.get(tl) or by_stem.get(Path(tm.texture).stem.lower())
            if src is not None:
                data = src.read_bytes()
                if data:
                    kn5.textures.append(Kn5Texture(name=tm.texture, active=1, data=data))
                    seen_names.add(tl)
                    applied += 1
    return applied


def _fill_missing_textures_from_dir(kn5: Kn5File, tex_dir: Path) -> int:
    """Populate empty/missing KN5 texture slots from an unpacked car/track texture/ folder."""
    if not tex_dir.is_dir():
        return 0
    by_name = {fp.name.lower(): fp for fp in tex_dir.iterdir() if fp.is_file() and fp.suffix.lower() in _SKIN_EXTS}
    if not by_name:
        return 0
    filled = 0
    existing = {t.name.lower(): t for t in kn5.textures}
    for t in kn5.textures:
        if not t.data and t.name.lower() in by_name:
            t.data = by_name[t.name.lower()].read_bytes()
            t.active = 1
            filled += 1
    for mat in kn5.materials:
        for tm in mat.textures:
            if tm.texture and tm.texture.lower() not in existing and tm.texture.lower() in by_name:
                kn5.textures.append(Kn5Texture(name=tm.texture, active=1, data=by_name[tm.texture.lower()].read_bytes()))
                existing[tm.texture.lower()] = kn5.textures[-1]
                filled += 1
    return filled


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
        ini_candidates.extend(sorted(track_dir.glob("models_*.ini")))
    models_ini = next((p for p in ini_candidates if p.is_file()), None)
    if models_ini is None:
        return []

    cfg = configparser.ConfigParser(strict=False, interpolation=None)
    cfg.read_string(models_ini.read_text(encoding="utf-8", errors="replace"))
    entries: List[Tuple[Path, Tuple[float, float, float], Tuple[float, float, float]]] = []
    for section in cfg.sections():
        if not section.upper().startswith("MODEL_"):
            continue
        file_rel = cfg.get(section, "FILE", fallback="").strip().replace("\\", "/")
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


_PREVIEW_CANDIDATES = ("preview.png", "preview.jpg", "preview.jpeg", "preview.dds")


def _find_car_preview_image(car_dir: Path, skin_dir: Optional[Path]) -> Optional[Path]:
    """Find preview.png/jpg/dds in the selected skin folder, falling back to other skins or ui/."""
    search_dirs: List[Path] = []
    if skin_dir is not None and skin_dir.is_dir():
        search_dirs.append(skin_dir)
    skins_root = car_dir / "skins"
    if skins_root.is_dir():
        for sd in sorted(p for p in skins_root.iterdir() if p.is_dir()):
            if sd != skin_dir:
                search_dirs.append(sd)
    ui_dir = car_dir / "ui"
    if ui_dir.is_dir():
        search_dirs.append(ui_dir)

    for d in search_dirs:
        by_lower = {fp.name.lower(): fp for fp in d.iterdir() if fp.is_file()}
        for cand in _PREVIEW_CANDIDATES:
            hit = by_lower.get(cand)
            if hit is not None:
                return hit
    return None


def _load_track_kn5(track_dir: Path, layout: Optional[str] = None, prune_scenery: bool = True) -> Kn5File:
    """Load and merge all track .kn5 files from models[_<layout>].ini, or single .kn5 fallback."""
    entries = _parse_models_ini(track_dir, layout=layout)
    if not entries:
        return parse_kn5(_find_track_kn5(track_dir, layout=layout))
    if prune_scenery and len(entries) > 1:
        filtered = [e for e in entries if not e[0].stem.lower().startswith("heli")]
        if filtered:
            entries = filtered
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

        needs_wrapper = (
            pos != (0.0, 0.0, 0.0)
            or rot != (0.0, 0.0, 0.0)
            or "collider" in kn5_path.stem.lower()
        )
        if needs_wrapper:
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


def _load_ext_config_hidden_patterns(track_dir: Path, layout: Optional[str] = None) -> List[str]:
    """Collect mesh HIDE / IS_ACTIVE=0 patterns from CSP ext_config*.ini files in track_dir."""
    candidates: List[Path] = []
    ext_dir = track_dir / "extension"
    if ext_dir.is_dir():
        candidates.extend(sorted(ext_dir.glob("ext_config*.ini")))
    candidates.extend(sorted(track_dir.glob("ext_config*.ini")))
    if layout:
        lay_ext = track_dir / layout / "extension"
        if lay_ext.is_dir():
            candidates.extend(sorted(lay_ext.glob("ext_config*.ini")))

    patterns: List[str] = []
    seen: set[str] = set()
    for p in candidates:
        if not p.is_file():
            continue
        for pat in parse_ext_config_hide_patterns(p.read_text(encoding="utf-8", errors="replace")):
            if pat not in seen:
                seen.add(pat)
                patterns.append(pat)
    return patterns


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
    donor: Optional[str] = None,
    max_tex: int = 1024,
    wheel: Optional[str] = None,
    skin: Optional[str] = None,
) -> ConversionReport:
    car_data = load_car_data(car_dir)
    car_label = sanitize_label(label or car_dir.name, fallback="ac_car")
    kn5_path = _find_car_kn5(car_dir, car_data=car_data)
    kn5 = parse_kn5(kn5_path)
    _fill_missing_textures_from_dir(kn5, car_dir / "texture")

    skin_dir = _select_car_skin(car_dir, kn5, car_data, requested_skin=skin)
    skin_applied = _apply_skin_to_kn5(kn5, skin_dir) if skin_dir is not None else 0

    lod_kn5s: Dict[str, Kn5File] = {}
    lod_warnings: List[str] = []
    for lod_name, lod_path in _find_car_lod_kn5s(car_dir, kn5_path, car_data=car_data).items():
        try:
            lod_kn5 = parse_kn5(lod_path)
            _fill_missing_textures_from_dir(lod_kn5, car_dir / "texture")
            if skin_dir is not None:
                _apply_skin_to_kn5(lod_kn5, skin_dir)
            lod_kn5s[lod_name] = lod_kn5
        except (Kn5Error, OSError) as exc:
            lod_warnings.append(f"Skipped {lod_name} ({lod_path.name}): {exc}")

    cars_out = out_dir / "cars"
    cars_out.mkdir(parents=True, exist_ok=True)
    glb_path = cars_out / f"{car_label}.glb"
    ini_path = cars_out / f"{car_label}.ini"

    report = convert_car_kn5_to_glb(
        kn5, glb_path, max_tex_dim=max_tex, lod_kn5s=lod_kn5s or None, car_data=car_data
    )
    if skin_dir is not None:
        report.skin_used = skin_dir.name
        report.skin_textures_applied = skin_applied
    report.warnings.extend(lod_warnings)

    # Extract 5:3 car thumbnail from chosen skin preview (with fallback to other skins)
    thumb_rel: Optional[str] = None
    preview_src = _find_car_preview_image(car_dir, skin_dir)
    if preview_src is not None:
        thumb_bytes, thumb_err = make_car_thumbnail_png(
            preview_src.read_bytes(), target_size=(250, 150), name=preview_src.name
        )
        if thumb_bytes is not None:
            thumb_path = cars_out / f"{car_label}_thumb.png"
            thumb_path.write_bytes(thumb_bytes)
            thumb_rel = f"cars/{car_label}_thumb.png"
            report.has_thumb = True
        elif thumb_err:
            report.warnings.append(f"Thumbnail skipped ({preview_src.name}): {thumb_err}")

    # Synthesize missing tyre sizes from measured visual KN5 wheels if tyres.ini was absent
    geom = report.car_geometry
    if geom is not None:
        if not car_data.front_tire and geom.front_wheel_width_m and geom.front_wheel_radius_m:
            car_data.front_tire = _format_tire_size(geom.front_wheel_width_m, geom.front_wheel_radius_m)
        if not car_data.rear_tire and geom.rear_wheel_width_m and geom.rear_wheel_radius_m:
            car_data.rear_tire = _format_tire_size(geom.rear_wheel_width_m, geom.rear_wheel_radius_m)

    ini_text = generate_car_ini(
        label=car_label,
        car=car_data,
        glb_rel_path=f"cars/{car_label}.glb",
        donor=donor,
        has_interior=report.has_interior,
        wheel_label=wheel,
        thumb_rel_path=thumb_rel,
        wheelbase_mm=geom.wheelbase_mm if geom else None,
        front_track_mm=geom.front_track_mm if geom else None,
        rear_track_mm=geom.rear_track_mm if geom else None,
        ride_height_mm=geom.ride_height_mm if geom else None,
        length_mm=geom.length_mm if geom else None,
        width_mm=geom.width_mm if geom else None,
        height_mm=geom.height_mm if geom else None,
        seat_override=geom.adjusted_seat if geom else None,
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
    skin: Optional[str] = None,
    prune_scenery: bool = True,
) -> ConversionReport:
    track_label = sanitize_label(label or _default_track_label(track_dir, layout), fallback="ac_track")
    track_name = _read_track_name(track_dir, track_label, layout=layout)
    kn5 = _load_track_kn5(track_dir, layout=layout, prune_scenery=prune_scenery)

    skin_dir = _select_track_skin(track_dir, requested_skin=skin)
    skin_applied = _apply_skin_to_kn5(kn5, skin_dir) if skin_dir is not None else 0

    courses_out = out_dir / "courses"
    courses_out.mkdir(parents=True, exist_ok=True)
    glb_path = courses_out / f"{track_label}.glb"
    ini_path = courses_out / f"{track_label}.ini"

    ai_rel: Optional[str] = None
    ai_points: Optional[List[AiPoint]] = None
    synth_cps = None
    fast_lane_path = _find_fast_lane(track_dir, layout=layout)
    if fast_lane_path is not None:
        ai_points = parse_fast_lane(fast_lane_path)
        ai_csv_path = courses_out / f"{track_label}_ai.csv"
        write_ai_line_csv(ai_points, ai_csv_path)
        ai_rel = f"courses/{track_label}_ai.csv"
        synth_cps = generate_checkpoints_from_ai_line(ai_points)

    surface_rules = _load_surface_rules(track_dir, layout=layout)
    hidden_patterns = _load_ext_config_hidden_patterns(track_dir, layout=layout)
    report = convert_track_kn5_to_glb(
        kn5,
        glb_path,
        max_tex_dim=max_tex,
        synthetic_checkpoints=synth_cps,
        extra_col_rules=surface_rules,
        prune_scenery=prune_scenery,
        ai_points=ai_points,
        hidden_mesh_patterns=hidden_patterns,
    )
    if skin_dir is not None:
        report.skin_used = skin_dir.name
        report.skin_textures_applied = skin_applied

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
    p_car.add_argument("--donor", type=str, default=None, help="GT4 donor car label (default: auto by class/drivetrain)")
    p_car.add_argument("--wheel", type=str, default=None, help="Optional [model] wheel label")
    p_car.add_argument("--skin", type=str, default=None, help="Skin folder under skins/ (default: auto; 'none' to disable)")
    p_car.add_argument("--max-tex", type=int, default=1024, help="Max PNG texture dimension (default: 1024)")

    p_trk = sub.add_parser("track", help="Convert an Assetto Corsa track folder")
    p_trk.add_argument("source", type=Path, help="Path to AC track folder (containing .kn5 and optional ai/fast_lane.ai)")
    p_trk.add_argument("-o", "--out", type=Path, default=None, help="Output mod directory (default: ./out_<label>)")
    p_trk.add_argument("--label", type=str, default=None, help="Override GT4 course label")
    p_trk.add_argument("--donor", type=str, default="tsukuba", help="GT4 donor course label")
    p_trk.add_argument("--layout", type=str, default=None, help="Optional AC track layout subfolder")
    p_trk.add_argument("--skin", type=str, default=None, help="Skin folder under skins/ (default: skins/default if present; 'none' to disable)")
    p_trk.add_argument("--max-tex", type=int, default=2048, help="Max PNG texture dimension (default: 2048)")
    p_trk.add_argument(
        "--prune-scenery",
        action=argparse.BooleanOptionalAction,
        default=True,
        help="Prune KSLAYER4/5, 3D bbGrass, parked vehicles, helicopters and distant clutter (default: on)",
    )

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
                skin=args.skin,
            )
            skin_info = f", skin={rep.skin_used}({rep.skin_textures_applied})" if rep.skin_used else ""
            print(
                f"ac2gt4 car OK -> {out_dir} "
                f"(meshes={rep.meshes_written}, textures={rep.textures_written}, "
                f"failed_tex={rep.failed_textures}, steering_wheel={rep.has_steering_wheel}, "
                f"interior={rep.has_interior}, thumb={rep.has_thumb}, lods={rep.lods_written}{skin_info})"
            )
        else:
            rep = convert_track_dir(
                src,
                out_dir,
                label=args.label,
                donor=args.donor,
                layout=args.layout,
                max_tex=args.max_tex,
                skin=args.skin,
                prune_scenery=args.prune_scenery,
            )
            skin_info = f", skin={rep.skin_used}({rep.skin_textures_applied})" if rep.skin_used else ""
            print(
                f"ac2gt4 track OK -> {out_dir} "
                f"(meshes={rep.meshes_written}, batched={rep.batched_nodes_before}->{rep.batched_nodes_after}, "
                f"pruned={rep.scenery_nodes_pruned}n/{rep.scenery_tris_pruned}t, "
                f"textures={rep.textures_written}, failed_tex={rep.failed_textures}, "
                f"col_tris={rep.col_triangles_after}, col_verts={rep.col_vertices_after}, "
                f"starts={rep.start_markers}, checkpoints={rep.checkpoints}{skin_info})"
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
