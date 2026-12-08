#!/usr/bin/env python3
"""Unified offline photorealism baker for Google Colab G4 (NVIDIA RTX PRO 6000 Blackwell).

Combines three runtime-ready stages aligned 1:1 with gt3r/gt4r native loaders and Red Team
constraints (#384):
  1. Dual-radius Ray-Traced Vertex AO + Contact Shadows + Bent Sky-Visibility (`COLOR_0`
     VEC3/VEC4 FLOAT) + `COL_*` road sky-visibility (0.00 ms runtime GPU cost on Quest 3).
  2. Real Geometry-Rendered Per-Track IBL Cubemap Probes (6 faces, 7 GGX pre-filtered mips,
     KTX2 ASTC 4x4) raytraced directly from track GLB geometry (Interlagos, Spa, etc.) +
     calibrated sky dome, replacing generic procedural reflections.
  3. Offline Toksvig / Roughness-Specular-AA pre-filtering strictly restricted to safe
     opaque tileable surfaces (asphalt, kerbs/zebras, concrete, gravel, grass) — never
     touching mixed atlases, sponsor boards, liveries, or MASK/BLEND cutouts — followed by
     KTX2 ASTC 6x6 (tracks) / 4x4 (cars) repacking.

Hardware acceleration:
  - Uses NVIDIA Warp (`warp-lang`) CUDA BVH/RT on Colab G4 for Stages 1 & 2, and PyTorch
    CUDA for GGX cubemap pre-filtering, with deterministic NumPy CPU fallbacks for local
    unit tests and verification.

Examples:
    # Dry-run inspection + Colab G4 time estimate on a folder of tracks/cars
    python tools/remaster_colab/bake_g4_photoreal.py --input-dir ./assets_raw --output-dir ./assets_g4 --dry-run

    # Full G4 bake for Interlagos + Spa + hero cars
    python tools/remaster_colab/bake_g4_photoreal.py \
        --tracks interlagos.glb spa.glb \
        --cars renault_f1_r26.glb ferrari_248_f1.glb \
        --output-dir ./out_g4 --keep-png-fallback
"""

from __future__ import annotations

import argparse
from concurrent.futures import ThreadPoolExecutor
from dataclasses import asdict, dataclass, field
import fnmatch
import gc
import hashlib
import io
import json
import math
import os
from pathlib import Path
import re
import struct
import subprocess
import sys
import tempfile
import time
from typing import Any, Sequence

import numpy as np
from PIL import Image

TOOL_DIR = Path(__file__).resolve().parent
if str(TOOL_DIR) not in sys.path:
    sys.path.insert(0, str(TOOL_DIR))

import bake_ao_colab  # noqa: E402
import bake_ibl_probes  # noqa: E402
import glb_to_astc  # noqa: E402
import ktx2_writer  # noqa: E402
import pack_remaster  # noqa: E402


# ---------------------------------------------------------------------------
# Full catalog presets & texture safety rules (Red Team #384 + CEO #391)
# ---------------------------------------------------------------------------

COLAB_G4_UNITS_PER_HOUR = 6.6

HERO_TRACK_SKY_PRESETS: dict[str, str] = {
    "interlagos": "noon",
    "spa": "overcast",
    "monza": "noon",
    "imola": "noon",
    "nurburgring": "overcast",
    "nuerburgring": "overcast",
    "nordschleife": "overcast",
    "silverstone": "overcast",
    "brands_hatch": "overcast",
    "donington": "overcast",
    "zolder": "overcast",
    "mugello": "noon",
    "barcelona": "noon",
    "red_bull_ring": "noon",
    "spielberg": "noon",
    "suzuka": "noon",
    "tsukuba": "golden_hour",
    "laguna_seca": "golden_hour",
    "bathurst": "golden_hour",
    "vallelunga": "noon",
    "magione": "noon",
    "zandvoort": "overcast",
}

HERO_CAR_HINTS = (
    "renault",
    "r26",
    "ferrari",
    "248",
    "f2004",
    "audi",
    "r8",
    "r10",
    "car",
    "f1",
    "coupe",
    "porsche",
    "bmw",
    "mclaren",
    "mercedes",
    "amg",
    "lamborghini",
    "nissan",
    "toyota",
    "honda",
    "mazda",
    "subaru",
    "mitsubishi",
    "ford",
    "chevrolet",
    "corvette",
    "dodge",
    "viper",
    "lotus",
    "pagani",
    "bugatti",
    "aston",
    "alfa",
    "maserati",
    "jaguar",
    "koenigsegg",
    "shelby",
    "acura",
    "lexus",
    "infiniti",
    "volkswagen",
    "vw",
    "golf",
    "peugeot",
    "citroen",
    "lancia",
    "fiat",
    "abarth",
    "mini",
    "volvo",
    "saab",
    "opel",
    "vauxhall",
    "holden",
    "pontiac",
    "plymouth",
    "chrysler",
    "cadillac",
    "gt3",
    "gt4",
    "gt2",
    "gt40",
    "gtr",
    "nsx",
    "supra",
    "rx7",
    "rx8",
    "skyline",
    "silvia",
    "impreza",
    "lancer",
    "evo",
    "civic",
    "s2000",
    "miata",
    "mx5",
    "mustang",
    "camaro",
    "challenger",
    "charger",
    "zonda",
    "huayra",
    "gallardo",
    "murcielago",
    "aventador",
    "huracan",
    "elise",
    "exige",
    "evora",
    "911",
    "cayman",
    "boxster",
    "m3",
    "m4",
    "m5",
    "sls",
    "slr",
    "clk",
    "dtm",
    "lmp",
    "formula",
    "kart",
    "sedan",
    "hatch",
    "roadster",
    "spyder",
    "spider",
    "berlinetta",
    "stradale",
    "competizione",
    "challenge",
    "wrx",
    "sti",
)

TRACK_NAME_HINTS = (
    "circuit",
    "ring",
    "speedway",
    "raceway",
    "autodromo",
    "track",
    "course",
    "rally",
    "hillclimb",
    "touge",
    "oval",
    "kartodromo",
    "motorsport",
    "park",
    "gp",
)

SAFE_TILEABLE_TOKENS = (
    "asphalt",
    "tarmac",
    "road",
    "track",
    "kerb",
    "curb",
    "zebra",
    "concrete",
    "cement",
    "rumble",
    "gravel",
    "sand",
    "grass",
    "turf",
    "pitlane",
    "apron",
    "pavement",
    "cobble",
)

UNSAFE_TEXTURE_TOKENS = (
    "sponsor",
    "sign",
    "board",
    "logo",
    "banner",
    "decal",
    "flag",
    "tree",
    "foliage",
    "leaf",
    "leaves",
    "bush",
    "fence",
    "wire",
    "net",
    "glass",
    "window",
    "atlas",
    "ui",
    "hud",
    "font",
    "number",
    "plate",
    "livery",
    "cockpit",
    "dash",
    "gauge",
    "mirror",
    "sky",
    "cloud",
    "crowd",
    "marshal",
    "anim",
)


@dataclass
class DualRadiusAoConfig:
    num_samples: int = 256
    max_distance: float = 25.0
    contact_distance: float = 1.8
    contact_weight: float = 0.35
    ray_bias: float = 0.02
    ground_bounce: float = 0.35
    ao_min: float = 0.45
    interior_ao_min: float = 0.60
    ao_power: float = 1.05
    srgb_encode: bool = True
    bent_sky_tint: float = 0.06
    sky_vis_col: bool = True
    col_height_offset: float = 0.35
    col_sky_min: float = 0.12
    backend: str = "auto"  # "auto" | "cuda" | "warp" | "numpy"
    require_cuda: bool = False


@dataclass
class TrackIblConfig:
    size: int = bake_ibl_probes.DEFAULT_PROBE_SIZE
    mip_count: int = bake_ibl_probes.DEFAULT_MIP_COUNT
    ggx_samples: int = 128
    max_ray_distance: float = 1500.0
    sky_preset: str = "noon"
    probe_origin: tuple[float, float, float] | None = None
    probe_height_offset: float = 1.5
    srgb: bool = False
    quality: str = "thorough"
    backend: str = "auto"  # "auto" | "cuda" | "warp" | "numpy"
    require_cuda: bool = False
    ggx_backend: str = "auto"  # "auto" | "torch" | "numpy"
    astcenc_bin: str | Path | None = None
    allow_fallback: bool = False


@dataclass
class ToksvigConfig:
    enabled: bool = True
    roughness_strength: float = 0.55
    albedo_aa_strength: float = 0.14
    max_roughness_floor: float = 0.96


@dataclass
class G4PipelineConfig:
    ao_samples: int = 256
    probe_size: int = 128
    probe_mips: int = 7
    probe_ggx_samples: int = 128
    toksvig: ToksvigConfig = field(default_factory=ToksvigConfig)
    skip_ao: bool = False
    skip_ibl: bool = False
    skip_toksvig: bool = False
    skip_astc: bool = False
    keep_png_fallback: bool = False
    astc_quality: str = "medium"
    srgb: bool = False
    backend: str = "auto"
    require_cuda: bool = False
    astcenc_bin: str | Path | None = None
    allow_fallback: bool = False
    workers: int = min(8, os.cpu_count() or 1)


@dataclass
class AssetInspection:
    input_path: str
    asset_type: str  # "track" | "car"
    slug: str
    sky_preset: str
    astc_block: str
    input_bytes: int
    occluder_triangles: int
    visual_vertices: int
    col_vertices: int
    total_images: int
    ktx2_images: int
    safe_tileable_images: list[str]
    skipped_images: list[dict[str, str]]
    probe_origin: list[float] | None
    estimated_g4_seconds: float


@dataclass
class AssetBakeReport:
    input_path: str
    output_glb: str | None
    output_probe_ktx2: str | None
    asset_type: str
    slug: str
    backend_ao: str
    backend_ibl: str
    occluder_triangles: int
    baked_visual_vertices: int
    baked_col_vertices: int
    mean_ao: float
    mean_contact_ao: float
    mean_col_sky_vis: float
    toksvig_filtered_images: int
    toksvig_skipped_images: int
    toksvig_updated_materials: int
    astc_converted_images: int
    astc_kept_ktx2_images: int
    input_bytes: int
    output_bytes: int
    vram_before_bytes: int
    vram_after_bytes: int
    elapsed_seconds: float


# ---------------------------------------------------------------------------
# Classification & slug helpers
# ---------------------------------------------------------------------------

def _slugify(name: str) -> str:
    stem = Path(name).stem.lower()
    slug = re.sub(r"[^a-z0-9]+", "_", stem).strip("_")
    return slug or "asset"


def _classify_asset_from_doc(doc: dict[str, Any]) -> str | None:
    """Infer 'track' vs 'car' from glTF node names when filename/folder cues are ambiguous."""
    nodes = doc.get("nodes") or []
    names_upper = [str(n.get("name", "")).upper() for n in nodes]
    names_lower = [n.lower() for n in names_upper]

    if any(n.startswith(("COL_", "START_", "AI_LINE", "CP_", "SKY_")) for n in names_upper):
        return "track"

    car_node_tokens = (
        "wheel",
        "cockpit",
        "steering",
        "caliper",
        "windshield",
        "headlight",
        "taillight",
        "chassis",
        "lod1",
        "lod_1",
        "lod2",
        "lod_2",
    )
    if any(any(tok in name for tok in car_node_tokens) for name in names_lower):
        return "car"

    # Fallback heuristic from accessor POSITION bounds: tracks span > 30m, cars < 15m.
    accessors = doc.get("accessors") or []
    max_span = 0.0
    for acc in accessors:
        if acc.get("type") == "VEC3" and "min" in acc and "max" in acc:
            lo = acc["min"]
            hi = acc["max"]
            if len(lo) == 3 and len(hi) == 3:
                span = max(abs(hi[0] - lo[0]), abs(hi[1] - lo[1]), abs(hi[2] - lo[2]))
                if span > max_span:
                    max_span = span
    if max_span > 0.0:
        return "track" if max_span >= 25.0 else "car"
    return None


def classify_asset(
    path: str | Path,
    explicit_type: str = "auto",
    *,
    doc: dict[str, Any] | None = None,
) -> tuple[str, str, str]:
    """Return (asset_type, slug, sky_preset) for a GLB path."""
    p = Path(path)
    slug = _slugify(str(p))
    parts_lower = [part.lower() for part in p.parts[:-1]]
    slug_tokens = set(slug.split("_"))

    if explicit_type in ("track", "car"):
        asset_type = explicit_type
    else:
        if any(d in ("tracks", "track", "courses", "course") for d in parts_lower):
            asset_type = "track"
        elif any(d in ("cars", "car", "vehicles", "models") for d in parts_lower):
            asset_type = "car"
        elif any(k in slug for k in HERO_TRACK_SKY_PRESETS):
            asset_type = "track"
        elif any((k in slug_tokens if len(k) <= 3 else k in slug) for k in HERO_CAR_HINTS):
            asset_type = "car"
        elif any((k in slug_tokens if len(k) <= 3 else k in slug) for k in TRACK_NAME_HINTS):
            asset_type = "track"
        elif doc is not None:
            inferred = _classify_asset_from_doc(doc)
            asset_type = inferred if inferred is not None else "car"
        else:
            asset_type = "car"

    sky_preset = "noon"
    for track_key, preset in HERO_TRACK_SKY_PRESETS.items():
        if track_key in slug:
            sky_preset = preset
            break
    return asset_type, slug, sky_preset


def default_ao_config(
    asset_type: str,
    *,
    samples: int = 256,
    backend: str = "auto",
    require_cuda: bool = False,
) -> DualRadiusAoConfig:
    if asset_type == "car":
        return DualRadiusAoConfig(
            num_samples=samples,
            max_distance=4.0,
            contact_distance=0.45,
            contact_weight=0.40,
            ray_bias=0.008,
            ground_bounce=0.30,
            ao_min=0.45,
            interior_ao_min=0.60,
            ao_power=1.08,
            srgb_encode=True,
            bent_sky_tint=0.04,
            sky_vis_col=False,
            backend=backend,
            require_cuda=require_cuda,
        )
    return DualRadiusAoConfig(
        num_samples=samples,
        max_distance=25.0,
        contact_distance=1.8,
        contact_weight=0.35,
        ray_bias=0.02,
        ground_bounce=0.35,
        ao_min=0.45,
        interior_ao_min=0.60,
        ao_power=1.05,
        srgb_encode=True,
        bent_sky_tint=0.06,
        sky_vis_col=True,
        backend=backend,
        require_cuda=require_cuda,
    )


def estimate_g4_seconds(
    *,
    visual_vertices: int,
    col_vertices: int,
    occluder_triangles: int,
    ao_samples: int,
    is_track: bool,
    probe_size: int,
    probe_ggx_samples: int,
    images_to_encode: int,
) -> float:
    """Estimate wall-clock seconds on Colab G4 (RTX PRO 6000 Blackwell, 188 RT Cores).

    Calibrated conservatively for Warp BVH build + RT ray queries + PyTorch GGX + astcenc CPU.
    """
    bvh_build_s = 0.4 + (occluder_triangles / 2_000_000.0) * 1.2
    total_rays = (visual_vertices + col_vertices) * max(1, ao_samples)
    # RTX PRO 6000 Blackwell (188 RT Cores) sustains >1.5G coherent AO rays/s in Warp;
    # use conservative 400M rays/s effective throughput including launch/transfer overhead.
    ao_trace_s = 0.25 + (total_rays / 400_000_000.0)
    ibl_s = 0.0
    if is_track:
        ibl_rays = 6 * probe_size * probe_size * 2  # primary + sun shadow ray
        ibl_s = 0.3 + (ibl_rays / 300_000_000.0) + (probe_ggx_samples / 128.0) * 0.6
    astc_s = images_to_encode * 0.18
    io_overhead_s = 0.8
    return round(bvh_build_s + ao_trace_s + ibl_s + astc_s + io_overhead_s, 2)


# ---------------------------------------------------------------------------
# Stage 1: Dual-Radius Ray-Traced Vertex AO + Contact Shadows + Bent Sky-Vis
# ---------------------------------------------------------------------------

def _raycast_closest_numpy(
    origins: np.ndarray,
    directions: np.ndarray,
    tri_v0: np.ndarray,
    tri_e1: np.ndarray,
    tri_e2: np.ndarray,
    max_distance: float,
    chunk_size: int = 2048,
) -> tuple[np.ndarray, np.ndarray]:
    """Vectorized Moller-Trumbore closest-hit raycast on CPU via NumPy.

    Returns:
        hit_t: (N,) float32 closest hit distance (np.inf on miss)
        hit_tri: (N,) int32 triangle index (-1 on miss)
    """
    num_rays = len(origins)
    num_tris = len(tri_v0)
    hit_t = np.full(num_rays, np.inf, dtype=np.float32)
    hit_tri = np.full(num_rays, -1, dtype=np.int32)
    if num_rays == 0 or num_tris == 0:
        return hit_t, hit_tri

    eps = 1e-7
    tri_chunk = 512
    for r0 in range(0, num_rays, chunk_size):
        r1 = min(num_rays, r0 + chunk_size)
        ro = origins[r0:r1]
        rd = directions[r0:r1]
        best_t = np.full(r1 - r0, np.inf, dtype=np.float32)
        best_idx = np.full(r1 - r0, -1, dtype=np.int32)

        for t0 in range(0, num_tris, tri_chunk):
            t1 = min(num_tris, t0 + tri_chunk)
            v0 = tri_v0[t0:t1]
            e1 = tri_e1[t0:t1]
            e2 = tri_e2[t0:t1]

            pvec = np.cross(rd[:, None, :], e2[None, :, :])
            det = np.einsum("amk,mk->am", pvec, e1)
            valid = np.abs(det) > eps
            inv_det = np.where(valid, 1.0 / np.where(valid, det, 1.0), 0.0)

            tvec = ro[:, None, :] - v0[None, :, :]
            u = np.einsum("amk,amk->am", tvec, pvec) * inv_det
            valid &= (u >= 0.0) & (u <= 1.0)

            qvec = np.cross(tvec, e1[None, :, :])
            v = np.einsum("ak,amk->am", rd, qvec) * inv_det
            valid &= (v >= 0.0) & (u + v <= 1.0)

            t = np.einsum("mk,amk->am", e2, qvec) * inv_det
            valid &= (t > 1e-5) & (t <= max_distance)

            if np.any(valid):
                t_masked = np.where(valid, t, np.inf)
                local_min_idx = np.argmin(t_masked, axis=1)
                local_min_t = t_masked[np.arange(r1 - r0), local_min_idx]
                better = local_min_t < best_t
                best_t = np.where(better, local_min_t, best_t)
                best_idx = np.where(better, t0 + local_min_idx, best_idx)

        hit_t[r0:r1] = best_t
        hit_tri[r0:r1] = best_idx
    return hit_t, hit_tri


def _make_dual_radius_warp_kernels(wp: Any):
    """Lazily define NVIDIA Warp GPU kernels for dual-radius AO + IBL track raytracing."""

    @wp.kernel
    def dual_radius_ao_kernel(
        mesh_id: wp.uint64,
        positions: wp.array(dtype=wp.vec3),
        normals: wp.array(dtype=wp.vec3),
        samples: wp.array(dtype=wp.vec3),
        num_samples: int,
        ray_bias: float,
        max_distance: float,
        contact_distance: float,
        contact_weight: float,
        ground_bounce: float,
        ao_min: float,
        ao_power: float,
        srgb_encode: int,
        bent_sky_tint: float,
        out_rgb: wp.array(dtype=wp.vec3),
        out_contact: wp.array(dtype=float),
    ):
        tid = wp.tid()
        p = positions[tid]
        n = wp.normalize(normals[tid])

        up = wp.vec3(0.0, 1.0, 0.0)
        if wp.abs(n[1]) > 0.99:
            up = wp.vec3(1.0, 0.0, 0.0)
        tangent = wp.normalize(wp.cross(up, n))
        bitangent = wp.cross(n, tangent)

        origin = p + n * ray_bias
        macro_accum = float(0.0)
        weight_sum = float(0.0)
        contact_occ = float(0.0)
        bent_y_sum = float(0.0)
        unocc_count = float(0.0)

        for s in range(num_samples):
            ls = samples[s]
            d = wp.normalize(tangent * ls[0] + bitangent * ls[1] + n * ls[2])
            w = ground_bounce
            if d[1] >= 0.0:
                w = 1.0
            weight_sum = weight_sum + w
            q = wp.mesh_query_ray(mesh_id, origin, d, max_distance)
            if not q.result:
                macro_accum = macro_accum + w
                bent_y_sum = bent_y_sum + wp.clamp(d[1], -1.0, 1.0)
                unocc_count = unocc_count + 1.0
            else:
                if q.t < contact_distance:
                    falloff = 1.0 - (q.t / wp.max(contact_distance, 1e-4))
                    contact_occ = contact_occ + falloff

        raw_macro = macro_accum / wp.max(weight_sum, 1e-6)
        contact_vis = 1.0 - wp.clamp(contact_occ / wp.max(float(num_samples), 1.0), 0.0, 1.0)
        combined = raw_macro * ((1.0 - contact_weight) + contact_weight * contact_vis)
        shaped = wp.pow(wp.clamp(combined, 0.0, 1.0), ao_power)
        ao_val = ao_min + (1.0 - ao_min) * shaped
        if srgb_encode != 0:
            floor_lin = wp.pow(wp.clamp(ao_min, 0.0, 1.0), 2.2)
            ao_lin = floor_lin + (1.0 - floor_lin) * shaped
            ao_val = wp.pow(wp.clamp(ao_lin, 0.0, 1.0), 1.0 / 2.2)

        bent_y = bent_y_sum / wp.max(unocc_count, 1.0)
        # Subtle bent sky-visibility tint: slightly cooler where sky-exposed, warmer in ground crevices.
        cool_shift = bent_sky_tint * wp.clamp(bent_y, -1.0, 1.0)
        r = wp.clamp(ao_val * (1.0 - cool_shift * 0.45), ao_min, 1.0)
        g = wp.clamp(ao_val, ao_min, 1.0)
        b = wp.clamp(ao_val * (1.0 + cool_shift * 0.55), ao_min, 1.0)
        out_rgb[tid] = wp.vec3(r, g, b)
        out_contact[tid] = contact_vis

    @wp.kernel
    def track_ibl_face_kernel(
        mesh_id: wp.uint64,
        tri_albedo: wp.array(dtype=wp.vec3),
        tri_normal: wp.array(dtype=wp.vec3),
        origin: wp.vec3,
        ray_dirs: wp.array(dtype=wp.vec3),
        max_distance: float,
        sun_dir: wp.vec3,
        sun_color: wp.vec3,
        sky_ambient: wp.vec3,
        ground_ambient: wp.vec3,
        out_hit_rgb: wp.array(dtype=wp.vec3),
        out_hit_mask: wp.array(dtype=int),
    ):
        tid = wp.tid()
        d = ray_dirs[tid]
        q = wp.mesh_query_ray(mesh_id, origin, d, max_distance)
        if not q.result:
            out_hit_mask[tid] = 0
            out_hit_rgb[tid] = wp.vec3(0.0, 0.0, 0.0)
            return

        face_id = q.face
        albedo = tri_albedo[face_id]
        n = tri_normal[face_id]
        if wp.dot(n, d) > 0.0:
            n = -n

        hit_pos = origin + d * q.t + n * 0.05
        ndotl = wp.max(wp.dot(n, sun_dir), 0.0)
        shadow = float(1.0)
        if ndotl > 0.001:
            sq = wp.mesh_query_ray(mesh_id, hit_pos, sun_dir, max_distance)
            if sq.result:
                shadow = 0.0

        hemi_t = wp.clamp(n[1] * 0.5 + 0.5, 0.0, 1.0)
        ambient = ground_ambient * (1.0 - hemi_t) + sky_ambient * hemi_t
        direct = sun_color * (ndotl * shadow * 0.55)
        rad = wp.cw_mul(albedo, ambient + direct)
        out_hit_mask[tid] = 1
        out_hit_rgb[tid] = rad

    return dual_radius_ao_kernel, track_ibl_face_kernel


def _bake_dual_radius_ao_numpy(
    positions: np.ndarray,
    normals: np.ndarray,
    tri_v0: np.ndarray,
    tri_e1: np.ndarray,
    tri_e2: np.ndarray,
    local_samples: np.ndarray,
    cfg: DualRadiusAoConfig,
    *,
    ao_min_override: float | None = None,
) -> tuple[np.ndarray, np.ndarray]:
    """Deterministic NumPy fallback for dual-radius AO + contact shadows + bent sky-vis."""
    num_verts = len(positions)
    num_samples = len(local_samples)
    if num_verts == 0:
        return np.zeros((0, 3), dtype=np.float32), np.zeros((0,), dtype=np.float32)
    if len(tri_v0) == 0:
        return np.ones((num_verts, 3), dtype=np.float32), np.ones((num_verts,), dtype=np.float32)

    tangent, bitangent = bake_ao_colab._build_orthonormal_basis(normals)
    origins_base = positions + normals * np.float32(cfg.ray_bias)

    dirs = (
        tangent[:, None, :] * local_samples[None, :, 0:1]
        + bitangent[:, None, :] * local_samples[None, :, 1:2]
        + normals[:, None, :] * local_samples[None, :, 2:3]
    )
    dirs /= np.maximum(np.linalg.norm(dirs, axis=2, keepdims=True), 1e-8)

    origins = np.broadcast_to(origins_base[:, None, :], (num_verts, num_samples, 3)).reshape(-1, 3)
    dirs_flat = dirs.reshape(-1, 3)

    hit_t, _ = _raycast_closest_numpy(origins, dirs_flat, tri_v0, tri_e1, tri_e2, cfg.max_distance)
    hit_t_2d = hit_t.reshape((num_verts, num_samples))
    missed = ~np.isfinite(hit_t_2d)

    weights = np.where(dirs[:, :, 1] >= 0.0, 1.0, float(cfg.ground_bounce)).astype(np.float32)
    raw_macro = np.sum(missed.astype(np.float32) * weights, axis=1) / np.maximum(np.sum(weights, axis=1), 1e-6)

    in_contact = (~missed) & (hit_t_2d < float(cfg.contact_distance))
    falloff = np.where(
        in_contact,
        1.0 - (np.minimum(hit_t_2d, float(cfg.contact_distance)) / max(float(cfg.contact_distance), 1e-4)),
        0.0,
    ).astype(np.float32)
    contact_vis = 1.0 - np.clip(np.mean(falloff, axis=1), 0.0, 1.0)

    combined = raw_macro * ((1.0 - float(cfg.contact_weight)) + float(cfg.contact_weight) * contact_vis)
    shaped = np.power(np.clip(combined, 0.0, 1.0), float(cfg.ao_power))
    eff_ao_min = float(cfg.ao_min if ao_min_override is None else ao_min_override)
    if cfg.srgb_encode:
        floor_lin = float(np.clip(eff_ao_min, 0.0, 1.0)) ** 2.2
        ao_lin = floor_lin + (1.0 - floor_lin) * shaped
        ao_val = np.power(np.clip(ao_lin, 0.0, 1.0), 1.0 / 2.2).astype(np.float32)
    else:
        ao_val = (eff_ao_min + (1.0 - eff_ao_min) * shaped).astype(np.float32)

    unocc_count = np.maximum(np.sum(missed.astype(np.float32), axis=1), 1.0)
    bent_y = np.sum(np.where(missed, np.clip(dirs[:, :, 1], -1.0, 1.0), 0.0), axis=1) / unocc_count
    cool_shift = float(cfg.bent_sky_tint) * np.clip(bent_y, -1.0, 1.0)

    r = np.clip(ao_val * (1.0 - cool_shift * 0.45), eff_ao_min, 1.0)
    g = np.clip(ao_val, eff_ao_min, 1.0)
    b = np.clip(ao_val * (1.0 + cool_shift * 0.55), eff_ao_min, 1.0)
    rgb = np.stack([r, g, b], axis=1).astype(np.float32)
    return rgb, contact_vis.astype(np.float32)


def _decode_ktx2_mean_linear_rgb(
    raw: bytes,
    astcenc_bin: str | Path | None = None,
) -> np.ndarray | None:
    """Decode mean linear RGB from a KTX2 ASTC 2D image using its smallest mip level.

    Supports both pure-Python void-extent ASTC blocks (zero external deps, fast) and
    real ASTC blocks via `astcenc -dl`. Returns None if decoding fails.
    """
    try:
        info = ktx2_writer.parse_ktx2_header(raw)
        spec = ktx2_writer.VK_FORMAT_TO_SPEC[info["vkFormat"]]
        levels = info["levels"]
        if not levels:
            return None
        lv = levels[-1]
        off = int(lv["byteOffset"])
        blen = int(lv["byteLength"])
        lw = int(lv["width"])
        lh = int(lv["height"])
        payload = raw[off : off + blen]
        if len(payload) != blen or blen == 0 or (blen % ktx2_writer.ASTC_BLOCK_BYTES) != 0:
            return None

        # Fast pure-Python path for void-extent (constant-color) ASTC blocks.
        blocks = np.frombuffer(payload, dtype=np.uint8).reshape((-1, 16))
        if np.all((blocks[:, 0] == 0xFC) & (blocks[:, 1] == 0xFD)):
            u16 = blocks[:, 8:16].copy().view("<u2").reshape((-1, 4))
            rgb_srgb = u16[:, :3].astype(np.float32) / 65535.0
            lin = np.power(np.clip(rgb_srgb, 0.0, 1.0), 2.2)
            return lin.mean(axis=0).astype(np.float32)

        binary = ktx2_writer.find_astcenc(astcenc_bin)
        if binary is None:
            return None

        astc_hdr = (
            ktx2_writer.ASTC_FILE_MAGIC
            + bytes([spec.block_w, spec.block_h, 1])
            + lw.to_bytes(3, "little")
            + lh.to_bytes(3, "little")
            + (1).to_bytes(3, "little")
        )
        with tempfile.TemporaryDirectory(prefix="gt4_ktx2_albedo_") as tmpdir:
            in_astc = Path(tmpdir) / "mip.astc"
            out_png = Path(tmpdir) / "mip.png"
            in_astc.write_bytes(astc_hdr + payload)
            proc = subprocess.run(
                [binary, "-dl", str(in_astc), str(out_png), "-silent"],
                capture_output=True,
                text=True,
                check=False,
            )
            if proc.returncode != 0 or not out_png.exists():
                return None
            pil = Image.open(out_png).convert("RGB")
            arr = np.asarray(pil, dtype=np.float32) / 255.0
            lin = np.power(np.clip(arr, 0.0, 1.0), 2.2)
            return lin.mean(axis=(0, 1)).astype(np.float32)
    except Exception:
        return None


def _extract_scene_geometry(
    doc: dict[str, Any],
    bin_data: bytes,
    *,
    astcenc_bin: str | Path | None = None,
    lod_group: int | None = 0,
) -> tuple[np.ndarray, np.ndarray, np.ndarray, np.ndarray, np.ndarray | None]:
    """Extract opaque visual occluder mesh + per-triangle linear albedo + suggested probe origin.

    Args:
        doc: Parsed glTF JSON dict.
        bin_data: GLB binary chunk bytes.
        astcenc_bin: Optional explicit path to `astcenc` for decoding KTX2 ASTC albedos.
        lod_group: Restrict extraction to a single LOD group (default 0 = LOD0) so overlapping
            LOD1/LOD2 meshes never pollute BVH / IBL / SH raytracing. Pass None for all LODs.

    Returns:
        occ_verts: (V, 3) float32
        occ_tris: (T, 3) int32
        tri_albedos: (T, 3) float32 linear RGB
        tri_normals: (T, 3) float32 unit face normals
        probe_origin: (3,) float32 or None
    """
    meshes: list[dict[str, Any]] = doc.get("meshes") or []
    nodes: list[dict[str, Any]] = doc.get("nodes") or []
    materials: list[dict[str, Any]] = doc.get("materials") or []
    textures: list[dict[str, Any]] = doc.get("textures") or []
    images: list[dict[str, Any]] = doc.get("images") or []
    buffer_views: list[dict[str, Any]] = doc.get("bufferViews") or []

    # Cache average linear RGB per image index (for realistic IBL ray hit colors).
    img_mean_cache: dict[int, np.ndarray] = {}
    neutral_ktx2_fallback = np.array([0.35, 0.35, 0.35], dtype=np.float32)

    def mean_image_linear_rgb(img_idx: int) -> np.ndarray:
        if img_idx in img_mean_cache:
            return img_mean_cache[img_idx]
        default_col = np.array([1.0, 1.0, 1.0], dtype=np.float32)
        if img_idx < 0 or img_idx >= len(images):
            img_mean_cache[img_idx] = default_col
            return default_col
        raw = glb_to_astc._extract_image_bytes(images[img_idx], buffer_views, bin_data)
        if not raw:
            img_mean_cache[img_idx] = default_col
            return default_col
        if raw.startswith(ktx2_writer.KTX2_MAGIC):
            decoded = _decode_ktx2_mean_linear_rgb(raw, astcenc_bin=astcenc_bin)
            col = decoded if decoded is not None else neutral_ktx2_fallback
            img_mean_cache[img_idx] = col
            return col
        try:
            pil = Image.open(io.BytesIO(raw)).convert("RGB")
            pil.thumbnail((64, 64))
            arr = np.asarray(pil, dtype=np.float32) / 255.0
            # Approximate sRGB -> linear
            lin = np.power(np.clip(arr, 0.0, 1.0), 2.2)
            col = lin.mean(axis=(0, 1)).astype(np.float32)
        except Exception:
            col = default_col
        img_mean_cache[img_idx] = col
        return col

    def material_linear_albedo(mat_idx: int | None) -> np.ndarray:
        if mat_idx is None or mat_idx < 0 or mat_idx >= len(materials):
            return np.array([0.45, 0.45, 0.45], dtype=np.float32)
        mat = materials[mat_idx]
        pbr = mat.get("pbrMetallicRoughness") or {}
        bcf = pbr.get("baseColorFactor", [1.0, 1.0, 1.0, 1.0])
        col = np.array(bcf[:3], dtype=np.float32)
        bct = pbr.get("baseColorTexture")
        if isinstance(bct, dict) and "index" in bct:
            t_idx = int(bct["index"])
            if 0 <= t_idx < len(textures):
                tex_obj = textures[t_idx]
                src = tex_obj.get("source")
                if src is None:
                    ext = tex_obj.get("extensions") or {}
                    src = (ext.get("KHR_texture_basisu") or {}).get("source")
                if src is not None:
                    col = col * mean_image_linear_rgb(int(src))
        return np.clip(col, 0.02, 1.0).astype(np.float32)

    visited = bake_ao_colab._collect_node_world_matrices(doc)
    node_lods = bake_ao_colab._collect_node_lod_groups(doc)
    occ_verts_list: list[np.ndarray] = []
    occ_tris_list: list[np.ndarray] = []
    tri_albedos_list: list[np.ndarray] = []
    start_points: list[np.ndarray] = []
    col_points: list[np.ndarray] = []
    vert_base = 0

    for node_idx, node_name, world in visited:
        node = nodes[node_idx]
        mesh_idx = node.get("mesh")
        if mesh_idx is None:
            continue
        uname = node_name.upper()
        mesh = meshes[int(mesh_idx)]

        if uname.startswith("START_") or uname.startswith("COL_"):
            for prim in mesh.get("primitives") or []:
                attrs = prim.get("attributes") or {}
                if "POSITION" not in attrs:
                    continue
                local_pos = bake_ao_colab._read_accessor(doc, bin_data, int(attrs["POSITION"])).astype(np.float32)
                if len(local_pos) == 0:
                    continue
                wpos = bake_ao_colab._transform_points(local_pos, world)
                if uname.startswith("START_"):
                    start_points.append(wpos)
                else:
                    col_points.append(wpos)

        if any(uname.startswith(p) for p in bake_ao_colab.NON_OCCLUDER_PREFIXES):
            continue
        if lod_group is not None and node_lods.get(node_idx, 0) != lod_group:
            continue

        for prim in mesh.get("primitives") or []:
            if int(prim.get("mode", 4)) != 4:
                continue
            attrs = prim.get("attributes") or {}
            if "POSITION" not in attrs:
                continue
            if bake_ao_colab._is_non_occluder_primitive(doc, prim, node_name):
                continue

            local_pos = bake_ao_colab._read_accessor(doc, bin_data, int(attrs["POSITION"])).astype(np.float32)
            tris = bake_ao_colab._read_primitive_indices(doc, bin_data, prim, len(local_pos))
            if len(tris) == 0:
                continue
            world_pos = bake_ao_colab._transform_points(local_pos, world)
            albedo = material_linear_albedo(prim.get("material"))
            occ_verts_list.append(world_pos)
            occ_tris_list.append(tris + vert_base)
            tri_albedos_list.append(np.broadcast_to(albedo[None, :], (len(tris), 3)).copy())
            vert_base += len(world_pos)

    if occ_verts_list:
        occ_verts = np.ascontiguousarray(np.concatenate(occ_verts_list, axis=0), dtype=np.float32)
        occ_tris = np.ascontiguousarray(np.concatenate(occ_tris_list, axis=0), dtype=np.int32)
        tri_albedos = np.ascontiguousarray(np.concatenate(tri_albedos_list, axis=0), dtype=np.float32)
        p0 = occ_verts[occ_tris[:, 0]]
        p1 = occ_verts[occ_tris[:, 1]]
        p2 = occ_verts[occ_tris[:, 2]]
        fn = np.cross(p1 - p0, p2 - p0)
        fn_len = np.linalg.norm(fn, axis=1, keepdims=True)
        tri_normals = np.where(fn_len > 1e-8, fn / np.maximum(fn_len, 1e-8), np.array([0.0, 1.0, 0.0], dtype=np.float32))
        tri_normals = np.ascontiguousarray(tri_normals, dtype=np.float32)
    else:
        occ_verts = np.zeros((0, 3), dtype=np.float32)
        occ_tris = np.zeros((0, 3), dtype=np.int32)
        tri_albedos = np.zeros((0, 3), dtype=np.float32)
        tri_normals = np.zeros((0, 3), dtype=np.float32)

    probe_origin: np.ndarray | None = None
    if start_points:
        pts = np.concatenate(start_points, axis=0)
        probe_origin = pts.mean(axis=0).astype(np.float32)
    elif col_points:
        pts = np.concatenate(col_points, axis=0)
        probe_origin = pts.mean(axis=0).astype(np.float32)
    elif len(occ_verts) > 0:
        vmin = occ_verts.min(axis=0)
        vmax = occ_verts.max(axis=0)
        probe_origin = np.array([(vmin[0] + vmax[0]) * 0.5, vmin[1], (vmin[2] + vmax[2]) * 0.5], dtype=np.float32)

    return occ_verts, occ_tris, tri_albedos, tri_normals, probe_origin


def bake_dual_radius_ao_bytes(
    glb_bytes: bytes,
    config: DualRadiusAoConfig | None = None,
) -> tuple[bytes, dict[str, Any]]:
    """Bake Dual-Radius Ray-Traced AO + Contact Shadows + Bent Sky-Vis (+ COL_* sky-vis)."""
    cfg = config or DualRadiusAoConfig()
    doc, bin_data = glb_to_astc.parse_glb(glb_bytes)

    meshes: list[dict[str, Any]] = doc.get("meshes") or []
    nodes: list[dict[str, Any]] = doc.get("nodes") or []
    stats: dict[str, Any] = {
        "backend_used": "numpy",
        "occluder_triangles": 0,
        "baked_visual_primitives": 0,
        "baked_visual_vertices": 0,
        "baked_col_primitives": 0,
        "baked_col_vertices": 0,
        "mean_ao": 1.0,
        "mean_contact_ao": 1.0,
        "mean_col_sky_vis": 1.0,
    }
    if not meshes or not nodes:
        return glb_bytes, stats

    visited = bake_ao_colab._collect_node_world_matrices(doc)
    node_lods = bake_ao_colab._collect_node_lod_groups(doc)

    # Build isolated occluder BVHs per LOD group (LOD0, LOD1, LOD2, ...) so overlapping car
    # LODs never self-occlude each other with black patches, and exclude MASK/BLEND/decals.
    occ_verts_by_lod: dict[int, list[np.ndarray]] = {}
    occ_tris_by_lod: dict[int, list[np.ndarray]] = {}
    vert_base_by_lod: dict[int, int] = {}

    for node_idx, node_name, world in visited:
        node = nodes[node_idx]
        mesh_idx = node.get("mesh")
        if mesh_idx is None:
            continue
        uname = node_name.upper()
        if any(uname.startswith(p) for p in bake_ao_colab.NON_OCCLUDER_PREFIXES):
            continue
        lod_group = node_lods.get(node_idx, 0)
        mesh = meshes[int(mesh_idx)]
        for prim in mesh.get("primitives") or []:
            if int(prim.get("mode", 4)) != 4:
                continue
            attrs = prim.get("attributes") or {}
            if "POSITION" not in attrs:
                continue
            if bake_ao_colab._is_non_occluder_primitive(doc, prim, node_name):
                continue
            local_pos = bake_ao_colab._read_accessor(doc, bin_data, int(attrs["POSITION"])).astype(np.float32)
            tris = bake_ao_colab._read_primitive_indices(doc, bin_data, prim, len(local_pos))
            if len(tris) == 0:
                continue
            world_pos = bake_ao_colab._transform_points(local_pos, world)
            vbase = vert_base_by_lod.get(lod_group, 0)
            occ_verts_by_lod.setdefault(lod_group, []).append(world_pos)
            occ_tris_by_lod.setdefault(lod_group, []).append(tris + vbase)
            vert_base_by_lod[lod_group] = vbase + len(world_pos)

    occ_by_lod: dict[int, tuple[np.ndarray, np.ndarray]] = {}
    for lod_group, vlist in occ_verts_by_lod.items():
        ov = np.ascontiguousarray(np.concatenate(vlist, axis=0), dtype=np.float32)
        ot = np.ascontiguousarray(np.concatenate(occ_tris_by_lod[lod_group], axis=0), dtype=np.int32)
        occ_by_lod[lod_group] = (ov, ot)

    stats["occluder_triangles"] = int(sum(len(ot) for _, ot in occ_by_lod.values()))

    wp, wp_device = bake_ao_colab._try_init_warp(cfg.backend, require_cuda=cfg.require_cuda)
    local_samples = bake_ao_colab._cosine_hemisphere_samples(cfg.num_samples)
    sky_samples = bake_ao_colab._upper_sky_hemisphere_samples(cfg.num_samples)

    wp_meshes_by_lod: dict[int, Any] = {}
    wp_dual_kernel = None
    wp_sky_kernel = None
    wp_local_samples = None
    wp_sky_samples = None
    numpy_tris_by_lod: dict[int, tuple[np.ndarray, np.ndarray, np.ndarray]] = {}
    empty_tri_tuple = (
        np.zeros((0, 3), dtype=np.float32),
        np.zeros((0, 3), dtype=np.float32),
        np.zeros((0, 3), dtype=np.float32),
    )

    if wp is not None and stats["occluder_triangles"] > 0:
        stats["backend_used"] = f"warp:{wp_device}"
        wp_dual_kernel, _ = _make_dual_radius_warp_kernels(wp)
        _, wp_sky_kernel = bake_ao_colab._make_warp_kernels(wp)
        for lod_group, (ov, ot) in occ_by_lod.items():
            if len(ot) > 0:
                wp_meshes_by_lod[lod_group] = wp.Mesh(
                    points=wp.array(ov, dtype=wp.vec3, device=wp_device),
                    indices=wp.array(ot.reshape(-1), dtype=wp.int32, device=wp_device),
                )
        wp_local_samples = wp.array(local_samples, dtype=wp.vec3, device=wp_device)
        wp_sky_samples = wp.array(sky_samples, dtype=wp.vec3, device=wp_device)
    else:
        stats["backend_used"] = "numpy"
        for lod_group, (ov, ot) in occ_by_lod.items():
            if len(ot) > 0:
                tv0 = ov[ot[:, 0]]
                te1 = ov[ot[:, 1]] - tv0
                te2 = ov[ot[:, 2]] - tv0
                numpy_tris_by_lod[lod_group] = (tv0, te1, te2)

    # Clone instanced meshes cleanly from snapshots before mutation.
    mesh_use_count: dict[int, int] = {}
    for node_idx, _, _ in visited:
        m_idx = nodes[node_idx].get("mesh")
        if m_idx is not None:
            mesh_use_count[int(m_idx)] = mesh_use_count.get(int(m_idx), 0) + 1

    orig_mesh_snapshots: dict[int, dict[str, Any]] = {}
    for m_idx, use_count in mesh_use_count.items():
        if use_count > 1:
            orig_mesh = meshes[m_idx]
            orig_mesh_snapshots[m_idx] = {
                **orig_mesh,
                "primitives": [
                    {**p, "attributes": dict(p.get("attributes") or {})}
                    for p in (orig_mesh.get("primitives") or [])
                ],
            }

    claimed_meshes: set[int] = set()
    bin_buf = bytearray(bin_data)
    ao_sum = 0.0
    contact_sum = 0.0
    ao_count = 0
    col_vis_sum = 0.0
    col_vis_count = 0

    col_cfg_compat = bake_ao_colab.BakeConfig(
        num_samples=cfg.num_samples,
        max_distance=cfg.max_distance,
        col_height_offset=cfg.col_height_offset,
        col_sky_min=cfg.col_sky_min,
        sky_vis_col=cfg.sky_vis_col,
        backend="numpy",
    )

    for node_idx, node_name, world in visited:
        node = nodes[node_idx]
        mesh_idx = node.get("mesh")
        if mesh_idx is None:
            continue
        mesh_idx = int(mesh_idx)
        uname = node_name.upper()
        is_col = uname.startswith("COL_")
        if is_col and not cfg.sky_vis_col:
            claimed_meshes.add(mesh_idx)
            continue
        if not is_col and any(uname.startswith(p) for p in bake_ao_colab.NON_VISUAL_PREFIXES):
            claimed_meshes.add(mesh_idx)
            continue

        if mesh_idx in claimed_meshes:
            src_mesh = orig_mesh_snapshots.get(mesh_idx, meshes[mesh_idx])
            cloned_mesh = {
                **src_mesh,
                "primitives": [
                    {**p, "attributes": dict(p.get("attributes") or {})}
                    for p in (src_mesh.get("primitives") or [])
                ],
            }
            mesh_idx = len(meshes)
            meshes.append(cloned_mesh)
            node["mesh"] = mesh_idx
        claimed_meshes.add(mesh_idx)

        mesh = meshes[mesh_idx]
        for prim in mesh.get("primitives") or []:
            if int(prim.get("mode", 4)) != 4:
                continue
            attrs = prim.get("attributes") or {}
            if "POSITION" not in attrs:
                continue

            local_pos = bake_ao_colab._read_accessor(doc, bin_data, int(attrs["POSITION"])).astype(np.float32)
            if len(local_pos) == 0:
                continue
            world_pos = bake_ao_colab._transform_points(local_pos, world)

            if is_col:
                col_wp_mesh = wp_meshes_by_lod.get(0)
                col_v0, col_e1, col_e2 = numpy_tris_by_lod.get(0, empty_tri_tuple)
                if wp is not None and col_wp_mesh is not None and wp_sky_kernel is not None:
                    wp_pos = wp.array(world_pos, dtype=wp.vec3, device=wp_device)
                    wp_out = wp.zeros(len(world_pos), dtype=float, device=wp_device)
                    wp.launch(
                        wp_sky_kernel,
                        dim=len(world_pos),
                        inputs=[
                            col_wp_mesh.id,
                            wp_pos,
                            wp_sky_samples,
                            len(sky_samples),
                            float(cfg.col_height_offset),
                            float(cfg.max_distance),
                            float(cfg.col_sky_min),
                            wp_out,
                        ],
                        device=wp_device,
                    )
                    wp.synchronize()
                    sky_vis = wp_out.numpy().astype(np.float32)
                else:
                    sky_vis = bake_ao_colab._bake_sky_vis_numpy(
                        world_pos, col_v0, col_e1, col_e2, sky_samples, col_cfg_compat
                    )
                rgb = np.stack([sky_vis, sky_vis, sky_vis], axis=1)
                attrs["COLOR_0"] = bake_ao_colab._append_vec3_color_accessor(doc, bin_buf, rgb)
                stats["baked_col_primitives"] += 1
                stats["baked_col_vertices"] += len(world_pos)
                col_vis_sum += float(np.sum(sky_vis))
                col_vis_count += len(sky_vis)
            else:
                if "NORMAL" in attrs:
                    local_nrm = bake_ao_colab._read_accessor(doc, bin_data, int(attrs["NORMAL"])).astype(np.float32)
                    world_nrm = bake_ao_colab._transform_normals(local_nrm, world)
                else:
                    tris = bake_ao_colab._read_primitive_indices(doc, bin_data, prim, len(local_pos))
                    world_nrm = bake_ao_colab._compute_smooth_normals(world_pos, tris)

                lod_group = node_lods.get(node_idx, 0)
                eff_ao_min = (
                    cfg.interior_ao_min
                    if bake_ao_colab._is_interior_target(node_name, doc, prim)
                    else cfg.ao_min
                )
                lod_wp_mesh = wp_meshes_by_lod.get(lod_group)
                lod_v0, lod_e1, lod_e2 = numpy_tris_by_lod.get(lod_group, empty_tri_tuple)

                if wp is not None and lod_wp_mesh is not None and wp_dual_kernel is not None:
                    wp_pos = wp.array(world_pos, dtype=wp.vec3, device=wp_device)
                    wp_nrm = wp.array(world_nrm, dtype=wp.vec3, device=wp_device)
                    wp_rgb = wp.zeros(len(world_pos), dtype=wp.vec3, device=wp_device)
                    wp_contact = wp.zeros(len(world_pos), dtype=float, device=wp_device)
                    wp.launch(
                        wp_dual_kernel,
                        dim=len(world_pos),
                        inputs=[
                            lod_wp_mesh.id,
                            wp_pos,
                            wp_nrm,
                            wp_local_samples,
                            len(local_samples),
                            float(cfg.ray_bias),
                            float(cfg.max_distance),
                            float(cfg.contact_distance),
                            float(cfg.contact_weight),
                            float(cfg.ground_bounce),
                            float(eff_ao_min),
                            float(cfg.ao_power),
                            1 if cfg.srgb_encode else 0,
                            float(cfg.bent_sky_tint),
                            wp_rgb,
                            wp_contact,
                        ],
                        device=wp_device,
                    )
                    wp.synchronize()
                    ao_rgb = wp_rgb.numpy().astype(np.float32)
                    contact_vis = wp_contact.numpy().astype(np.float32)
                else:
                    ao_rgb, contact_vis = _bake_dual_radius_ao_numpy(
                        world_pos,
                        world_nrm,
                        lod_v0,
                        lod_e1,
                        lod_e2,
                        local_samples,
                        cfg,
                        ao_min_override=eff_ao_min,
                    )

                existing_alpha: np.ndarray | None = None
                if "COLOR_0" in attrs:
                    existing = bake_ao_colab._read_accessor(doc, bin_buf, int(attrs["COLOR_0"])).astype(np.float32)
                    if existing.ndim == 2 and existing.shape[1] >= 3 and len(existing) == len(ao_rgb):
                        base_rgb = existing[:, :3]
                        if existing.shape[1] == 4:
                            existing_alpha = existing[:, 3:4]
                    else:
                        base_rgb = np.ones((len(ao_rgb), 3), dtype=np.float32)
                else:
                    base_rgb = np.ones((len(ao_rgb), 3), dtype=np.float32)

                final_rgb = np.clip(base_rgb * ao_rgb, 0.0, 1.0)
                if existing_alpha is not None:
                    rgba = np.concatenate([final_rgb, existing_alpha], axis=1)
                    attrs["COLOR_0"] = bake_ao_colab._append_color_accessor(doc, bin_buf, rgba)
                else:
                    attrs["COLOR_0"] = bake_ao_colab._append_vec3_color_accessor(doc, bin_buf, final_rgb)

                stats["baked_visual_primitives"] += 1
                stats["baked_visual_vertices"] += len(world_pos)
                ao_sum += float(np.sum(ao_rgb[:, 1]))
                contact_sum += float(np.sum(contact_vis))
                ao_count += len(ao_rgb)

    if ao_count > 0:
        stats["mean_ao"] = ao_sum / float(ao_count)
        stats["mean_contact_ao"] = contact_sum / float(ao_count)
    if col_vis_count > 0:
        stats["mean_col_sky_vis"] = col_vis_sum / float(col_vis_count)

    buffers = doc.setdefault("buffers", [{}])
    buffers[0] = {"byteLength": len(bin_buf)}
    out_bytes = glb_to_astc.build_glb(doc, bytes(bin_buf))
    return out_bytes, stats


# ---------------------------------------------------------------------------
# Stage 2: Real Geometry-Rendered Per-Track IBL Cubemap Probe (KTX2 ASTC 4x4)
# ---------------------------------------------------------------------------

def _sample_cubemap_numpy(faces: np.ndarray, dirs: np.ndarray) -> np.ndarray:
    """Nearest/bilinear-like lookup into a (6, S, S, 3) cubemap for directions (..., 3)."""
    size = faces.shape[1]
    orig_shape = dirs.shape[:-1]
    d = dirs.reshape((-1, 3))
    ax = np.abs(d[:, 0])
    ay = np.abs(d[:, 1])
    az = np.abs(d[:, 2])

    x_dom = (ax >= ay) & (ax >= az)
    y_dom = (~x_dom) & (ay >= az)
    z_dom = (~x_dom) & (~y_dom)

    face_idx = np.zeros(len(d), dtype=np.int32)
    u = np.zeros(len(d), dtype=np.float32)
    v = np.zeros(len(d), dtype=np.float32)

    # +X (0) and -X (1)
    pos_x = x_dom & (d[:, 0] >= 0.0)
    neg_x = x_dom & (d[:, 0] < 0.0)
    inv_ax = 1.0 / np.maximum(ax, 1e-8)
    face_idx[pos_x] = 0
    u[pos_x] = -d[pos_x, 2] * inv_ax[pos_x]
    v[pos_x] = -d[pos_x, 1] * inv_ax[pos_x]
    face_idx[neg_x] = 1
    u[neg_x] = d[neg_x, 2] * inv_ax[neg_x]
    v[neg_x] = -d[neg_x, 1] * inv_ax[neg_x]

    # +Y (2) and -Y (3)
    pos_y = y_dom & (d[:, 1] >= 0.0)
    neg_y = y_dom & (d[:, 1] < 0.0)
    inv_ay = 1.0 / np.maximum(ay, 1e-8)
    face_idx[pos_y] = 2
    u[pos_y] = d[pos_y, 0] * inv_ay[pos_y]
    v[pos_y] = d[pos_y, 2] * inv_ay[pos_y]
    face_idx[neg_y] = 3
    u[neg_y] = d[neg_y, 0] * inv_ay[neg_y]
    v[neg_y] = -d[neg_y, 2] * inv_ay[neg_y]

    # +Z (4) and -Z (5)
    pos_z = z_dom & (d[:, 2] >= 0.0)
    neg_z = z_dom & (d[:, 2] < 0.0)
    inv_az = 1.0 / np.maximum(az, 1e-8)
    face_idx[pos_z] = 4
    u[pos_z] = d[pos_z, 0] * inv_az[pos_z]
    v[pos_z] = -d[pos_z, 1] * inv_az[pos_z]
    face_idx[neg_z] = 5
    u[neg_z] = -d[neg_z, 0] * inv_az[neg_z]
    v[neg_z] = -d[neg_z, 1] * inv_az[neg_z]

    px = np.clip(((u * 0.5 + 0.5) * size - 0.5), 0.0, size - 1.0)
    py = np.clip(((v * 0.5 + 0.5) * size - 0.5), 0.0, size - 1.0)
    x0 = np.floor(px).astype(np.int32)
    y0 = np.floor(py).astype(np.int32)
    x1 = np.minimum(x0 + 1, size - 1)
    y1 = np.minimum(y0 + 1, size - 1)
    fx = (px - x0)[:, None]
    fy = (py - y0)[:, None]

    c00 = faces[face_idx, y0, x0]
    c10 = faces[face_idx, y0, x1]
    c01 = faces[face_idx, y1, x0]
    c11 = faces[face_idx, y1, x1]
    c0 = c00 * (1.0 - fx) + c10 * fx
    c1 = c01 * (1.0 - fx) + c11 * fx
    out = c0 * (1.0 - fy) + c1 * fy
    return out.reshape(orig_shape + (3,)).astype(np.float32)


def _prefilter_cubemap_face_ggx_numpy(
    base_faces: np.ndarray,
    face_idx: int,
    width: int,
    height: int,
    roughness: float,
    num_samples: int,
) -> np.ndarray:
    """GGX importance-sampled pre-filtering of one cubemap face from captured HDR `base_faces`."""
    normals = bake_ibl_probes.cubemap_face_directions(face_idx, width, height)
    if roughness <= 1e-4 or num_samples <= 1:
        return _sample_cubemap_numpy(base_faces, normals)

    flat_n = normals.reshape((-1, 3))
    tangent, bitangent = bake_ao_colab._build_orthonormal_basis(flat_n)
    xi1, xi2 = bake_ibl_probes._hammersley_2d(num_samples)

    alpha = max(roughness * roughness, 1e-4)
    a2 = alpha * alpha
    phi = 2.0 * math.pi * xi1
    cos_theta = np.sqrt(np.clip((1.0 - xi2) / (1.0 + (a2 - 1.0) * xi2), 0.0, 1.0))
    sin_theta = np.sqrt(np.maximum(0.0, 1.0 - cos_theta * cos_theta))
    hx = (np.cos(phi) * sin_theta).astype(np.float32)
    hy = (np.sin(phi) * sin_theta).astype(np.float32)
    hz = cos_theta.astype(np.float32)

    accum = np.zeros((len(flat_n), 3), dtype=np.float32)
    weight_sum = np.zeros((len(flat_n), 1), dtype=np.float32)

    for s in range(num_samples):
        h = tangent * hx[s] + bitangent * hy[s] + flat_n * hz[s]
        h /= np.maximum(np.linalg.norm(h, axis=1, keepdims=True), 1e-8)
        ndoth = np.sum(flat_n * h, axis=1, keepdims=True)
        l_dir = 2.0 * ndoth * h - flat_n
        ndotl = np.clip(np.sum(flat_n * l_dir, axis=1, keepdims=True), 0.0, 1.0)
        valid = (ndotl[:, 0] > 0.0)
        if np.any(valid):
            rad = _sample_cubemap_numpy(base_faces, l_dir[valid])
            w = ndotl[valid]
            accum[valid] += rad * w
            weight_sum[valid] += w

    out = accum / np.maximum(weight_sum, 1e-6)
    return out.reshape((height, width, 3)).astype(np.float32)


def _prefilter_cubemap_face_ggx_torch(
    torch_mod: Any,
    device: str,
    base_faces_t: Any,
    face_idx: int,
    width: int,
    height: int,
    roughness: float,
    num_samples: int,
) -> np.ndarray:
    """PyTorch CUDA-accelerated GGX importance sampling over a captured (6, S, S, 3) cubemap."""
    normals_np = bake_ibl_probes.cubemap_face_directions(face_idx, width, height)
    if roughness <= 1e-4 or num_samples <= 1:
        return _sample_cubemap_numpy(base_faces_t.detach().cpu().numpy(), normals_np)

    size = int(base_faces_t.shape[1])
    flat_n = torch_mod.from_numpy(normals_np.reshape((-1, 3))).to(device)
    up = torch_mod.where(
        torch_mod.abs(flat_n[:, 1:2]) < 0.99,
        torch_mod.tensor([0.0, 1.0, 0.0], device=device, dtype=torch_mod.float32),
        torch_mod.tensor([1.0, 0.0, 0.0], device=device, dtype=torch_mod.float32),
    )
    tangent = torch_mod.linalg.cross(up, flat_n)
    tangent = tangent / torch_mod.clamp(torch_mod.linalg.norm(tangent, dim=1, keepdim=True), min=1e-8)
    bitangent = torch_mod.linalg.cross(flat_n, tangent)

    xi1_np, xi2_np = bake_ibl_probes._hammersley_2d(num_samples)
    xi1 = torch_mod.from_numpy(xi1_np).to(device)
    xi2 = torch_mod.from_numpy(xi2_np).to(device)

    alpha = max(roughness * roughness, 1e-4)
    a2 = alpha * alpha
    phi = 2.0 * math.pi * xi1
    cos_theta = torch_mod.sqrt(torch_mod.clamp((1.0 - xi2) / (1.0 + (a2 - 1.0) * xi2), 0.0, 1.0))
    sin_theta = torch_mod.sqrt(torch_mod.clamp(1.0 - cos_theta * cos_theta, min=0.0))
    hx = torch_mod.cos(phi) * sin_theta
    hy = torch_mod.sin(phi) * sin_theta
    hz = cos_theta

    accum = torch_mod.zeros((flat_n.shape[0], 3), device=device, dtype=torch_mod.float32)
    weight_sum = torch_mod.zeros((flat_n.shape[0], 1), device=device, dtype=torch_mod.float32)

    for s in range(num_samples):
        h = tangent * hx[s] + bitangent * hy[s] + flat_n * hz[s]
        h = h / torch_mod.clamp(torch_mod.linalg.norm(h, dim=1, keepdim=True), min=1e-8)
        ndoth = torch_mod.sum(flat_n * h, dim=1, keepdim=True)
        d = 2.0 * ndoth * h - flat_n
        ndotl = torch_mod.clamp(torch_mod.sum(flat_n * d, dim=1, keepdim=True), min=0.0)

        ax = torch_mod.abs(d[:, 0])
        ay = torch_mod.abs(d[:, 1])
        az = torch_mod.abs(d[:, 2])
        x_dom = (ax >= ay) & (ax >= az)
        y_dom = (~x_dom) & (ay >= az)

        f_idx = torch_mod.where(
            x_dom,
            torch_mod.where(d[:, 0] >= 0.0, 0, 1),
            torch_mod.where(
                y_dom,
                torch_mod.where(d[:, 1] >= 0.0, 2, 3),
                torch_mod.where(d[:, 2] >= 0.0, 4, 5),
            ),
        )
        u = torch_mod.where(
            x_dom,
            torch_mod.where(d[:, 0] >= 0.0, -d[:, 2], d[:, 2]) / torch_mod.clamp(ax, min=1e-8),
            torch_mod.where(
                y_dom,
                d[:, 0] / torch_mod.clamp(ay, min=1e-8),
                torch_mod.where(d[:, 2] >= 0.0, d[:, 0], -d[:, 0]) / torch_mod.clamp(az, min=1e-8),
            ),
        )
        v = torch_mod.where(
            x_dom,
            -d[:, 1] / torch_mod.clamp(ax, min=1e-8),
            torch_mod.where(
                y_dom,
                torch_mod.where(d[:, 1] >= 0.0, d[:, 2], -d[:, 2]) / torch_mod.clamp(ay, min=1e-8),
                -d[:, 1] / torch_mod.clamp(az, min=1e-8),
            ),
        )
        ix = torch_mod.clamp(((u * 0.5 + 0.5) * size).long(), 0, size - 1)
        iy = torch_mod.clamp(((v * 0.5 + 0.5) * size).long(), 0, size - 1)
        rad = base_faces_t[f_idx, iy, ix]
        accum = accum + rad * ndotl
        weight_sum = weight_sum + ndotl

    out = accum / torch_mod.clamp(weight_sum, min=1e-6)
    return out.reshape((height, width, 3)).detach().cpu().numpy().astype(np.float32)


def bake_track_ibl_probe_bytes(
    glb_bytes: bytes,
    config: TrackIblConfig | None = None,
) -> tuple[bytes, dict[str, Any]]:
    """Raytrace a real 6-face HDR cubemap from track GLB geometry and pack as KTX2 ASTC 4x4."""
    cfg = config or TrackIblConfig()
    preset = bake_ibl_probes.PROBE_PRESETS.get(cfg.sky_preset, bake_ibl_probes.PROBE_PRESETS["noon"])
    doc, bin_data = glb_to_astc.parse_glb(glb_bytes)
    occ_verts, occ_tris, tri_albedos, tri_normals, auto_origin = _extract_scene_geometry(
        doc, bin_data, astcenc_bin=cfg.astcenc_bin
    )

    if cfg.probe_origin is not None:
        origin = np.array(cfg.probe_origin, dtype=np.float32)
    elif auto_origin is not None:
        origin = auto_origin.copy()
        origin[1] += float(cfg.probe_height_offset)
    else:
        origin = np.array([0.0, float(cfg.probe_height_offset), 0.0], dtype=np.float32)

    size = int(cfg.size)
    sun_dir = bake_ibl_probes._normalize_vec3(preset.sun_dir)
    sun_col = np.array(preset.sun_color, dtype=np.float32)
    sky_amb = (np.array(preset.mid_sky_color, dtype=np.float32) + np.array(preset.horizon_color, dtype=np.float32)) * 0.5
    gnd_amb = np.array(preset.ground_horizon_color, dtype=np.float32)

    wp, wp_device = bake_ao_colab._try_init_warp(cfg.backend, require_cuda=cfg.require_cuda)
    backend_used = "numpy"
    base_faces = np.zeros((bake_ibl_probes.CUBEMAP_FACE_COUNT, size, size, 3), dtype=np.float32)

    if wp is not None and len(occ_tris) > 0:
        backend_used = f"warp:{wp_device}"
        _, wp_ibl_kernel = _make_dual_radius_warp_kernels(wp)
        wp_mesh = wp.Mesh(
            points=wp.array(occ_verts, dtype=wp.vec3, device=wp_device),
            indices=wp.array(occ_tris.reshape(-1), dtype=wp.int32, device=wp_device),
        )
        wp_albedo = wp.array(tri_albedos, dtype=wp.vec3, device=wp_device)
        wp_tnorm = wp.array(tri_normals, dtype=wp.vec3, device=wp_device)
        wp_orig = wp.vec3(float(origin[0]), float(origin[1]), float(origin[2]))
        wp_sdir = wp.vec3(float(sun_dir[0]), float(sun_dir[1]), float(sun_dir[2]))
        wp_scol = wp.vec3(float(sun_col[0]), float(sun_col[1]), float(sun_col[2]))
        wp_samb = wp.vec3(float(sky_amb[0]), float(sky_amb[1]), float(sky_amb[2]))
        wp_gamb = wp.vec3(float(gnd_amb[0]), float(gnd_amb[1]), float(gnd_amb[2]))

        for face_idx in range(bake_ibl_probes.CUBEMAP_FACE_COUNT):
            dirs = bake_ibl_probes.cubemap_face_directions(face_idx, size, size)
            sky_rad = bake_ibl_probes.eval_procedural_sky_numpy(dirs, preset)
            flat_dirs = np.ascontiguousarray(dirs.reshape((-1, 3)), dtype=np.float32)
            wp_dirs = wp.array(flat_dirs, dtype=wp.vec3, device=wp_device)
            wp_rgb = wp.zeros(len(flat_dirs), dtype=wp.vec3, device=wp_device)
            wp_mask = wp.zeros(len(flat_dirs), dtype=int, device=wp_device)
            wp.launch(
                wp_ibl_kernel,
                dim=len(flat_dirs),
                inputs=[
                    wp_mesh.id,
                    wp_albedo,
                    wp_tnorm,
                    wp_orig,
                    wp_dirs,
                    float(cfg.max_ray_distance),
                    wp_sdir,
                    wp_scol,
                    wp_samb,
                    wp_gamb,
                    wp_rgb,
                    wp_mask,
                ],
                device=wp_device,
            )
            wp.synchronize()
            hit_rgb = wp_rgb.numpy().reshape((size, size, 3))
            hit_mask = wp_mask.numpy().reshape((size, size, 1)) > 0
            base_faces[face_idx] = np.where(hit_mask, hit_rgb, sky_rad)
    else:
        tri_v0 = occ_verts[occ_tris[:, 0]] if len(occ_tris) > 0 else np.zeros((0, 3), dtype=np.float32)
        tri_e1 = (occ_verts[occ_tris[:, 1]] - tri_v0) if len(occ_tris) > 0 else np.zeros((0, 3), dtype=np.float32)
        tri_e2 = (occ_verts[occ_tris[:, 2]] - tri_v0) if len(occ_tris) > 0 else np.zeros((0, 3), dtype=np.float32)

        for face_idx in range(bake_ibl_probes.CUBEMAP_FACE_COUNT):
            dirs = bake_ibl_probes.cubemap_face_directions(face_idx, size, size)
            sky_rad = bake_ibl_probes.eval_procedural_sky_numpy(dirs, preset)
            if len(occ_tris) == 0:
                base_faces[face_idx] = sky_rad
                continue

            flat_dirs = dirs.reshape((-1, 3))
            origins = np.broadcast_to(origin[None, :], flat_dirs.shape).copy()
            hit_t, hit_tri = _raycast_closest_numpy(
                origins, flat_dirs, tri_v0, tri_e1, tri_e2, cfg.max_ray_distance
            )
            hit_mask = hit_tri >= 0
            face_rgb = sky_rad.reshape((-1, 3)).copy()
            if np.any(hit_mask):
                h_idx = hit_tri[hit_mask]
                h_dirs = flat_dirs[hit_mask]
                h_t = hit_t[hit_mask]
                n = tri_normals[h_idx].copy()
                flip = np.sum(n * h_dirs, axis=1) > 0.0
                n[flip] = -n[flip]

                hit_pos = origin[None, :] + h_dirs * h_t[:, None] + n * 0.05
                ndotl = np.maximum(np.sum(n * sun_dir[None, :], axis=1), 0.0)
                shadow = np.ones(len(h_idx), dtype=np.float32)
                lit = ndotl > 0.001
                if np.any(lit):
                    s_orig = hit_pos[lit]
                    s_dirs = np.broadcast_to(sun_dir[None, :], s_orig.shape).copy()
                    s_hits = bake_ao_colab._raycast_numpy(
                        s_orig, s_dirs, tri_v0, tri_e1, tri_e2, cfg.max_ray_distance
                    )
                    shadow[lit] = np.where(s_hits, 0.0, 1.0)

                hemi_t = np.clip(n[:, 1:2] * 0.5 + 0.5, 0.0, 1.0)
                ambient = gnd_amb[None, :] * (1.0 - hemi_t) + sky_amb[None, :] * hemi_t
                direct = sun_col[None, :] * (ndotl * shadow * 0.55)[:, None]
                face_rgb[hit_mask] = tri_albedos[h_idx] * (ambient + direct)

            base_faces[face_idx] = face_rgb.reshape((size, size, 3))

    # GGX pre-filter across all mip levels (PyTorch CUDA if available, else NumPy).
    torch_mod, torch_device = bake_ibl_probes._try_init_torch(cfg.ggx_backend)
    base_faces_t = (
        torch_mod.from_numpy(base_faces).to(torch_device) if torch_mod is not None else None
    )

    levels_faces: list[list[bytes]] = []
    for mip in range(cfg.mip_count):
        mw, mh = ktx2_writer.mip_dimensions(size, size, mip)
        roughness = float(mip) / float(max(1, cfg.mip_count - 1))
        mip_samples = 1 if mip == 0 else cfg.ggx_samples
        encoded_faces: list[bytes] = []

        for face_idx in range(bake_ibl_probes.CUBEMAP_FACE_COUNT):
            if torch_mod is not None and base_faces_t is not None:
                rad = _prefilter_cubemap_face_ggx_torch(
                    torch_mod, torch_device, base_faces_t, face_idx, mw, mh, roughness, mip_samples
                )
            else:
                rad = _prefilter_cubemap_face_ggx_numpy(
                    base_faces, face_idx, mw, mh, roughness, mip_samples
                )

            rgba_u8 = bake_ibl_probes._tonemap_clean_ldr_numpy(rad, encode_srgb=True)
            img = Image.fromarray(rgba_u8, mode="RGBA")
            astc_bytes = ktx2_writer.encode_image_level_astc(
                img,
                block_size="4x4",
                srgb=cfg.srgb,
                quality=cfg.quality,
                astcenc_bin=cfg.astcenc_bin,
                allow_fallback=cfg.allow_fallback,
            )
            encoded_faces.append(astc_bytes)
        levels_faces.append(encoded_faces)

    ktx2_bytes = bake_ibl_probes.write_ktx2_cubemap(
        levels_faces, size=size, block_size="4x4", srgb=cfg.srgb
    )
    # Strict contract verification against gt3r ktx2.cpp rules.
    header_info = bake_ibl_probes.parse_ktx2_cubemap_header(ktx2_bytes)

    return ktx2_bytes, {
        "backend_used": backend_used,
        "probe_origin": [round(float(v), 3) for v in origin],
        "sky_preset": preset.name,
        "size": size,
        "mip_count": header_info["levelCount"],
        "bytes": len(ktx2_bytes),
    }


# ---------------------------------------------------------------------------
# Stage 3: Offline Toksvig / Roughness-Specular-AA on Safe Tileable Textures
# ---------------------------------------------------------------------------

def _collect_image_material_usage(doc: dict[str, Any]) -> dict[int, list[tuple[int, str]]]:
    """Map image_idx -> list of (material_idx, slot_name) across all materials."""
    textures: list[dict[str, Any]] = doc.get("textures") or []
    materials: list[dict[str, Any]] = doc.get("materials") or []
    usage: dict[int, list[tuple[int, str]]] = {}

    def tex_to_img(tex_info: Any) -> int | None:
        if not isinstance(tex_info, dict) or "index" not in tex_info:
            return None
        t_idx = int(tex_info["index"])
        if t_idx < 0 or t_idx >= len(textures):
            return None
        src = textures[t_idx].get("source")
        if src is None:
            ext = textures[t_idx].get("extensions") or {}
            src = (ext.get("KHR_texture_basisu") or {}).get("source")
        return int(src) if src is not None else None

    for mat_idx, mat in enumerate(materials):
        pbr = mat.get("pbrMetallicRoughness") or {}
        for slot, ref in (
            ("baseColorTexture", pbr.get("baseColorTexture")),
            ("metallicRoughnessTexture", pbr.get("metallicRoughnessTexture")),
            ("normalTexture", mat.get("normalTexture")),
            ("occlusionTexture", mat.get("occlusionTexture")),
            ("emissiveTexture", mat.get("emissiveTexture")),
        ):
            img_idx = tex_to_img(ref)
            if img_idx is not None:
                usage.setdefault(img_idx, []).append((mat_idx, slot))
    return usage


def classify_image_toksvig_safety(
    doc: dict[str, Any],
    bin_data: bytes,
    img_idx: int,
    usage: dict[int, list[tuple[int, str]]],
) -> tuple[bool, str]:
    """Strictly decide if an embedded image is a safe opaque tileable surface for Toksvig AA.

    Returns (is_safe, reason).
    """
    images: list[dict[str, Any]] = doc.get("images") or []
    materials: list[dict[str, Any]] = doc.get("materials") or []
    buffer_views: list[dict[str, Any]] = doc.get("bufferViews") or []

    im = images[img_idx]
    raw = glb_to_astc._extract_image_bytes(im, buffer_views, bin_data)
    if raw is None:
        return False, "external_or_missing_image"
    if raw.startswith(ktx2_writer.KTX2_MAGIC):
        return False, "already_ktx2"

    im_name = str(im.get("name", "")).lower()
    mat_refs = usage.get(img_idx) or []
    mat_names = [str(materials[m_idx].get("name", "")).lower() for m_idx, _ in mat_refs]
    combined_names = " ".join([im_name, *mat_names])

    # 1. Reject any image referenced by a MASK or BLEND material (trees, fences, glass).
    for m_idx, _ in mat_refs:
        alpha_mode = str(materials[m_idx].get("alphaMode", "OPAQUE")).upper()
        if alpha_mode != "OPAQUE":
            return False, f"unsafe_alpha_mode:{alpha_mode}"

    # 2. Reject sponsor boards, signage, liveries, atlases, UI, foliage, etc.
    for token in UNSAFE_TEXTURE_TOKENS:
        if token in combined_names:
            return False, f"unsafe_token:{token}"

    # 3. Require explicit safe tileable surface keyword on material or image name.
    if not any(token in combined_names for token in SAFE_TILEABLE_TOKENS):
        return False, "not_in_safe_tileable_allowlist"

    # 4. Inspect decoded pixels: reject if image actually carries transparency/alpha cutouts.
    try:
        pil_img = Image.open(io.BytesIO(raw)).convert("RGBA")
        alpha = np.asarray(pil_img, dtype=np.uint8)[:, :, 3]
        if int(alpha.min()) < 250:
            return False, "has_alpha_cutout"
    except Exception:
        return False, "decode_error"

    return True, "safe_tileable_opaque"


def _compute_toksvig_variance_map(rgb_f32: np.ndarray) -> np.ndarray:
    """Estimate local micro-surface slope variance (Toksvig proxy) from RGB in [0, 1].

    Combines 1-texel forward differences (sensitive to Nyquist 1px specular shimmer)
    with 3x3 Sobel gradients, using wrap-around padding to preserve seamless tiling.
    """
    luma = 0.2126 * rgb_f32[:, :, 0] + 0.7152 * rgb_f32[:, :, 1] + 0.0722 * rgb_f32[:, :, 2]
    padded = np.pad(luma, 1, mode="wrap")
    center = padded[1:-1, 1:-1]
    dx_fwd = padded[1:-1, 2:] - center
    dy_fwd = padded[2:, 1:-1] - center
    gx = (
        -padded[:-2, :-2] + padded[:-2, 2:]
        - 2.0 * padded[1:-1, :-2] + 2.0 * padded[1:-1, 2:]
        - padded[2:, :-2] + padded[2:, 2:]
    ) * 0.25
    gy = (
        -padded[:-2, :-2] - 2.0 * padded[:-2, 1:-1] - padded[:-2, 2:]
        + padded[2:, :-2] + 2.0 * padded[2:, 1:-1] + padded[2:, 2:]
    ) * 0.25
    grad_sq = np.maximum(gx * gx + gy * gy, dx_fwd * dx_fwd + dy_fwd * dy_fwd)
    # Toksvig variance sigma^2 = sqrt(1 + grad_sq) - 1
    sigma2 = np.sqrt(1.0 + grad_sq) - 1.0
    return np.clip(sigma2, 0.0, 1.0).astype(np.float32)


def _apply_toksvig_to_albedo_image(pil_img: Image.Image, strength: float) -> tuple[Image.Image, float]:
    """Apply subtle frequency-aware specular-AA pre-filtering on a safe opaque tileable albedo."""
    rgba = np.asarray(pil_img.convert("RGBA"), dtype=np.float32) / 255.0
    rgb = rgba[:, :, :3]
    sigma2 = _compute_toksvig_variance_map(rgb)
    mean_sigma2 = float(sigma2.mean())

    # 3x3 wrap-around box mean (preserves tiling seams cleanly).
    p = np.pad(rgb, ((1, 1), (1, 1), (0, 0)), mode="wrap")
    local_mean = (
        p[:-2, :-2] + p[:-2, 1:-1] + p[:-2, 2:]
        + p[1:-1, :-2] + p[1:-1, 1:-1] + p[1:-1, 2:]
        + p[2:, :-2] + p[2:, 1:-1] + p[2:, 2:]
    ) / 9.0

    # Blend only where high-frequency variance is strong (shimmer-prone micro-contrast).
    blend = np.clip(sigma2 * float(strength) * 2.5, 0.0, 0.35)[:, :, None]
    filtered = rgb * (1.0 - blend) + local_mean * blend
    out_rgba = np.concatenate([np.clip(filtered, 0.0, 1.0), rgba[:, :, 3:4]], axis=-1)
    out_u8 = np.clip(np.rint(out_rgba * 255.0), 0, 255).astype(np.uint8)
    return Image.fromarray(out_u8, mode="RGBA"), mean_sigma2


def _apply_toksvig_to_roughness_image(pil_img: Image.Image, strength: float) -> Image.Image:
    """Bake Toksvig roughness-AA increase into the green (roughness) channel of an ORM texture."""
    rgba = np.asarray(pil_img.convert("RGBA"), dtype=np.float32) / 255.0
    rough = rgba[:, :, 1]
    p = np.pad(rough, 1, mode="wrap")
    gx = (p[1:-1, 2:] - p[1:-1, :-2]) * 0.5
    gy = (p[2:, 1:-1] - p[:-2, 1:-1]) * 0.5
    sigma2 = np.clip(gx * gx + gy * gy, 0.0, 0.5)
    rough_aa = np.sqrt(np.clip(rough * rough + float(strength) * sigma2, 0.0, 0.96 * 0.96))
    rgba[:, :, 1] = np.maximum(rough, rough_aa)
    out_u8 = np.clip(np.rint(rgba * 255.0), 0, 255).astype(np.uint8)
    return Image.fromarray(out_u8, mode="RGBA")


def apply_toksvig_safe_tileables_bytes(
    glb_bytes: bytes,
    config: ToksvigConfig | None = None,
) -> tuple[bytes, dict[str, int]]:
    """Apply offline Toksvig / Roughness-Specular-AA strictly to safe tileable opaque textures."""
    cfg = config or ToksvigConfig()
    stats = {"filtered_images": 0, "skipped_images": 0, "updated_materials": 0}
    if not cfg.enabled:
        return glb_bytes, stats

    doc, bin_data = glb_to_astc.parse_glb(glb_bytes)
    images: list[dict[str, Any]] = doc.get("images") or []
    materials: list[dict[str, Any]] = doc.get("materials") or []
    buffer_views: list[dict[str, Any]] = doc.get("bufferViews") or []
    if not images:
        return glb_bytes, stats

    usage = _collect_image_material_usage(doc)
    replaced_pngs: dict[int, bytes] = {}
    mat_variance_bumps: dict[int, float] = {}

    for img_idx, im in enumerate(images):
        is_safe, _ = classify_image_toksvig_safety(doc, bin_data, img_idx, usage)
        if not is_safe:
            stats["skipped_images"] += 1
            continue

        raw = glb_to_astc._extract_image_bytes(im, buffer_views, bin_data)
        if raw is None:
            stats["skipped_images"] += 1
            continue
        pil_img = Image.open(io.BytesIO(raw)).convert("RGBA")
        slots = {slot for _, slot in usage.get(img_idx, [])}

        if "metallicRoughnessTexture" in slots and "baseColorTexture" not in slots:
            out_img = _apply_toksvig_to_roughness_image(pil_img, cfg.roughness_strength)
        else:
            out_img, mean_sigma2 = _apply_toksvig_to_albedo_image(pil_img, cfg.albedo_aa_strength)
            for m_idx, slot in usage.get(img_idx, []):
                if slot == "baseColorTexture":
                    mat_variance_bumps[m_idx] = max(mat_variance_bumps.get(m_idx, 0.0), mean_sigma2)

        buf = io.BytesIO()
        out_img.save(buf, format="PNG")
        replaced_pngs[img_idx] = buf.getvalue()
        stats["filtered_images"] += 1

    if not replaced_pngs:
        return glb_bytes, stats

    # Update roughnessFactor floor on materials whose safe tileable albedo showed micro-variance.
    for m_idx, mean_sigma2 in mat_variance_bumps.items():
        if mean_sigma2 <= 1e-5:
            continue
        pbr = materials[m_idx].setdefault("pbrMetallicRoughness", {})
        r0 = float(pbr.get("roughnessFactor", 0.85))
        r_new = min(float(cfg.max_roughness_floor), math.sqrt(r0 * r0 + float(cfg.roughness_strength) * mean_sigma2))
        if r_new > r0 + 1e-4:
            pbr["roughnessFactor"] = round(r_new, 4)
            stats["updated_materials"] += 1

    # Append updated PNG bufferViews (keeping all geometry/other views untouched).
    bin_buf = bytearray(bin_data)
    for img_idx, png_bytes in replaced_pngs.items():
        pad = (-len(bin_buf)) % 4
        if pad:
            bin_buf.extend(b"\x00" * pad)
        off = len(bin_buf)
        bin_buf.extend(png_bytes)
        bv_idx = len(buffer_views)
        buffer_views.append({"buffer": 0, "byteOffset": off, "byteLength": len(png_bytes)})
        images[img_idx].pop("uri", None)
        images[img_idx]["bufferView"] = bv_idx
        images[img_idx]["mimeType"] = "image/png"

    doc["bufferViews"] = buffer_views
    doc["images"] = images
    buffers = doc.setdefault("buffers", [{}])
    buffers[0] = {"byteLength": len(bin_buf)}
    return glb_to_astc.build_glb(doc, bytes(bin_buf)), stats


# ---------------------------------------------------------------------------
# Inspection (--dry-run) & End-to-End Orchestration
# ---------------------------------------------------------------------------

def inspect_glb_asset(
    input_path: str | Path,
    *,
    asset_type: str = "auto",
    pipeline_cfg: G4PipelineConfig | None = None,
) -> AssetInspection:
    """Inspect a GLB without writing any output files and estimate Colab G4 runtime."""
    cfg = pipeline_cfg or G4PipelineConfig()
    src = Path(input_path)
    raw = src.read_bytes()
    doc, bin_data = glb_to_astc.parse_glb(raw)
    resolved_type, slug, sky_preset = classify_asset(src, asset_type, doc=doc)
    astc_block = "4x4" if resolved_type == "car" else "6x6"

    occ_verts, occ_tris, _, _, auto_origin = _extract_scene_geometry(doc, bin_data, astcenc_bin=cfg.astcenc_bin)
    meshes: list[dict[str, Any]] = doc.get("meshes") or []
    nodes: list[dict[str, Any]] = doc.get("nodes") or []
    visited = bake_ao_colab._collect_node_world_matrices(doc)

    visual_verts = 0
    col_verts = 0
    for node_idx, node_name, _ in visited:
        m_idx = nodes[node_idx].get("mesh")
        if m_idx is None:
            continue
        uname = node_name.upper()
        is_col = uname.startswith("COL_")
        if not is_col and any(uname.startswith(p) for p in bake_ao_colab.NON_VISUAL_PREFIXES):
            continue
        for prim in meshes[int(m_idx)].get("primitives") or []:
            attrs = prim.get("attributes") or {}
            if "POSITION" not in attrs:
                continue
            vcount = int(doc["accessors"][int(attrs["POSITION"])]["count"])
            if is_col:
                col_verts += vcount
            else:
                visual_verts += vcount

    images: list[dict[str, Any]] = doc.get("images") or []
    buffer_views: list[dict[str, Any]] = doc.get("bufferViews") or []
    usage = _collect_image_material_usage(doc)
    ktx2_count = 0
    safe_list: list[str] = []
    skipped_list: list[dict[str, str]] = []
    for idx, im in enumerate(images):
        im_raw = glb_to_astc._extract_image_bytes(im, buffer_views, bin_data)
        if im_raw is not None and im_raw.startswith(ktx2_writer.KTX2_MAGIC):
            ktx2_count += 1
        is_safe, reason = classify_image_toksvig_safety(doc, bin_data, idx, usage)
        label = str(im.get("name") or f"image_{idx}")
        if is_safe:
            safe_list.append(label)
        else:
            skipped_list.append({"image": label, "reason": reason})

    est_s = estimate_g4_seconds(
        visual_vertices=visual_verts,
        col_vertices=col_verts if resolved_type == "track" else 0,
        occluder_triangles=len(occ_tris),
        ao_samples=cfg.ao_samples,
        is_track=(resolved_type == "track" and not cfg.skip_ibl),
        probe_size=cfg.probe_size,
        probe_ggx_samples=cfg.probe_ggx_samples,
        images_to_encode=max(0, len(images) - ktx2_count) if not cfg.skip_astc else 0,
    )

    origin_out = (
        [round(float(auto_origin[0]), 3), round(float(auto_origin[1] + 1.5), 3), round(float(auto_origin[2]), 3)]
        if auto_origin is not None
        else None
    )
    return AssetInspection(
        input_path=str(src),
        asset_type=resolved_type,
        slug=slug,
        sky_preset=sky_preset,
        astc_block=astc_block,
        input_bytes=len(raw),
        occluder_triangles=len(occ_tris),
        visual_vertices=visual_verts,
        col_vertices=col_verts,
        total_images=len(images),
        ktx2_images=ktx2_count,
        safe_tileable_images=safe_list,
        skipped_images=skipped_list,
        probe_origin=origin_out,
        estimated_g4_seconds=est_s,
    )


def bake_asset_file(
    input_path: str | Path,
    output_dir: str | Path,
    *,
    asset_type: str = "auto",
    pipeline_cfg: G4PipelineConfig | None = None,
    probe_origin: tuple[float, float, float] | None = None,
    sky_preset_override: str | None = None,
) -> AssetBakeReport:
    """Run all enabled G4 photorealism stages on a single track or car GLB."""
    t0 = time.perf_counter()
    cfg = pipeline_cfg or G4PipelineConfig()
    src = Path(input_path)
    out_root = Path(output_dir)
    raw = src.read_bytes()
    doc_peek, _ = glb_to_astc.parse_glb(raw)
    resolved_type, slug, auto_sky = classify_asset(src, asset_type, doc=doc_peek)
    sky_preset = sky_preset_override or auto_sky
    astc_block = "4x4" if resolved_type == "car" else "6x6"

    current_bytes = raw

    # Stage 1: Dual-Radius Vertex AO + Contact Shadows + Bent Sky-Vis
    ao_stats: dict[str, Any] = {
        "backend_used": "skipped",
        "occluder_triangles": 0,
        "baked_visual_vertices": 0,
        "baked_col_vertices": 0,
        "mean_ao": 1.0,
        "mean_contact_ao": 1.0,
        "mean_col_sky_vis": 1.0,
    }
    if not cfg.skip_ao:
        ao_cfg = default_ao_config(
            resolved_type,
            samples=cfg.ao_samples,
            backend=cfg.backend,
            require_cuda=cfg.require_cuda,
        )
        current_bytes, ao_stats = bake_dual_radius_ao_bytes(current_bytes, config=ao_cfg)

    # Stage 2: Real Track-Geometry IBL Probe (.ktx2)
    probe_out_path: Path | None = None
    ibl_backend = "skipped"
    if resolved_type == "track" and not cfg.skip_ibl:
        ibl_cfg = TrackIblConfig(
            size=cfg.probe_size,
            mip_count=cfg.probe_mips,
            ggx_samples=cfg.probe_ggx_samples,
            sky_preset=sky_preset,
            probe_origin=probe_origin,
            srgb=cfg.srgb,
            quality="thorough" if cfg.astc_quality in ("thorough", "verythorough", "exhaustive") else cfg.astc_quality,
            backend=cfg.backend,
            require_cuda=cfg.require_cuda,
            ggx_backend="numpy" if cfg.backend == "numpy" else "auto",
            astcenc_bin=cfg.astcenc_bin,
            allow_fallback=cfg.allow_fallback,
        )
        # Raytrace from original pre-ASTC GLB so embedded PNG/JPEG albedo colors can be sampled.
        probe_bytes, ibl_info = bake_track_ibl_probe_bytes(raw, config=ibl_cfg)
        ibl_backend = str(ibl_info["backend_used"])
        probes_dir = out_root / "probes"
        probes_dir.mkdir(parents=True, exist_ok=True)
        probe_out_path = probes_dir / f"probe_{slug}.ktx2"
        probe_out_path.write_bytes(probe_bytes)

    # Stage 3A: Offline Toksvig / Roughness-Specular-AA on safe tileable surfaces
    tok_stats = {"filtered_images": 0, "skipped_images": 0, "updated_materials": 0}
    if not cfg.skip_toksvig and cfg.toksvig.enabled:
        current_bytes, tok_stats = apply_toksvig_safe_tileables_bytes(current_bytes, config=cfg.toksvig)

    # Stage 3B: Repack embedded textures into KTX2 ASTC 6x6 (tracks) / 4x4 (cars)
    astc_stats = glb_to_astc.ConversionStats(input_bytes=len(current_bytes), output_bytes=len(current_bytes))
    if not cfg.skip_astc:
        current_bytes, astc_stats = glb_to_astc.convert_glb_bytes(
            current_bytes,
            block_size=astc_block,
            srgb=cfg.srgb,
            quality=cfg.astc_quality,
            keep_png_fallback=cfg.keep_png_fallback,
            astcenc_bin=cfg.astcenc_bin,
            allow_fallback=cfg.allow_fallback,
            workers=cfg.workers,
        )

    sub_dir = out_root / ("tracks" if resolved_type == "track" else "cars")
    sub_dir.mkdir(parents=True, exist_ok=True)
    out_glb_path = sub_dir / f"{src.stem}_g4.glb"
    out_glb_path.write_bytes(current_bytes)

    elapsed = round(time.perf_counter() - t0, 3)
    return AssetBakeReport(
        input_path=str(src),
        output_glb=str(out_glb_path),
        output_probe_ktx2=str(probe_out_path) if probe_out_path else None,
        asset_type=resolved_type,
        slug=slug,
        backend_ao=str(ao_stats["backend_used"]),
        backend_ibl=ibl_backend,
        occluder_triangles=int(ao_stats["occluder_triangles"]),
        baked_visual_vertices=int(ao_stats["baked_visual_vertices"]),
        baked_col_vertices=int(ao_stats["baked_col_vertices"]),
        mean_ao=round(float(ao_stats["mean_ao"]), 4),
        mean_contact_ao=round(float(ao_stats["mean_contact_ao"]), 4),
        mean_col_sky_vis=round(float(ao_stats["mean_col_sky_vis"]), 4),
        toksvig_filtered_images=int(tok_stats["filtered_images"]),
        toksvig_skipped_images=int(tok_stats["skipped_images"]),
        toksvig_updated_materials=int(tok_stats["updated_materials"]),
        astc_converted_images=int(astc_stats.converted_images),
        astc_kept_ktx2_images=int(astc_stats.kept_ktx2_images),
        input_bytes=len(raw),
        output_bytes=len(current_bytes),
        vram_before_bytes=int(astc_stats.vram_before_bytes),
        vram_after_bytes=int(astc_stats.vram_after_bytes),
        elapsed_seconds=elapsed,
    )


def _release_gpu_memory() -> None:
    """Release cached CUDA/Warp allocations between assets so 65+ asset batches keep VRAM clean."""
    gc.collect()
    try:
        import torch  # type: ignore[import-not-found]
        if torch.cuda.is_available():
            torch.cuda.synchronize()
            torch.cuda.empty_cache()
    except Exception:
        pass
    try:
        import warp as wp  # type: ignore[import-not-found]
        if wp.is_cuda_available():
            wp.synchronize()
    except Exception:
        pass


def _config_fingerprint(cfg: G4PipelineConfig, sky_override: str | None) -> str:
    payload = {
        "ao_samples": cfg.ao_samples,
        "probe_size": cfg.probe_size,
        "probe_mips": cfg.probe_mips,
        "probe_ggx_samples": cfg.probe_ggx_samples,
        "toksvig": asdict(cfg.toksvig),
        "skip_ao": cfg.skip_ao,
        "skip_ibl": cfg.skip_ibl,
        "skip_toksvig": cfg.skip_toksvig,
        "skip_astc": cfg.skip_astc,
        "keep_png_fallback": cfg.keep_png_fallback,
        "astc_quality": cfg.astc_quality,
        "srgb": cfg.srgb,
        "sky_override": sky_override,
    }
    raw = json.dumps(payload, sort_keys=True).encode("utf-8")
    return hashlib.sha256(raw).hexdigest()[:16]


def _file_fingerprint(path: Path) -> dict[str, int]:
    st = path.stat()
    return {"size": int(st.st_size), "mtime_ns": int(st.st_mtime_ns)}


class G4Checkpoint:
    """Crash-safe atomic JSON checkpoint for full-catalog Colab G4 batches."""

    def __init__(self, path: Path) -> None:
        self.path = path
        self.data: dict[str, Any] = {"version": 1, "glb_assets": {}, "gt4_textures": {}}
        if path.exists():
            try:
                loaded = json.loads(path.read_text(encoding="utf-8"))
                if isinstance(loaded, dict):
                    self.data.setdefault("glb_assets", {})
                    self.data.setdefault("gt4_textures", {})
                    self.data.update(loaded)
            except Exception:
                pass

    def is_glb_done(self, key: str, src: Path, cfg_hash: str) -> bool:
        entry = self.data.get("glb_assets", {}).get(key)
        if not isinstance(entry, dict) or entry.get("status") != "done":
            return False
        if entry.get("config_hash") != cfg_hash:
            return False
        fp = _file_fingerprint(src)
        if entry.get("input_size") != fp["size"] or entry.get("input_mtime_ns") != fp["mtime_ns"]:
            return False
        out_glb = entry.get("output_glb")
        if not out_glb or not Path(out_glb).exists():
            return False
        out_probe = entry.get("output_probe_ktx2")
        if out_probe and not Path(out_probe).exists():
            return False
        return True

    def record_glb(
        self,
        key: str,
        src: Path,
        cfg_hash: str,
        *,
        status: str,
        report: AssetBakeReport | None = None,
        error: str | None = None,
    ) -> None:
        fp = _file_fingerprint(src)
        entry: dict[str, Any] = {
            "status": status,
            "config_hash": cfg_hash,
            "input_size": fp["size"],
            "input_mtime_ns": fp["mtime_ns"],
            "updated_at": time.strftime("%Y-%m-%dT%H:%M:%SZ", time.gmtime()),
        }
        if report is not None:
            entry["output_glb"] = report.output_glb
            entry["output_probe_ktx2"] = report.output_probe_ktx2
            entry["elapsed_seconds"] = report.elapsed_seconds
        if error is not None:
            entry["error"] = error
        self.data.setdefault("glb_assets", {})[key] = entry
        self.save()

    def is_gt4_tex_done(self, rel_key: str, src: Path, dst: Path, cfg_hash: str) -> bool:
        entry = self.data.get("gt4_textures", {}).get(rel_key)
        if not isinstance(entry, dict) or entry.get("status") != "done":
            return False
        if entry.get("config_hash") != cfg_hash or not dst.exists():
            return False
        fp = _file_fingerprint(src)
        return entry.get("input_size") == fp["size"] and entry.get("input_mtime_ns") == fp["mtime_ns"]

    def record_gt4_tex(self, rel_key: str, src: Path, dst: Path, cfg_hash: str, toksvig_applied: bool) -> None:
        fp = _file_fingerprint(src)
        self.data.setdefault("gt4_textures", {})[rel_key] = {
            "status": "done",
            "config_hash": cfg_hash,
            "input_size": fp["size"],
            "input_mtime_ns": fp["mtime_ns"],
            "output_ktx2": str(dst),
            "toksvig_applied": toksvig_applied,
        }

    def save(self) -> None:
        self.path.parent.mkdir(parents=True, exist_ok=True)
        with tempfile.NamedTemporaryFile(
            mode="w", encoding="utf-8", dir=self.path.parent, delete=False, suffix=".ckpt.tmp"
        ) as tmp:
            json.dump(self.data, tmp, indent=2)
            tmp_path = Path(tmp.name)
        os.replace(tmp_path, self.path)


def _is_gt4_classic_png_safe_toksvig(rel_posix: str, pil_img: Image.Image, category: str) -> bool:
    """Strictly allow Toksvig on opaque world/track tileables in GT4 classic dumps."""
    if category != "world":
        return False
    low = rel_posix.lower()
    if any(tok in low for tok in UNSAFE_TEXTURE_TOKENS):
        return False
    alpha = np.asarray(pil_img.convert("RGBA"), dtype=np.uint8)[:, :, 3]
    if int(alpha.min()) < 250:
        return False
    return True


def bake_gt4_classic_textures_dir(
    gt4_textures_dir: Path,
    output_dir: Path,
    *,
    cfg: G4PipelineConfig,
    checkpoint: G4Checkpoint,
    cfg_hash: str,
    resume: bool = True,
    filter_pattern: str | None = None,
    limit: int | None = None,
) -> dict[str, int]:
    """Process extracted classic GT4 PNG packs (crs/*, car/hq/*) into KTX2 ASTC + safe Toksvig."""
    out_root = output_dir / "gt4_classic_ktx2"
    out_root.mkdir(parents=True, exist_ok=True)

    all_pngs = sorted(gt4_textures_dir.rglob("*.png"))
    if filter_pattern:
        all_pngs = [p for p in all_pngs if _matches_filter(p, filter_pattern)]
    if limit is not None and limit > 0:
        all_pngs = all_pngs[:limit]

    stats = {
        "total_pngs": len(all_pngs),
        "encoded": 0,
        "toksvig_filtered": 0,
        "resumed_skipped": 0,
        "skipped_animated": 0,
        "failed": 0,
    }

    work_items: list[tuple[Path, str, Path, pack_remaster.TextureProfile]] = []
    for src in all_pngs:
        rel = src.relative_to(gt4_textures_dir)
        rel_posix = rel.as_posix()
        if pack_remaster.should_skip_texture(src):
            stats["skipped_animated"] += 1
            continue
        profile = pack_remaster.classify_texture(rel_posix)
        dst = (out_root / rel).with_suffix(".ktx2")
        if resume and checkpoint.is_gt4_tex_done(rel_posix, src, dst, cfg_hash):
            stats["resumed_skipped"] += 1
            continue
        work_items.append((src, rel_posix, dst, profile))

    if not work_items:
        return stats

    def process_one(item: tuple[Path, str, Path, pack_remaster.TextureProfile]) -> tuple[str, Path, Path, bool, str | None]:
        src, rel_posix, dst, profile = item
        try:
            pil_img = Image.open(src).convert("RGBA")
            tok_applied = False
            if not cfg.skip_toksvig and cfg.toksvig.enabled:
                if _is_gt4_classic_png_safe_toksvig(rel_posix, pil_img, profile.category):
                    pil_img, _ = _apply_toksvig_to_albedo_image(pil_img, cfg.toksvig.albedo_aa_strength)
                    tok_applied = True
            capped = pack_remaster.apply_resolution_cap(pil_img, profile.max_side)
            ktx2_bytes = ktx2_writer.image_to_ktx2(
                capped,
                block_size=profile.block_size,
                srgb=cfg.srgb,
                quality=cfg.astc_quality,
                astcenc_bin=cfg.astcenc_bin,
                allow_fallback=cfg.allow_fallback,
                generate_mipmaps=True,
            )
            dst.parent.mkdir(parents=True, exist_ok=True)
            dst.write_bytes(ktx2_bytes)
            return rel_posix, src, dst, tok_applied, None
        except Exception as exc:
            return rel_posix, src, dst, False, str(exc)

    max_workers = max(1, int(cfg.workers))
    if max_workers > 1 and len(work_items) > 1:
        with ThreadPoolExecutor(max_workers=max_workers) as pool:
            results = list(pool.map(process_one, work_items))
    else:
        results = [process_one(it) for it in work_items]

    for rel_posix, src, dst, tok_applied, err in results:
        if err is not None:
            stats["failed"] += 1
            continue
        stats["encoded"] += 1
        if tok_applied:
            stats["toksvig_filtered"] += 1
        checkpoint.record_gt4_tex(rel_posix, src, dst, cfg_hash, tok_applied)

    checkpoint.save()
    return stats


def _detect_runtime_capabilities(astcenc_bin: str | Path | None = None) -> dict[str, Any]:
    wp_mod, wp_dev = bake_ao_colab._try_init_warp("auto")
    torch_mod, torch_dev = bake_ibl_probes._try_init_torch("auto")
    gpu_name = None
    vram_gb = None
    if torch_mod is not None and torch_dev.startswith("cuda"):
        try:
            gpu_name = str(torch_mod.cuda.get_device_name(0))
            vram_gb = round(torch_mod.cuda.get_device_properties(0).total_memory / (1024 ** 3), 1)
        except Exception:
            gpu_name = "CUDA GPU"
    return {
        "warp_available": wp_mod is not None,
        "warp_device": wp_dev,
        "torch_cuda_available": torch_mod is not None,
        "torch_device": torch_dev,
        "gpu_name": gpu_name,
        "vram_gb": vram_gb,
        "astcenc_path": ktx2_writer.find_astcenc(astcenc_bin),
    }


def _parse_origin(text: str | None) -> tuple[float, float, float] | None:
    if not text:
        return None
    parts = [float(p.strip()) for p in text.split(",")]
    if len(parts) != 3:
        raise ValueError(f"--probe-origin expects 'x,y,z', got {text!r}")
    return (parts[0], parts[1], parts[2])


def _matches_filter(path: Path, pattern: str | None) -> bool:
    if not pattern:
        return True
    pat = pattern.lower()
    text = path.as_posix().lower()
    name = path.name.lower()
    if any(ch in pat for ch in "*?["):
        return fnmatch.fnmatch(name, pat) or fnmatch.fnmatch(text, pat)
    return pat in text


def _collect_targets(args: argparse.Namespace) -> list[tuple[Path, str]]:
    seen: set[Path] = set()
    targets: list[tuple[Path, str]] = []

    def add_target(p: Path, atype: str) -> None:
        resolved = p.resolve()
        if resolved in seen or p.stem.endswith("_g4"):
            return
        if not _matches_filter(p, args.filter):
            return
        seen.add(resolved)
        targets.append((p, atype))

    for p in args.tracks or []:
        add_target(Path(p), "track")
    for p in args.cars or []:
        add_target(Path(p), "car")
    if args.input:
        add_target(Path(args.input), args.asset_type)
    if args.tracks_dir:
        for glb in sorted(Path(args.tracks_dir).rglob("*.glb")):
            add_target(glb, "track")
    if args.cars_dir:
        for glb in sorted(Path(args.cars_dir).rglob("*.glb")):
            add_target(glb, "car")
    for scan_root in (args.input_dir, args.catalog_dir):
        if scan_root:
            for glb in sorted(Path(scan_root).rglob("*.glb")):
                add_target(glb, args.asset_type)

    if args.limit is not None and args.limit > 0:
        targets = targets[: args.limit]
    return targets


def _build_arg_parser() -> argparse.ArgumentParser:
    p = argparse.ArgumentParser(
        description="Unified Colab G4 photorealism baker for the full GT4/AC catalog: "
        "Dual-Radius RT Vertex AO + Real Track IBL Probes + Safe Toksvig/ASTC + Checkpoint/Resume."
    )
    p.add_argument("--catalog-dir", type=Path, default=None, help="Root directory containing tracks/ and cars/ GLB catalog")
    p.add_argument("--tracks-dir", type=Path, default=None, help="Directory of all AC track .glb files (e.g. all 12 AC tracks)")
    p.add_argument("--cars-dir", type=Path, default=None, help="Directory of all AC car .glb files (e.g. all 53 AC cars)")
    p.add_argument(
        "--gt4-textures-dir",
        type=Path,
        default=None,
        help="Optional directory of extracted classic GT4 PNG packs (`gt4tool textures`, crs/* + car/hq/*)",
    )
    p.add_argument("--input", type=Path, default=None, help="Single input .glb file")
    p.add_argument("--input-dir", type=Path, default=None, help="Directory of .glb files to scan recursively")
    p.add_argument("--tracks", nargs="*", default=None, help="Explicit track .glb file(s)")
    p.add_argument("--cars", nargs="*", default=None, help="Explicit car .glb file(s)")
    p.add_argument(
        "--asset-type",
        choices=("auto", "track", "car"),
        default="auto",
        help="Asset classification override for --input / --input-dir / --catalog-dir (default: auto)",
    )
    p.add_argument("--filter", type=str, default=None, help="Optional substring/glob filter for quick smoke tests (default: process all)")
    p.add_argument("--limit", type=int, default=None, help="Optional max asset count for quick smoke tests (default: unlimited)")
    p.add_argument("-o", "--output-dir", type=Path, default=Path("./out_g4"), help="Output directory (default: ./out_g4)")
    p.add_argument("--dry-run", action="store_true", help="Inspect full catalog, classify safe textures, and estimate G4 time/units")
    p.add_argument("--manifest", type=Path, default=None, help="Optional JSON manifest output path")

    p.add_argument("--no-resume", action="store_true", help="Ignore existing g4_checkpoint.json and rebake all assets")
    p.add_argument("--fail-fast", action="store_true", help="Abort immediately on first asset error instead of recording & continuing")

    p.add_argument("--ao-samples", type=int, default=256, help="Hemisphere ray samples per vertex (default: 256 for Colab G4)")
    p.add_argument("--probe-size", type=int, default=128, help="IBL cubemap face resolution (default: 128)")
    p.add_argument("--probe-mips", type=int, default=7, help="IBL GGX mip levels (default: 7)")
    p.add_argument("--probe-ggx-samples", type=int, default=128, help="IBL GGX importance samples per texel (default: 128)")
    p.add_argument("--probe-origin", type=str, default=None, help="Explicit probe capture origin 'x,y,z' in meters")
    p.add_argument(
        "--sky-preset",
        choices=("noon", "golden_hour", "overcast"),
        default=None,
        help="Override track sky preset (default: auto by track name, e.g. Spa=overcast, Interlagos=noon)",
    )

    p.add_argument("--skip-ao", action="store_true", help="Skip Stage 1 (Vertex AO + Contact Shadows)")
    p.add_argument("--skip-ibl", action="store_true", help="Skip Stage 2 (Real Track IBL Probe)")
    p.add_argument("--skip-toksvig", action="store_true", help="Skip Stage 3A (Toksvig Specular-AA)")
    p.add_argument("--skip-astc", action="store_true", help="Skip Stage 3B (KTX2 ASTC repacking)")
    p.add_argument("--keep-png-fallback", action="store_true", help="Keep PNG fallback alongside KHR_texture_basisu KTX2")
    p.add_argument("--srgb", action="store_true", help="Emit ASTC SRGB blocks instead of UNORM")
    p.add_argument(
        "--astc-quality",
        choices=sorted(ktx2_writer.QUALITY_FLAGS),
        default="medium",
        help="astcenc quality preset (default: medium)",
    )
    p.add_argument("--backend", choices=("auto", "cuda", "warp", "numpy"), default="auto", help="Raytracing backend (default: auto)")
    p.add_argument("--require-cuda", action="store_true", help="Fail fast if NVIDIA Warp CUDA GPU is unavailable (no silent CPU fallback)")
    p.add_argument("--astcenc", type=Path, default=None, help="Explicit path to astcenc binary")
    p.add_argument("--allow-fallback", action="store_true", help="Allow void-extent ASTC fallback if astcenc is absent (tests only)")
    p.add_argument("--workers", type=int, default=min(12, os.cpu_count() or 1), help="Parallel CPU threads for astcenc & GT4 packs")
    return p


def main(argv: Sequence[str] | None = None) -> int:
    args = _build_arg_parser().parse_args(argv)
    targets = _collect_targets(args)
    has_gt4_dir = args.gt4_textures_dir is not None and args.gt4_textures_dir.exists()
    if not targets and not has_gt4_dir:
        print(
            "[bake_g4_photoreal] No input assets found. Pass --catalog-dir, --tracks-dir, --cars-dir, "
            "--gt4-textures-dir, --tracks, --cars, --input, or --input-dir.",
            file=sys.stderr,
        )
        return 2

    cfg = G4PipelineConfig(
        ao_samples=args.ao_samples,
        probe_size=args.probe_size,
        probe_mips=args.probe_mips,
        probe_ggx_samples=args.probe_ggx_samples,
        skip_ao=args.skip_ao,
        skip_ibl=args.skip_ibl,
        skip_toksvig=args.skip_toksvig,
        skip_astc=args.skip_astc,
        keep_png_fallback=args.keep_png_fallback,
        astc_quality=args.astc_quality,
        srgb=args.srgb,
        backend=args.backend,
        require_cuda=args.require_cuda,
        astcenc_bin=args.astcenc,
        allow_fallback=args.allow_fallback,
        workers=args.workers,
    )
    if not args.dry_run and (args.require_cuda or args.backend in ("cuda", "warp")):
        bake_ao_colab._try_init_warp(args.backend, require_cuda=True)
    caps = _detect_runtime_capabilities(args.astcenc)
    probe_origin = _parse_origin(args.probe_origin)
    resume = not args.no_resume
    cfg_hash = _config_fingerprint(cfg, args.sky_preset)

    if args.dry_run:
        inspections = [inspect_glb_asset(path, asset_type=atype, pipeline_cfg=cfg) for path, atype in targets]
        glb_est_s = sum(i.estimated_g4_seconds for i in inspections)
        gt4_png_count = 0
        gt4_est_s = 0.0
        if has_gt4_dir and args.gt4_textures_dir is not None:
            pngs = [p for p in args.gt4_textures_dir.rglob("*.png") if _matches_filter(p, args.filter)]
            if args.limit is not None and args.limit > 0:
                pngs = pngs[: args.limit]
            gt4_png_count = len(pngs)
            gt4_est_s = round((gt4_png_count * 0.14) / max(1, min(8, cfg.workers)), 2)

        total_est = round(glb_est_s + gt4_est_s, 2)
        est_units = round((total_est / 3600.0) * COLAB_G4_UNITS_PER_HOUR, 3)
        n_tracks = sum(1 for i in inspections if i.asset_type == "track")
        n_cars = sum(1 for i in inspections if i.asset_type == "car")
        payload = {
            "mode": "dry_run",
            "runtime": caps,
            "total_assets": len(inspections),
            "tracks_count": n_tracks,
            "cars_count": n_cars,
            "gt4_classic_png_count": gt4_png_count,
            "estimated_total_g4_seconds": total_est,
            "estimated_colab_g4_units": est_units,
            "assets": [asdict(i) for i in inspections],
        }
        print(
            f"[bake_g4_photoreal] DRY-RUN ({n_tracks} tracks, {n_cars} cars, {gt4_png_count} GT4 classic PNGs) | "
            f"warp={caps['warp_device']} torch={caps['torch_device']} astcenc={'yes' if caps['astcenc_path'] else 'no'} | "
            f"est G4={total_est:.1f}s (~{est_units:.3f} Colab units)"
        )
        for insp in inspections:
            print(
                f"  - {insp.asset_type.upper():5s} {insp.slug}: "
                f"{insp.occluder_triangles:,} tris, {insp.visual_vertices:,} verts, "
                f"{insp.col_vertices:,} COL verts | "
                f"Toksvig safe={len(insp.safe_tileable_images)}/{insp.total_images} | "
                f"ASTC {insp.astc_block} | sky={insp.sky_preset} | est G4={insp.estimated_g4_seconds:.1f}s"
            )
        if args.manifest:
            args.manifest.parent.mkdir(parents=True, exist_ok=True)
            args.manifest.write_text(json.dumps(payload, indent=2), encoding="utf-8")
        return 0

    checkpoint = G4Checkpoint(args.output_dir / "g4_checkpoint.json")
    reports: list[AssetBakeReport] = []
    resumed_count = 0
    failed_assets: list[dict[str, str]] = []

    for idx, (path, atype) in enumerate(targets, start=1):
        ckpt_key = path.resolve().as_posix()
        if resume and checkpoint.is_glb_done(ckpt_key, path, cfg_hash):
            resumed_count += 1
            print(f"[bake_g4_photoreal] [{idx}/{len(targets)}] RESUME skip (already done): {path.name}")
            continue
        try:
            rep = bake_asset_file(
                path,
                args.output_dir,
                asset_type=atype,
                pipeline_cfg=cfg,
                probe_origin=probe_origin,
                sky_preset_override=args.sky_preset,
            )
            reports.append(rep)
            checkpoint.record_glb(ckpt_key, path, cfg_hash, status="done", report=rep)
            print(
                f"[bake_g4_photoreal] [{idx}/{len(targets)}] {rep.asset_type.upper()} {rep.slug} -> {rep.output_glb} "
                f"(backend_ao={rep.backend_ao}, backend_ibl={rep.backend_ibl}, "
                f"AO={rep.mean_ao:.3f}, contact={rep.mean_contact_ao:.3f}, "
                f"Toksvig={rep.toksvig_filtered_images}/{rep.toksvig_filtered_images + rep.toksvig_skipped_images}, "
                f"ASTC={rep.astc_converted_images} conv/{rep.astc_kept_ktx2_images} kept, "
                f"probe={Path(rep.output_probe_ktx2).name if rep.output_probe_ktx2 else 'none'}, "
                f"{rep.elapsed_seconds:.2f}s)"
            )
        except Exception as exc:
            checkpoint.record_glb(ckpt_key, path, cfg_hash, status="failed", error=str(exc))
            failed_assets.append({"input_path": str(path), "error": str(exc)})
            print(f"[bake_g4_photoreal] [{idx}/{len(targets)}] ERROR on {path.name}: {exc}", file=sys.stderr)
            if args.fail_fast:
                return 1
        finally:
            _release_gpu_memory()

    gt4_stats: dict[str, int] | None = None
    if has_gt4_dir and args.gt4_textures_dir is not None:
        gt4_stats = bake_gt4_classic_textures_dir(
            args.gt4_textures_dir,
            args.output_dir,
            cfg=cfg,
            checkpoint=checkpoint,
            cfg_hash=cfg_hash,
            resume=resume,
            filter_pattern=args.filter,
            limit=args.limit,
        )
        print(
            f"[bake_g4_photoreal] GT4 classic textures: encoded={gt4_stats['encoded']}, "
            f"toksvig={gt4_stats['toksvig_filtered']}, resumed={gt4_stats['resumed_skipped']}, "
            f"anim_skipped={gt4_stats['skipped_animated']}, failed={gt4_stats['failed']}"
        )

    manifest_path = args.manifest or (args.output_dir / "g4_bake_manifest.json")
    manifest_path.parent.mkdir(parents=True, exist_ok=True)
    manifest_payload = {
        "mode": "bake",
        "runtime": caps,
        "config_hash": cfg_hash,
        "total_assets": len(reports),
        "resumed_skipped": resumed_count,
        "failed_assets": failed_assets,
        "gt4_classic_textures": gt4_stats,
        "reports": [asdict(r) for r in reports],
    }
    manifest_path.write_text(json.dumps(manifest_payload, indent=2), encoding="utf-8")
    return 1 if failed_assets else 0


if __name__ == "__main__":
    raise SystemExit(main())
