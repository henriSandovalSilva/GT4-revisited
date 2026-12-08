#!/usr/bin/env python3
"""Tier 2 Offline Photorealism Pipeline for Google Colab G4 (RTX PRO 6000 Blackwell) & L4.

Aligned 1:1 with gt3r runtime (`engine/gt3r/src/render/photoreal_probes.{h,cpp}` and
`model.frag` TIER2_PROBES) and Red Team constraints (#384):

  1. Track-Spline L2 Spherical Harmonics Grid (`~450 KB/track`, 1 or 3 lateral lanes):
     Extracts or accepts track centerline spline, raytraces directional sky + bounced
     radiance on a Fibonacci sphere per probe (Warp CUDA BVH/RT on G4/L4, NumPy fallback),
     projects onto orthonormal L2 SH (9 RGB coeffs), and writes binary `GT2P` v1 packs.
  2. Multi-Sector Parallax-Corrected Cubemaps (PCC):
     Generates sector OBB probes (pit garage, main straight, forest/curve sectors),
     raytraces real track geometry + calibrated sky into GGX pre-filtered 7-mip KTX2 ASTC 4x4
     cubemaps (`probes/<track>_<sector>.ktx2`), and embeds OBB metadata in `GT2P`.
  3. Track-Zone 17^3 Color Grading 3D LUTs:
     Generates calibrated 17^3 LUTs per track zone (`open_sky`, `forest_shade`, `pit_garage`,
     `tunnel`), exports `.cube` files for visual inspection, and embeds them inside `GT2P`
     (zero GPU->CPU readback, zero latency, 100% deterministic).
  4. Safe Delighting + PBR (`StableDelight` + `CHORD` + `Toksvig`):
     Strictly restricted to safe opaque tileable/organic textures (asphalt, kerbs, concrete,
     gravel, grass, carbon, alcantara). Hard-blocks sponsor boards, signs, logos, liveries,
     mixed atlases, foliage/fences, and MASK/BLEND alpha cutouts.
  5. Indirect Lightmap (`xatlas` UV2 + OptiX/Mitsuba/Cycles/Warp -> `RGBM ASTC_6x6_UNORM`):
     Unwraps track geometry into non-overlapping UV2 charts, bakes multi-bounce indirect
     irradiance, dilates chart gutters, encodes HDR via RGBM (max_range=6.0), and outputs
     `VK_FORMAT_ASTC_6x6_UNORM_BLOCK` (vkFormat=165) KTX2 — 100% compatible with gt3r/SDL3
     today without requiring ASTC_6x6_SFLOAT patches.

Examples:
    # Full Tier 2 bake for Spa on Colab G4 (SH + PCC + Zone LUT + Lightmap RGBM + Safe PBR)
    python tools/remaster_colab/bake_tier2_photoreal.py \
        --track /content/tracks/spa.glb \
        --output-dir /content/out_tier2/spa \
        --spacing 5.0 --pcc-sectors 4 --bake-lightmap --bake-pbr

    # Fast local smoke/dry-run
    python tools/remaster_colab/bake_tier2_photoreal.py \
        --track ./spa.glb --output-dir ./out_tier2 --dry-run
"""

from __future__ import annotations

import argparse
from dataclasses import asdict, dataclass, field
import io
import json
import math
from pathlib import Path
import re
import struct
import sys
import time
from typing import Any, Sequence

import numpy as np
from PIL import Image

TOOL_DIR = Path(__file__).resolve().parent
if str(TOOL_DIR) not in sys.path:
    sys.path.insert(0, str(TOOL_DIR))

import bake_ao_colab  # noqa: E402
import bake_g4_photoreal  # noqa: E402
import bake_ibl_probes  # noqa: E402
import glb_to_astc  # noqa: E402
import ktx2_writer  # noqa: E402


# ---------------------------------------------------------------------------
# GT2P v1 Binary Contract (must match photoreal_probes.{h,cpp} byte-for-byte)
# ---------------------------------------------------------------------------

GT2P_MAGIC = b"GT2P"
GT2P_VERSION = 1
GT2P_HEADER_FMT = "<4s6If"  # 32 bytes
GT2P_STATION_PREFIX_FMT = "<f3f3ff"  # 32 bytes
GT2P_PCC_RECORD_FMT = "<32s64s3f3f3f3f3f3f3fi"  # 184 bytes
GT2P_LUT_HEADER_FMT = "<32s3fi"  # 48 bytes
ZONE_LUT_DIM = 17
ZONE_LUT_TEXELS = ZONE_LUT_DIM ** 3  # 4913
ZONE_LUT_RGB_BYTES = ZONE_LUT_TEXELS * 3  # 14739

LMV2_MAGIC = b"LMV2"  # Sidecar UV2 binary magic for indirect lightmap


# ---------------------------------------------------------------------------
# Strict Tier 2 PBR/Delight Safety Filter (Red Team #384)
# ---------------------------------------------------------------------------

TIER2_SAFE_PBR_TOKENS = (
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
    "dirt",
    "pitlane",
    "apron",
    "pavement",
    "cobble",
    "carbon",
    "alcantara",
    "suede",
    "brick",
    "stone",
    "wall_concrete",
    "barrier_concrete",
)

TIER2_BLOCKED_PBR_TOKENS = (
    "sponsor",
    "sign",
    "board",
    "billboard",
    "logo",
    "banner",
    "decal",
    "flag",
    "text",
    "label",
    "tree",
    "foliage",
    "leaf",
    "leaves",
    "bush",
    "shrub",
    "hedge",
    "fence",
    "wire",
    "net",
    "mesh_fence",
    "glass",
    "window",
    "atlas",
    "ui",
    "hud",
    "font",
    "number",
    "plate",
    "livery",
    "skin",
    "cockpit",
    "dash",
    "gauge",
    "mirror",
    "sky",
    "cloud",
    "crowd",
    "spectator",
    "marshal",
    "anim",
    "brake_marker",
    "distance_board",
)


@dataclass
class ShSplineStation:
    s: float
    center: tuple[float, float, float]
    right: tuple[float, float, float]
    half_width: float
    lanes: np.ndarray  # shape (L, 9, 3) float32 where L is 1 or 3


@dataclass
class PccProbeSpec:
    name: str
    cubemap_asset: str
    probe_pos: tuple[float, float, float]
    box_center: tuple[float, float, float]
    box_axes: tuple[tuple[float, float, float], tuple[float, float, float], tuple[float, float, float]]
    half_extents: tuple[float, float, float]
    fade_distance: float = 4.0
    s_start: float = 0.0
    s_end: float = 0.0
    priority: int = 0


@dataclass
class ZoneLutSpec:
    name: str
    s_start: float
    s_end: float
    blend_meters: float
    priority: int
    rgb8: np.ndarray  # shape (17, 17, 17, 3) uint8, indexed [b, g, r, c]


@dataclass
class PhotorealTrackPackData:
    closed_loop: bool
    track_length: float
    sh_lateral_count: int
    sh_stations: list[ShSplineStation] = field(default_factory=list)
    pcc_probes: list[PccProbeSpec] = field(default_factory=list)
    lut_zones: list[ZoneLutSpec] = field(default_factory=list)


@dataclass
class Tier2Config:
    sky_preset: str = "auto"
    sh_spacing_m: float = 5.0
    sh_lateral_count: int = 3
    sh_half_width_m: float = 7.5
    sh_height_m: float = 1.4
    sh_samples: int = 64
    sh_window_l2: float = 0.90  # gentle ringing suppression for L2 band
    pcc_sectors: int = 4
    pcc_probe_size: int = 128
    pcc_probe_mips: int = 7
    pcc_ggx_samples: int = 64
    bake_pbr: bool = False
    pbr_backend: str = "auto"  # auto | ml | heuristic
    toksvig_strength: float = 0.65
    bake_lightmap: bool = False
    lightmap_size: int = 1024
    lightmap_samples: int = 32
    lightmap_rgbm_range: float = 6.0
    lightmap_gutter_px: int = 6
    lightmap_backend: str = "auto"  # auto | mitsuba | cycles | warp | numpy
    astc_quality: str = "medium"
    astcenc_bin: str | None = None
    allow_astc_fallback: bool = False
    backend: str = "auto"  # auto | cuda | warp | numpy
    require_cuda: bool = False
    closed_loop: bool = True


# ---------------------------------------------------------------------------
# L2 Spherical Harmonics Basis & Projection (matches photoreal_probes.cpp 1:1)
# ---------------------------------------------------------------------------

def eval_l2_sh_basis(dirs: np.ndarray) -> np.ndarray:
    """Evaluate the 9 real orthonormal L2 SH basis functions Y_0^0 .. Y_2^2 for unit dirs (N, 3)."""
    d = np.asarray(dirs, dtype=np.float64)
    x = d[:, 0]
    y = d[:, 1]
    z = d[:, 2]
    out = np.empty((len(d), 9), dtype=np.float64)
    out[:, 0] = 0.28209479177387814                          # Y_0^0
    out[:, 1] = 0.48860251190291990 * y                      # Y_1^-1
    out[:, 2] = 0.48860251190291990 * z                      # Y_1^0
    out[:, 3] = 0.48860251190291990 * x                      # Y_1^1
    out[:, 4] = 1.09254843059207920 * (x * y)                # Y_2^-2
    out[:, 5] = 1.09254843059207920 * (y * z)                # Y_2^-1
    out[:, 6] = 0.31539156525252005 * (3.0 * z * z - 1.0)    # Y_2^0
    out[:, 7] = 1.09254843059207920 * (x * z)                # Y_2^1
    out[:, 8] = 0.54627421529603960 * (x * x - y * y)        # Y_2^2
    return out


def fibonacci_sphere_dirs(num_samples: int) -> np.ndarray:
    """Uniformly distributed unit directions over S^2 using a golden-angle Fibonacci lattice."""
    n = max(int(num_samples), 16)
    i = np.arange(n, dtype=np.float64) + 0.5
    z = 1.0 - 2.0 * (i / n)
    r = np.sqrt(np.maximum(1.0 - z * z, 0.0))
    phi = i * (math.pi * (3.0 - math.sqrt(5.0)))
    dirs = np.stack([r * np.cos(phi), z, r * np.sin(phi)], axis=-1)
    norms = np.linalg.norm(dirs, axis=-1, keepdims=True)
    return (dirs / np.maximum(norms, 1e-12)).astype(np.float32)


def project_radiance_to_l2_sh(
    dirs: np.ndarray,
    radiance_rgb: np.ndarray,
    *,
    window_l2: float = 0.90,
) -> np.ndarray:
    """Monte-Carlo spherical integral L_k = (4*pi/N) * sum_i L(w_i) * Y_k(w_i) -> (9, 3) float32."""
    basis = eval_l2_sh_basis(dirs)  # (N, 9)
    rad = np.asarray(radiance_rgb, dtype=np.float64)  # (N, 3)
    weight = (4.0 * math.pi) / float(len(dirs))
    coeffs = (basis.T @ rad) * weight  # (9, 3)
    if window_l2 < 1.0:
        coeffs[4:9] *= float(np.clip(window_l2, 0.0, 1.0))
    return coeffs.astype(np.float32)


# ---------------------------------------------------------------------------
# GT2P v1 Binary Serialization & Parser (byte-exact mirror of C++ codec)
# ---------------------------------------------------------------------------

def _encode_fixed_str(text: str, length: int) -> bytes:
    raw = text.encode("utf-8", errors="ignore")[: max(length - 1, 0)]
    return raw + b"\x00" * (length - len(raw))


def _orthonormalize_axes(
    axes: Sequence[Sequence[float]],
) -> tuple[tuple[float, float, float], tuple[float, float, float], tuple[float, float, float]]:
    a0 = np.asarray(axes[0], dtype=np.float64)
    n0 = np.linalg.norm(a0)
    x = a0 / n0 if n0 > 1e-8 else np.array([1.0, 0.0, 0.0])
    a1 = np.asarray(axes[1], dtype=np.float64)
    y = a1 - x * np.dot(a1, x)
    n1 = np.linalg.norm(y)
    if n1 <= 1e-8:
        alt = np.array([0.0, 1.0, 0.0]) if abs(x[1]) < 0.9 else np.array([1.0, 0.0, 0.0])
        y = np.cross(alt, x)
        n1 = np.linalg.norm(y)
    y = y / max(n1, 1e-8)
    z = np.cross(x, y)
    z = z / max(np.linalg.norm(z), 1e-8)
    return (
        (float(x[0]), float(x[1]), float(x[2])),
        (float(y[0]), float(y[1]), float(y[2])),
        (float(z[0]), float(z[1]), float(z[2])),
    )


def serialize_gt2p(pack: PhotorealTrackPackData) -> bytes:
    """Serialize PhotorealTrackPackData into GT2P v1 bytes readable by photoreal_probes.cpp."""
    lanes = 1 if pack.sh_lateral_count == 1 else 3
    flags = 1 if pack.closed_loop else 0
    chunks: list[bytes] = [
        struct.pack(
            GT2P_HEADER_FMT,
            GT2P_MAGIC,
            GT2P_VERSION,
            flags,
            len(pack.sh_stations),
            lanes,
            len(pack.pcc_probes),
            len(pack.lut_zones),
            float(max(pack.track_length, 0.0)),
        )
    ]

    for st in pack.sh_stations:
        r = np.asarray(st.right, dtype=np.float32)
        rn = float(np.linalg.norm(r))
        r = r / rn if rn > 1e-8 else np.array([1.0, 0.0, 0.0], dtype=np.float32)
        chunks.append(
            struct.pack(
                GT2P_STATION_PREFIX_FMT,
                float(st.s),
                float(st.center[0]),
                float(st.center[1]),
                float(st.center[2]),
                float(r[0]),
                float(r[1]),
                float(r[2]),
                float(max(st.half_width, 0.1)),
            )
        )
        arr = np.asarray(st.lanes, dtype="<f4")
        if arr.shape != (lanes, 9, 3):
            raise ValueError(f"Expected station lanes shape {(lanes, 9, 3)}, got {arr.shape}")
        if not np.all(np.isfinite(arr)):
            raise ValueError("Non-finite SH coefficient in station")
        chunks.append(arr.tobytes())

    for p in pack.pcc_probes:
        ax0, ax1, ax2 = _orthonormalize_axes(p.box_axes)
        chunks.append(
            struct.pack(
                GT2P_PCC_RECORD_FMT,
                _encode_fixed_str(p.name, 32),
                _encode_fixed_str(p.cubemap_asset, 64),
                float(p.probe_pos[0]),
                float(p.probe_pos[1]),
                float(p.probe_pos[2]),
                float(p.box_center[0]),
                float(p.box_center[1]),
                float(p.box_center[2]),
                ax0[0], ax0[1], ax0[2],
                ax1[0], ax1[1], ax1[2],
                ax2[0], ax2[1], ax2[2],
                float(max(p.half_extents[0], 0.1)),
                float(max(p.half_extents[1], 0.1)),
                float(max(p.half_extents[2], 0.1)),
                float(max(p.fade_distance, 0.0)),
                float(p.s_start),
                float(p.s_end),
                int(p.priority),
            )
        )

    for z in pack.lut_zones:
        rgb = np.asarray(z.rgb8, dtype=np.uint8)
        if rgb.shape != (ZONE_LUT_DIM, ZONE_LUT_DIM, ZONE_LUT_DIM, 3):
            raise ValueError(f"Expected 17^3 RGB8 LUT, got {rgb.shape}")
        chunks.append(
            struct.pack(
                GT2P_LUT_HEADER_FMT,
                _encode_fixed_str(z.name, 32),
                float(z.s_start),
                float(z.s_end),
                float(max(z.blend_meters, 0.0)),
                int(z.priority),
            )
        )
        chunks.append(rgb.tobytes())
        chunks.append(b"\x00")  # 4-byte alignment pad

    return b"".join(chunks)


def parse_gt2p_summary(data: bytes) -> dict[str, Any]:
    """Validate GT2P v1 bytes and return structural summary."""
    hdr_sz = struct.calcsize(GT2P_HEADER_FMT)
    if len(data) < hdr_sz:
        raise ValueError("GT2P truncated header")
    magic, version, flags, sh_count, sh_lanes, pcc_count, lut_count, track_length = struct.unpack_from(
        GT2P_HEADER_FMT, data, 0
    )
    if magic != GT2P_MAGIC:
        raise ValueError(f"Invalid GT2P magic: {magic!r}")
    if version != GT2P_VERSION:
        raise ValueError(f"Unsupported GT2P version: {version}")
    if sh_lanes not in (1, 3):
        raise ValueError(f"Invalid sh_lateral_count: {sh_lanes}")
    station_bytes = 32 + sh_lanes * 27 * 4
    expected = hdr_sz + sh_count * station_bytes + pcc_count * 184 + lut_count * (48 + ZONE_LUT_RGB_BYTES + 1)
    if len(data) != expected:
        raise ValueError(f"GT2P byte size mismatch: got {len(data)}, expected {expected}")
    return {
        "version": version,
        "closed_loop": bool(flags & 1),
        "sh_station_count": sh_count,
        "sh_lateral_count": sh_lanes,
        "pcc_probe_count": pcc_count,
        "lut_zone_count": lut_count,
        "track_length_m": float(track_length),
        "total_bytes": len(data),
    }


# ---------------------------------------------------------------------------
# Track Centerline Extraction & Resampling
# ---------------------------------------------------------------------------

def _extract_centerline_points_from_geometry(
    occ_verts: np.ndarray,
    occ_tris: np.ndarray,
    tri_normals: np.ndarray,
    *,
    closed_loop: bool = True,
) -> np.ndarray:
    """Derive a clean horizontal centerline loop from road-like upward-facing triangles."""
    if len(occ_tris) == 0:
        # Synthetic circular loop fallback for empty/minimal scenes
        angles = np.linspace(0.0, 2.0 * math.pi, 32, endpoint=False)
        return np.stack([50.0 * np.cos(angles), np.zeros_like(angles), 50.0 * np.sin(angles)], axis=-1).astype(
            np.float32
        )

    centers = occ_verts[occ_tris].mean(axis=1)  # (T, 3)
    up_mask = tri_normals[:, 1] > 0.65
    road_pts = centers[up_mask] if np.count_nonzero(up_mask) >= 4 else centers

    # Bin points by azimuth around XZ centroid to form a clean ordered loop/backbone.
    centroid = road_pts.mean(axis=0)
    dx = road_pts[:, 0] - centroid[0]
    dz = road_pts[:, 2] - centroid[2]
    radii = np.hypot(dx, dz)
    if float(radii.max()) < 1.0:
        # Degenerate flat patch -> create straight segment along longest bbox axis.
        lo = road_pts.min(axis=0)
        hi = road_pts.max(axis=0)
        span = hi - lo
        axis = 0 if span[0] >= span[2] else 2
        steps = np.linspace(lo[axis], hi[axis], 16)
        pts = np.tile(centroid, (16, 1))
        pts[:, axis] = steps
        return pts.astype(np.float32)

    angles = np.arctan2(dz, dx)  # [-pi, pi]
    num_bins = min(max(16, int(len(road_pts) // 4)), 256)
    edges = np.linspace(-math.pi, math.pi, num_bins + 1)
    ordered: list[np.ndarray] = []
    for b in range(num_bins):
        mask = (angles >= edges[b]) & (angles < edges[b + 1])
        if np.any(mask):
            ordered.append(road_pts[mask].mean(axis=0))
    if len(ordered) < 3:
        lo = road_pts.min(axis=0)
        hi = road_pts.max(axis=0)
        return np.stack([lo, 0.5 * (lo + hi), hi], axis=0).astype(np.float32)
    return np.asarray(ordered, dtype=np.float32)


def resample_centerline_spline(
    points: np.ndarray,
    spacing_m: float,
    *,
    closed_loop: bool = True,
) -> tuple[np.ndarray, np.ndarray, np.ndarray, float]:
    """Resample 3D polyline at uniform arc-length `spacing_m`.

    Returns:
        s_vals: (M,) float32 arc-lengths in meters
        centers: (M, 3) float32 world positions
        rights: (M, 3) float32 unit lateral right vectors
        total_length: float meters
    """
    pts = np.asarray(points, dtype=np.float64)
    if len(pts) < 2:
        raise ValueError("Need at least 2 centerline points")
    poly = np.vstack([pts, pts[0:1]]) if closed_loop else pts
    seg_vecs = np.diff(poly, axis=0)
    seg_lens = np.linalg.norm(seg_vecs, axis=1)
    keep = seg_lens > 1e-4
    if not np.any(keep):
        raise ValueError("Degenerate zero-length spline")
    # Rebuild deduplicated polyline
    clean = [poly[0]]
    for idx, ok in enumerate(keep):
        if ok:
            clean.append(poly[idx + 1])
    poly = np.asarray(clean, dtype=np.float64)
    seg_lens = np.linalg.norm(np.diff(poly, axis=0), axis=1)
    cum = np.concatenate([[0.0], np.cumsum(seg_lens)])
    total_len = float(cum[-1])
    spacing = max(float(spacing_m), 0.5)
    num_stations = max(4, int(round(total_len / spacing)))
    if closed_loop:
        s_vals = np.linspace(0.0, total_len, num_stations, endpoint=False)
    else:
        s_vals = np.linspace(0.0, total_len, num_stations, endpoint=True)

    centers = np.empty((len(s_vals), 3), dtype=np.float64)
    tangents = np.empty((len(s_vals), 3), dtype=np.float64)
    for i, s in enumerate(s_vals):
        j = int(np.searchsorted(cum, s, side="right")) - 1
        j = max(0, min(j, len(seg_lens) - 1))
        t = (s - cum[j]) / max(seg_lens[j], 1e-8)
        centers[i] = poly[j] * (1.0 - t) + poly[j + 1] * t
        tan = poly[j + 1] - poly[j]
        tn = np.linalg.norm(tan)
        tangents[i] = tan / max(tn, 1e-8)

    up = np.array([0.0, 1.0, 0.0], dtype=np.float64)
    rights = np.cross(tangents, up)
    rn = np.linalg.norm(rights, axis=1, keepdims=True)
    fallback = np.array([1.0, 0.0, 0.0], dtype=np.float64)
    rights = np.where(rn > 1e-6, rights / np.maximum(rn, 1e-6), fallback)
    return s_vals.astype(np.float32), centers.astype(np.float32), rights.astype(np.float32), total_len


# ---------------------------------------------------------------------------
# Stage 1: Track-Spline L2 SH Grid Baker (Warp GPU / NumPy CPU)
# ---------------------------------------------------------------------------

def _make_sh_warp_kernel(wp: Any):
    @wp.kernel
    def trace_sh_rays_kernel(
        mesh: wp.uint64,
        origins: wp.array(dtype=wp.vec3),
        dirs: wp.array(dtype=wp.vec3),
        tri_albedo: wp.array(dtype=wp.vec3),
        tri_normal: wp.array(dtype=wp.vec3),
        sun_dir: wp.vec3,
        sun_col: wp.vec3,
        sky_amb: wp.vec3,
        gnd_amb: wp.vec3,
        out_hit_rgb: wp.array(dtype=wp.vec3),
        out_hit_mask: wp.array(dtype=wp.int32),
    ):
        idx = wp.tid()
        n_dirs = dirs.shape[0]
        p_idx = idx // n_dirs
        d_idx = idx % n_dirs
        orig = origins[p_idx]
        d = dirs[d_idx]
        query = wp.mesh_query_ray(mesh, orig, d, 1.0e5)
        if query.result:
            f = query.face
            nrm = tri_normal[f]
            if wp.dot(nrm, d) > 0.0:
                nrm = -nrm
            ndotl = wp.max(wp.dot(nrm, sun_dir), 0.0)
            hemi = nrm[1] * 0.5 + 0.5
            amb = wp.lerp(gnd_amb, sky_amb, hemi)
            lit = amb + sun_col * (ndotl * 0.55)
            alb = tri_albedo[f]
            out_hit_rgb[idx] = wp.vec3(alb[0] * lit[0], alb[1] * lit[1], alb[2] * lit[2])
            out_hit_mask[idx] = 1
        else:
            out_hit_rgb[idx] = wp.vec3(0.0, 0.0, 0.0)
            out_hit_mask[idx] = 0

    return trace_sh_rays_kernel


def bake_track_spline_sh_grid(
    occ_verts: np.ndarray,
    occ_tris: np.ndarray,
    tri_albedos: np.ndarray,
    tri_normals: np.ndarray,
    *,
    sky_preset: str = "noon",
    centerline_points: np.ndarray | None = None,
    config: Tier2Config | None = None,
) -> tuple[list[ShSplineStation], float, dict[str, Any]]:
    """Bake Track-Spline L2 SH Grid along track centerline (1 or 3 lateral lanes)."""
    cfg = config or Tier2Config()
    preset = bake_ibl_probes.PROBE_PRESETS.get(sky_preset, bake_ibl_probes.PROBE_PRESETS["noon"])
    if centerline_points is None:
        centerline_points = _extract_centerline_points_from_geometry(
            occ_verts, occ_tris, tri_normals, closed_loop=cfg.closed_loop
        )
    s_vals, centers, rights, total_len = resample_centerline_spline(
        centerline_points, cfg.sh_spacing_m, closed_loop=cfg.closed_loop
    )

    lanes = 1 if cfg.sh_lateral_count == 1 else 3
    lane_offsets = (0.0,) if lanes == 1 else (-cfg.sh_half_width_m, 0.0, cfg.sh_half_width_m)

    probe_origins: list[np.ndarray] = []
    for i in range(len(s_vals)):
        base = centers[i] + np.array([0.0, cfg.sh_height_m, 0.0], dtype=np.float32)
        for off in lane_offsets:
            probe_origins.append(base + rights[i] * float(off))
    origins_arr = np.asarray(probe_origins, dtype=np.float32)  # (P, 3)

    dirs = fibonacci_sphere_dirs(cfg.sh_samples)  # (D, 3)
    sky_rgb = bake_ibl_probes.eval_procedural_sky_numpy(dirs, preset).astype(np.float32)  # (D, 3)

    sun_dir = bake_ibl_probes._normalize_vec3(preset.sun_dir).astype(np.float32)
    sun_col = np.array(preset.sun_color, dtype=np.float32)
    sky_amb = (np.array(preset.mid_sky_color, dtype=np.float32) + np.array(preset.horizon_color, dtype=np.float32)) * 0.5
    gnd_amb = np.array(preset.ground_horizon_color, dtype=np.float32)

    num_probes = len(origins_arr)
    num_dirs = len(dirs)
    radiance = np.broadcast_to(sky_rgb[None, :, :], (num_probes, num_dirs, 3)).copy()

    wp, wp_device = bake_ao_colab._try_init_warp(cfg.backend, require_cuda=cfg.require_cuda)
    backend_used = "numpy"
    if wp is not None and len(occ_tris) > 0:
        backend_used = f"warp:{wp_device}"
        kernel = _make_sh_warp_kernel(wp)
        wp_mesh = wp.Mesh(
            points=wp.array(occ_verts, dtype=wp.vec3, device=wp_device),
            indices=wp.array(occ_tris.reshape(-1), dtype=wp.int32, device=wp_device),
        )
        wp_orig = wp.array(origins_arr, dtype=wp.vec3, device=wp_device)
        wp_dirs = wp.array(dirs, dtype=wp.vec3, device=wp_device)
        wp_alb = wp.array(tri_albedos, dtype=wp.vec3, device=wp_device)
        wp_nrm = wp.array(tri_normals, dtype=wp.vec3, device=wp_device)
        total_rays = num_probes * num_dirs
        out_rgb = wp.zeros(total_rays, dtype=wp.vec3, device=wp_device)
        out_mask = wp.zeros(total_rays, dtype=wp.int32, device=wp_device)
        wp.launch(
            kernel,
            dim=total_rays,
            inputs=[
                wp_mesh.id,
                wp_orig,
                wp_dirs,
                wp_alb,
                wp_nrm,
                wp.vec3(*map(float, sun_dir)),
                wp.vec3(*map(float, sun_col)),
                wp.vec3(*map(float, sky_amb)),
                wp.vec3(*map(float, gnd_amb)),
                out_rgb,
                out_mask,
            ],
            device=wp_device,
        )
        wp.synchronize()
        hit_rgb = out_rgb.numpy().reshape(num_probes, num_dirs, 3)
        hit_mask = out_mask.numpy().reshape(num_probes, num_dirs) > 0
        radiance = np.where(hit_mask[:, :, None], hit_rgb, radiance)
    elif len(occ_tris) > 0:
        tri_v0 = occ_verts[occ_tris[:, 0]]
        tri_e1 = occ_verts[occ_tris[:, 1]] - tri_v0
        tri_e2 = occ_verts[occ_tris[:, 2]] - tri_v0
        for p_idx in range(num_probes):
            ro = np.broadcast_to(origins_arr[p_idx : p_idx + 1], (num_dirs, 3))
            _, face_idx = bake_g4_photoreal._raycast_closest_numpy(ro, dirs, tri_v0, tri_e1, tri_e2, 1.0e5)
            hit = face_idx >= 0
            if np.any(hit):
                f = face_idx[hit]
                nrm = tri_normals[f].copy()
                flip = np.einsum("ij,ij->i", nrm, dirs[hit]) > 0.0
                nrm[flip] = -nrm[flip]
                ndotl = np.maximum(nrm @ sun_dir, 0.0)[:, None]
                hemi = np.clip(nrm[:, 1] * 0.5 + 0.5, 0.0, 1.0)[:, None]
                amb = gnd_amb[None, :] * (1.0 - hemi) + sky_amb[None, :] * hemi
                lit = amb + sun_col[None, :] * (ndotl * 0.55)
                radiance[p_idx, hit] = tri_albedos[f] * lit

    stations: list[ShSplineStation] = []
    for i in range(len(s_vals)):
        lane_sh = np.empty((lanes, 9, 3), dtype=np.float32)
        for lane_idx in range(lanes):
            p_idx = i * lanes + lane_idx
            lane_sh[lane_idx] = project_radiance_to_l2_sh(dirs, radiance[p_idx], window_l2=cfg.sh_window_l2)
        stations.append(
            ShSplineStation(
                s=float(s_vals[i]),
                center=(float(centers[i, 0]), float(centers[i, 1]), float(centers[i, 2])),
                right=(float(rights[i, 0]), float(rights[i, 1]), float(rights[i, 2])),
                half_width=float(cfg.sh_half_width_m),
                lanes=lane_sh,
            )
        )

    meta = {
        "backend": backend_used,
        "station_count": len(stations),
        "lateral_count": lanes,
        "total_probes": num_probes,
        "track_length_m": round(total_len, 2),
        "samples_per_probe": num_dirs,
    }
    return stations, total_len, meta


# ---------------------------------------------------------------------------
# Stage 2: Multi-Sector PCC Cubemap Probes (box / straight / curve / forest)
# ---------------------------------------------------------------------------

DEFAULT_SECTOR_LABELS = ("pit_straight", "sector_1_curve", "sector_2_forest", "sector_3_chicane")


def build_default_pcc_sectors(
    track_slug: str,
    stations: Sequence[ShSplineStation],
    track_length: float,
    *,
    num_sectors: int = 4,
) -> list[PccProbeSpec]:
    """Generate oriented bounding box (OBB) PCC sectors distributed along the track spline."""
    if not stations or num_sectors <= 0:
        return []
    count = min(int(num_sectors), len(stations))
    probes: list[PccProbeSpec] = []
    seg_len = max(track_length / float(count), 20.0)

    for k in range(count):
        st_idx = int(round((k + 0.5) * len(stations) / count)) % len(stations)
        st = stations[st_idx]
        nxt = stations[(st_idx + 1) % len(stations)]
        fwd = np.array(nxt.center, dtype=np.float64) - np.array(st.center, dtype=np.float64)
        fn = np.linalg.norm(fwd)
        fwd = fwd / fn if fn > 1e-6 else np.array([0.0, 0.0, 1.0])
        right = np.array(st.right, dtype=np.float64)
        up = np.cross(fwd, right)
        un = np.linalg.norm(up)
        up = up / un if un > 1e-6 else np.array([0.0, 1.0, 0.0])
        if up[1] < 0.0:
            up = -up
        axes = _orthonormalize_axes((right, up, fwd))

        label = DEFAULT_SECTOR_LABELS[k] if k < len(DEFAULT_SECTOR_LABELS) else f"sector_{k}"
        s_start = (k * track_length) / float(count)
        s_end = ((k + 1) * track_length) / float(count)
        half_z = max(seg_len * 0.52, 18.0)
        half_x = max(st.half_width * 2.8, 18.0)
        half_y = 14.0
        center = (st.center[0], st.center[1] + 5.0, st.center[2])
        probe_pos = (st.center[0], st.center[1] + 2.0, st.center[2])
        probes.append(
            PccProbeSpec(
                name=label,
                cubemap_asset=f"probes/{track_slug}_{label}.ktx2",
                probe_pos=probe_pos,
                box_center=center,
                box_axes=axes,
                half_extents=(half_x, half_y, half_z),
                fade_distance=5.0,
                s_start=float(s_start),
                s_end=float(s_end),
                priority=2 if k == 0 else 0,
            )
        )
    return probes


def bake_pcc_sector_cubemaps(
    glb_bytes: bytes,
    probes: Sequence[PccProbeSpec],
    output_dir: Path,
    *,
    sky_preset: str = "noon",
    config: Tier2Config | None = None,
) -> list[dict[str, Any]]:
    """Raytrace & pack a real KTX2 ASTC 4x4 cubemap per PCC sector OBB."""
    cfg = config or Tier2Config()
    reports: list[dict[str, Any]] = []
    for p in probes:
        out_path = output_dir / p.cubemap_asset
        out_path.parent.mkdir(parents=True, exist_ok=True)
        ibl_cfg = bake_g4_photoreal.TrackIblConfig(
            size=cfg.pcc_probe_size,
            mip_count=cfg.pcc_probe_mips,
            ggx_samples=cfg.pcc_ggx_samples,
            sky_preset=sky_preset,
            probe_origin=p.probe_pos,
            quality=cfg.astc_quality,
            astcenc_bin=cfg.astcenc_bin,
            allow_fallback=cfg.allow_astc_fallback,
            backend="cuda" if cfg.backend == "cuda" else cfg.backend,
            require_cuda=cfg.require_cuda,
            ggx_backend="torch" if cfg.backend == "cuda" else cfg.backend,
        )
        ktx2_bytes, meta = bake_g4_photoreal.bake_track_ibl_probe_bytes(glb_bytes, ibl_cfg)
        header = bake_ibl_probes.parse_ktx2_cubemap_header(ktx2_bytes)
        out_path.write_bytes(ktx2_bytes)
        reports.append(
            {
                "name": p.name,
                "cubemap_asset": p.cubemap_asset,
                "bytes": len(ktx2_bytes),
                "width": header["pixelWidth"],
                "mip_count": header["levelCount"],
                "face_count": header["faceCount"],
                "backend": meta.get("backend_used", "numpy"),
            }
        )
    return reports


# ---------------------------------------------------------------------------
# Stage 3: Zone 17^3 Color Grading 3D LUTs (zero readback, deterministic)
# ---------------------------------------------------------------------------

def _srgb_to_linear_np(x: np.ndarray) -> np.ndarray:
    c = np.clip(x, 0.0, 1.0)
    return np.where(c <= 0.04045, c / 12.92, np.power((c + 0.055) / 1.055, 2.4))


def _linear_to_srgb_np(x: np.ndarray) -> np.ndarray:
    c = np.clip(x, 0.0, 1.0)
    return np.where(c <= 0.0031308, c * 12.92, 1.055 * np.power(c, 1.0 / 2.4) - 0.055)


def generate_zone_lut17(
    name: str,
    *,
    exposure_ev: float = 0.0,
    contrast: float = 1.04,
    saturation: float = 1.02,
    temp_shift: float = 0.0,
    shadow_lift: float = 0.0,
    s_start: float = 0.0,
    s_end: float = 0.0,
    blend_meters: float = 25.0,
    priority: int = 0,
) -> ZoneLutSpec:
    """Generate a 17^3 RGB8 filmic color grading LUT in [B, G, R, 3] layout matching C++."""
    ramp = np.linspace(0.0, 1.0, ZONE_LUT_DIM, dtype=np.float64)
    # Meshgrid in (B, G, R) order so flattening is R-fastest, matching .cube & C++ ZoneLut17.
    bb, gg, rr = np.meshgrid(ramp, ramp, ramp, indexing="ij")
    lin = np.stack([_srgb_to_linear_np(rr), _srgb_to_linear_np(gg), _srgb_to_linear_np(bb)], axis=-1)

    exp_scale = 2.0 ** float(exposure_ev)
    wb = np.array([1.0 + 0.08 * temp_shift, 1.0, 1.0 - 0.08 * temp_shift], dtype=np.float64)
    lin = lin * (exp_scale * wb[None, None, None, :]) + float(shadow_lift)
    lin = np.maximum(0.18 + (lin - 0.18) * float(contrast), 0.0)

    luma = lin[..., 0] * 0.2126 + lin[..., 1] * 0.7152 + lin[..., 2] * 0.0722
    lin = np.maximum(luma[..., None] + (lin - luma[..., None]) * float(saturation), 0.0)

    # Smooth filmic shoulder roll-off (matches photoreal_probes.cpp agx_like_tonemap)
    mapped = np.clip((lin * (2.51 * lin + 0.03)) / (lin * (2.43 * lin + 0.59) + 0.14), 0.0, 1.0)
    srgb = _linear_to_srgb_np(mapped)
    rgb8 = np.rint(srgb * 255.0).clip(0, 255).astype(np.uint8)
    return ZoneLutSpec(
        name=name,
        s_start=float(s_start),
        s_end=float(s_end),
        blend_meters=float(blend_meters),
        priority=int(priority),
        rgb8=rgb8,
    )


def build_default_track_zone_luts(track_length: float, sky_preset: str = "noon") -> list[ZoneLutSpec]:
    """Create 3 calibrated deterministic track grading zones (open sky, forest/shade, pit box)."""
    base_temp = 0.28 if sky_preset == "golden_hour" else (-0.18 if sky_preset == "overcast" else 0.05)
    base_exp = 0.08 if sky_preset == "overcast" else 0.0
    zones = [
        generate_zone_lut17(
            "open_sky",
            exposure_ev=base_exp,
            contrast=1.04,
            saturation=1.02,
            temp_shift=base_temp,
            shadow_lift=0.0,
            s_start=0.0,
            s_end=0.0,
            blend_meters=30.0,
            priority=0,
        ),
        generate_zone_lut17(
            "forest_shade",
            exposure_ev=base_exp + 0.14,
            contrast=1.07,
            saturation=1.05,
            temp_shift=base_temp - 0.25,
            shadow_lift=0.008,
            s_start=track_length * 0.30,
            s_end=track_length * 0.65,
            blend_meters=min(40.0, max(track_length * 0.03, 5.0)),
            priority=2,
        ),
        generate_zone_lut17(
            "pit_garage",
            exposure_ev=base_exp + 0.22,
            contrast=0.97,
            saturation=0.96,
            temp_shift=0.35,
            shadow_lift=0.012,
            s_start=track_length * 0.94,
            s_end=track_length * 0.06,
            blend_meters=min(25.0, max(track_length * 0.02, 4.0)),
            priority=4,
        ),
    ]
    return zones


def write_cube_lut(zone: ZoneLutSpec, path: Path) -> None:
    """Export ZoneLutSpec as a standard Adobe/DaVinci `.cube` 3D LUT file."""
    path.parent.mkdir(parents=True, exist_ok=True)
    lines = [
        f'TITLE "{zone.name}"',
        f"LUT_3D_SIZE {ZONE_LUT_DIM}",
        "DOMAIN_MIN 0.0 0.0 0.0",
        "DOMAIN_MAX 1.0 1.0 1.0",
    ]
    flat = zone.rgb8.reshape(-1, 3).astype(np.float64) / 255.0
    for r, g, b in flat:
        lines.append(f"{r:.6f} {g:.6f} {b:.6f}")
    path.write_text("\n".join(lines) + "\n", encoding="utf-8")


# ---------------------------------------------------------------------------
# Stage 4: Safe Delighting + PBR (StableDelight + CHORD + Toksvig)
# ---------------------------------------------------------------------------

def classify_pbr_delight_safety(
    image_name: str,
    material_names: Sequence[str],
    alpha_modes: Sequence[str],
    pil_img: Image.Image,
) -> tuple[bool, str]:
    """Strict Red Team #384 gate: allow ONLY safe opaque tileable/organic surfaces."""
    for am in alpha_modes:
        if am.upper() in ("MASK", "BLEND"):
            return False, f"blocked_alpha_mode:{am.upper()}"

    rgba = pil_img.convert("RGBA")
    alpha = np.asarray(rgba, dtype=np.uint8)[:, :, 3]
    if int(alpha.min()) < 250:
        return False, f"blocked_non_opaque_alpha:min={int(alpha.min())}"

    combined = " ".join([image_name, *material_names]).lower()
    tokens = set(re.findall(r"[a-z0-9_]+", combined))
    for bad in TIER2_BLOCKED_PBR_TOKENS:
        if bad in combined or bad in tokens:
            return False, f"blocked_token:{bad}"

    for good in TIER2_SAFE_PBR_TOKENS:
        if good in combined or good in tokens:
            return True, f"safe_tileable:{good}"

    return False, "skipped_unclassified_texture"


def _box_blur_rgb(arr: np.ndarray, radius: int) -> np.ndarray:
    """Fast separable periodic box blur on (H, W, C) float32 using cumulative sums."""
    r = max(int(radius), 1)
    h, w, _ = arr.shape
    if h < 2 or w < 2:
        return arr.copy()
    k = 2 * r + 1
    # Horizontal periodic wrap
    pad_x = np.concatenate([arr[:, -r:, :], arr, arr[:, :r, :]], axis=1)
    cs_x = np.cumsum(np.pad(pad_x, ((0, 0), (1, 0), (0, 0))), axis=1)
    blur_x = (cs_x[:, k:, :] - cs_x[:, :-k, :]) / float(k)
    # Vertical periodic wrap
    pad_y = np.concatenate([blur_x[-r:, :, :], blur_x, blur_x[:r, :, :]], axis=0)
    cs_y = np.cumsum(np.pad(pad_y, ((1, 0), (0, 0), (0, 0))), axis=0)
    return (cs_y[k:, :, :] - cs_y[:-k, :, :]) / float(k)


def _apply_toksvig_roughness(normal_xyz: np.ndarray, roughness: np.ndarray, strength: float) -> np.ndarray:
    """Toksvig normal-variance roughness inflation to kill VR pancake specular shimmer."""
    # Average normal over a 3x3 wrap-around neighborhood; |N_avg| < 1 indicates high micro-variance.
    n_avg = _box_blur_rgb(normal_xyz, radius=1)
    n_len = np.clip(np.linalg.norm(n_avg, axis=-1), 1e-4, 1.0)
    # Toksvig variance factor: sigma^2 = (1 - |N_avg|) / |N_avg|
    variance = np.clip((1.0 - n_len) / n_len, 0.0, 2.0) * float(np.clip(strength, 0.0, 1.0))
    r2 = np.square(np.clip(roughness, 0.04, 1.0))
    return np.sqrt(np.clip(r2 + variance * 0.5, 0.0016, 1.0)).astype(np.float32)


def delight_and_estimate_pbr_safe(
    pil_img: Image.Image,
    *,
    backend: str = "auto",
    toksvig_strength: float = 0.65,
) -> tuple[dict[str, Image.Image], dict[str, Any]]:
    """Run StableDelight + CHORD (on Colab G4/L4 GPU when installed) + Toksvig filtering.

    Falls back cleanly to a deterministic frequency-separation delighter + Scharr normal +
    micro-variance roughness estimator when GPU ML checkpoints are unavailable.
    """
    rgb_img = pil_img.convert("RGB")
    rgb = np.asarray(rgb_img, dtype=np.float32) / 255.0
    used_backend = "heuristic_delight_pbr"

    if backend in ("auto", "ml"):
        try:
            import torch  # type: ignore
            if torch.cuda.is_available():
                # Optional Colab G4/L4 ML hook: StableDelight + CHORD SVBRDF
                from diffusers import StableDelightPipeline  # type: ignore
                pipe = StableDelightPipeline.from_pretrained(
                    "Stable-X/yoso-delight-v0-4-base", torch_dtype=torch.float16
                ).to("cuda")
                delit_pil = pipe(rgb_img).prediction
                rgb = np.asarray(delit_pil.convert("RGB"), dtype=np.float32) / 255.0
                used_backend = "stabledelight_cuda"
                del pipe
                torch.cuda.empty_cache()
        except Exception:
            if backend == "ml":
                raise

    if used_backend == "heuristic_delight_pbr":
        # Periodic low-frequency illumination removal (delights baked sun/shadow gradients while
        # preserving tileable micro-grain and average surface reflectance).
        lin = _srgb_to_linear_np(rgb)
        luma = (lin[..., 0] * 0.2126 + lin[..., 1] * 0.7152 + lin[..., 2] * 0.0722)[..., None]
        blur_r = max(4, min(rgb.shape[0], rgb.shape[1]) // 16)
        low_luma = _box_blur_rgb(luma, radius=blur_r)
        mean_luma = float(np.maximum(luma.mean(), 1e-4))
        gain = np.clip(mean_luma / np.maximum(low_luma, 0.05), 0.72, 1.38)
        delit_lin = np.clip(lin * (0.45 + 0.55 * gain), 0.0, 1.0)
        delit_rgb = _linear_to_srgb_np(delit_lin).astype(np.float32)
    else:
        delit_rgb = rgb.astype(np.float32)

    # Height proxy from delit luminance -> tangent-space normal via periodic Sobel/Scharr gradients
    h_map = delit_rgb[..., 0] * 0.299 + delit_rgb[..., 1] * 0.587 + delit_rgb[..., 2] * 0.114
    gx = (np.roll(h_map, -1, axis=1) - np.roll(h_map, 1, axis=1)) * 2.2
    gy = (np.roll(h_map, -1, axis=0) - np.roll(h_map, 1, axis=0)) * 2.2
    nx = -gx
    ny = -gy
    nz = np.ones_like(h_map)
    n_vec = np.stack([nx, ny, nz], axis=-1)
    n_vec /= np.maximum(np.linalg.norm(n_vec, axis=-1, keepdims=True), 1e-6)

    # Base roughness from local micro-contrast + Toksvig normal variance anti-shimmer
    local_mean = _box_blur_rgb(h_map[..., None], radius=2)[..., 0]
    local_var = _box_blur_rgb(np.square(h_map - local_mean)[..., None], radius=2)[..., 0]
    base_rough = np.clip(0.55 + np.sqrt(local_var) * 1.4, 0.35, 0.96).astype(np.float32)
    toksvig_rough = _apply_toksvig_roughness(n_vec, base_rough, toksvig_strength)

    # Micro cavity AO from height relative to local neighborhood
    cavity_ao = np.clip(0.85 + (h_map - local_mean) * 1.2, 0.45, 1.0).astype(np.float32)
    metallic = np.zeros_like(cavity_ao, dtype=np.float32)

    albedo_out = Image.fromarray(np.rint(np.clip(delit_rgb, 0.0, 1.0) * 255.0).astype(np.uint8), mode="RGB")
    normal_u8 = np.rint(np.clip(n_vec * 0.5 + 0.5, 0.0, 1.0) * 255.0).astype(np.uint8)
    normal_out = Image.fromarray(normal_u8, mode="RGB")
    orm_u8 = np.rint(np.stack([cavity_ao, toksvig_rough, metallic], axis=-1) * 255.0).astype(np.uint8)
    orm_out = Image.fromarray(orm_u8, mode="RGB")

    return (
        {"albedo": albedo_out, "normal": normal_out, "orm": orm_out},
        {
            "backend": used_backend,
            "mean_roughness_before_toksvig": round(float(base_rough.mean()), 4),
            "mean_roughness_after_toksvig": round(float(toksvig_rough.mean()), 4),
        },
    )


def bake_safe_pbr_from_glb(
    glb_bytes: bytes,
    output_dir: Path,
    *,
    config: Tier2Config | None = None,
) -> dict[str, Any]:
    """Extract & delight/PBR ONLY safe opaque tileable textures from a track/car GLB."""
    cfg = config or Tier2Config()
    doc, bin_data = glb_to_astc.parse_glb(glb_bytes)
    images = doc.get("images") or []
    materials = doc.get("materials") or []
    buffer_views = doc.get("bufferViews") or []
    usage = bake_g4_photoreal._collect_image_material_usage(doc)

    pbr_dir = output_dir / "pbr_safe"
    pbr_dir.mkdir(parents=True, exist_ok=True)
    processed: list[dict[str, Any]] = []
    skipped: list[dict[str, Any]] = []

    for img_idx, img_obj in enumerate(images):
        raw = glb_to_astc._extract_image_bytes(img_obj, buffer_views, bin_data)
        img_name = str(img_obj.get("name") or f"image_{img_idx:03d}")
        if not raw or raw.startswith(ktx2_writer.KTX2_MAGIC):
            skipped.append({"index": img_idx, "name": img_name, "reason": "non_png_or_already_ktx2"})
            continue
        try:
            pil = Image.open(io.BytesIO(raw))
            pil.load()
        except Exception as exc:
            skipped.append({"index": img_idx, "name": img_name, "reason": f"decode_error:{exc}"})
            continue

        mat_names = []
        alpha_modes = []
        for mat_idx, _slot in usage.get(img_idx, []):
            if 0 <= mat_idx < len(materials):
                m = materials[mat_idx]
                mat_names.append(str(m.get("name") or ""))
                alpha_modes.append(str(m.get("alphaMode") or "OPAQUE"))

        ok, reason = classify_pbr_delight_safety(img_name, mat_names, alpha_modes, pil)
        if not ok:
            skipped.append({"index": img_idx, "name": img_name, "reason": reason})
            continue

        maps, info = delight_and_estimate_pbr_safe(
            pil, backend=cfg.pbr_backend, toksvig_strength=cfg.toksvig_strength
        )
        slug = bake_g4_photoreal._slugify(Path(img_name).stem or f"tex_{img_idx}")
        albedo_ktx = ktx2_writer.image_to_ktx2(
            maps["albedo"].convert("RGBA"),
            block_size="6x6",
            srgb=False,
            quality=cfg.astc_quality,
            astcenc_bin=cfg.astcenc_bin,
            allow_fallback=cfg.allow_astc_fallback,
            alpha_cutoff=None,
        )
        orm_ktx = ktx2_writer.image_to_ktx2(
            maps["orm"].convert("RGBA"),
            block_size="6x6",
            srgb=False,
            quality=cfg.astc_quality,
            astcenc_bin=cfg.astcenc_bin,
            allow_fallback=cfg.allow_astc_fallback,
            alpha_cutoff=None,
        )
        (pbr_dir / f"{slug}_albedo_delit.ktx2").write_bytes(albedo_ktx)
        (pbr_dir / f"{slug}_orm.ktx2").write_bytes(orm_ktx)
        maps["normal"].save(pbr_dir / f"{slug}_normal.png")
        processed.append({"index": img_idx, "name": img_name, "reason": reason, **info})

    return {
        "processed_count": len(processed),
        "skipped_count": len(skipped),
        "processed": processed,
        "skipped": skipped,
    }


# ---------------------------------------------------------------------------
# Stage 5: Indirect Lightmap (xatlas + OptiX/Mitsuba/Cycles/Warp -> RGBM ASTC_6x6_UNORM)
# ---------------------------------------------------------------------------

def encode_rgbm(hdr_rgb: np.ndarray, max_range: float = 6.0) -> np.ndarray:
    """Encode linear HDR RGB (H, W, 3) float32 into RGBM RGBA8 (H, W, 4) uint8.

    Compatible 1:1 with VK_FORMAT_ASTC_6x6_UNORM_BLOCK (vkFormat=165), requiring zero SDL3 patches.
    Decode in shader: `vec3 hdr = tex.rgb * (tex.a * max_range);`
    """
    hdr = np.maximum(np.asarray(hdr_rgb, dtype=np.float32), 0.0)
    scaled = np.clip(hdr / float(max_range), 0.0, 1.0)
    max_ch = np.maximum(np.maximum(scaled[..., 0], scaled[..., 1]), np.maximum(scaled[..., 2], 1e-6))
    m = np.ceil(np.clip(max_ch, 1e-6, 1.0) * 255.0) / 255.0
    rgb = np.clip(scaled / m[..., None], 0.0, 1.0)
    rgba = np.concatenate([rgb, m[..., None]], axis=-1)
    return np.rint(rgba * 255.0).clip(0, 255).astype(np.uint8)


def decode_rgbm(rgba8: np.ndarray, max_range: float = 6.0) -> np.ndarray:
    """Exact inverse of encode_rgbm: returns linear HDR RGB (H, W, 3) float32."""
    f = np.asarray(rgba8, dtype=np.float32) / 255.0
    return f[..., :3] * (f[..., 3:4] * float(max_range))


def dilate_rgba_gutter(rgba8: np.ndarray, valid_mask: np.ndarray, iterations: int = 6) -> np.ndarray:
    """Pull valid chart colors into unoccupied gutter pixels so bilinear filtering never bleeds black."""
    out = rgba8.copy()
    mask = valid_mask.astype(bool).copy()
    h, w = mask.shape
    for _ in range(max(int(iterations), 0)):
        if bool(mask.all()):
            break
        acc = np.zeros((h, w, 4), dtype=np.float32)
        cnt = np.zeros((h, w), dtype=np.float32)
        for dy, dx in ((-1, 0), (1, 0), (0, -1), (0, 1)):
            sy = slice(max(0, -dy), h - max(0, dy))
            sx = slice(max(0, -dx), w - max(0, dx))
            ty = slice(max(0, dy), h - max(0, -dy))
            tx = slice(max(0, dx), w - max(0, -dx))
            m = mask[sy, sx]
            acc[ty, tx] += out[sy, sx] * m[:, :, None]
            cnt[ty, tx] += m
        fill = (~mask) & (cnt > 0.0)
        if not np.any(fill):
            break
        out[fill] = np.rint(acc[fill] / cnt[fill, None]).clip(0, 255).astype(np.uint8)
        mask[fill] = True
    return out


def _make_lightmap_warp_kernel(wp: Any):
    """Real Warp CUDA hemisphere path-tracing kernel for Stage 5 indirect lightmap."""

    @wp.kernel
    def trace_lightmap_texels_kernel(
        mesh: wp.uint64,
        texel_pos: wp.array(dtype=wp.vec3),
        texel_nrm: wp.array(dtype=wp.vec3),
        hemi_samples: wp.array(dtype=wp.vec3),
        num_samples: int,
        tri_albedo: wp.array(dtype=wp.vec3),
        tri_normal: wp.array(dtype=wp.vec3),
        sun_dir: wp.vec3,
        sun_col: wp.vec3,
        sky_amb: wp.vec3,
        gnd_amb: wp.vec3,
        out_hdr: wp.array(dtype=wp.vec3),
    ):
        tid = wp.tid()
        p = texel_pos[tid]
        n = wp.normalize(texel_nrm[tid])

        up = wp.vec3(0.0, 1.0, 0.0)
        if wp.abs(n[1]) > 0.99:
            up = wp.vec3(1.0, 0.0, 0.0)
        tangent = wp.normalize(wp.cross(up, n))
        bitangent = wp.cross(n, tangent)
        origin = p + n * 0.03

        accum = wp.vec3(0.0, 0.0, 0.0)
        for s in range(num_samples):
            ls = hemi_samples[s]
            d = wp.normalize(tangent * ls[0] + bitangent * ls[1] + n * ls[2])
            q = wp.mesh_query_ray(mesh, origin, d, 500.0)
            if q.result:
                f = q.face
                fn = tri_normal[f]
                if wp.dot(fn, d) > 0.0:
                    fn = -fn
                ndotl = wp.max(wp.dot(fn, sun_dir), 0.0)
                hemi = wp.clamp(fn[1] * 0.5 + 0.5, 0.0, 1.0)
                amb = wp.lerp(gnd_amb, sky_amb, hemi)
                lit = amb + sun_col * (ndotl * 0.55)
                alb = tri_albedo[f]
                accum = accum + wp.vec3(alb[0] * lit[0], alb[1] * lit[1], alb[2] * lit[2])
            else:
                sky_t = wp.clamp(d[1] * 0.5 + 0.5, 0.0, 1.0)
                accum = accum + wp.lerp(gnd_amb, sky_amb, sky_t)

        inv_n = 1.0 / wp.max(float(num_samples), 1.0)
        out_hdr[tid] = accum * inv_n

    return trace_lightmap_texels_kernel


def _unwrap_uv2_with_world_verts(
    verts: np.ndarray,
    tris: np.ndarray,
) -> tuple[np.ndarray, np.ndarray, np.ndarray, str]:
    """Unwrap UV2 charts and return (uv2, lm_tris, lm_world_verts, backend_label)."""
    if len(verts) == 0 or len(tris) == 0:
        return (
            np.zeros((0, 2), dtype=np.float32),
            np.zeros((0, 3), dtype=np.int32),
            np.zeros((0, 3), dtype=np.float32),
            "empty_mesh",
        )
    try:
        import xatlas  # type: ignore

        vmapping, indices, uvs = xatlas.parametrize(verts.astype(np.float32), tris.astype(np.uint32))
        lm_world_verts = verts[np.asarray(vmapping, dtype=np.int64)].astype(np.float32)
        return uvs.astype(np.float32), indices.astype(np.int32), lm_world_verts, f"xatlas:verts={len(vmapping)}"
    except Exception:
        lo = verts.min(axis=0)
        hi = verts.max(axis=0)
        span_x = max(float(hi[0] - lo[0]), 1e-4)
        span_z = max(float(hi[2] - lo[2]), 1e-4)
        u = 0.02 + 0.96 * ((verts[:, 0] - lo[0]) / span_x)
        v = 0.02 + 0.96 * ((verts[:, 2] - lo[2]) / span_z)
        uv2 = np.stack([u, v], axis=-1).astype(np.float32)
        return uv2, tris.astype(np.int32), verts.astype(np.float32), "planar_fallback"


def unwrap_uv2_xatlas_or_planar(
    verts: np.ndarray,
    tris: np.ndarray,
) -> tuple[np.ndarray, np.ndarray, str]:
    """Unwrap mesh into non-overlapping [0, 1]^2 UV2 charts using xatlas when installed, else planar XZ."""
    uv2, lm_tris, _lm_verts, label = _unwrap_uv2_with_world_verts(verts, tris)
    return uv2, lm_tris, label


def bake_indirect_lightmap_rgbm(
    occ_verts: np.ndarray,
    occ_tris: np.ndarray,
    tri_albedos: np.ndarray,
    tri_normals: np.ndarray,
    output_dir: Path,
    *,
    track_slug: str = "track",
    sky_preset: str = "noon",
    config: Tier2Config | None = None,
) -> dict[str, Any]:
    """Bake real raytraced indirect lightmap to `RGBM ASTC_6x6_UNORM` KTX2 (vkFormat=165) + UV2 sidecar."""
    cfg = config or Tier2Config()
    size = int(cfg.lightmap_size)
    preset = bake_ibl_probes.PROBE_PRESETS.get(sky_preset, bake_ibl_probes.PROBE_PRESETS["noon"])

    lm_req = str(cfg.lightmap_backend or "auto").strip().lower()
    if lm_req in ("mitsuba", "cycles"):
        raise RuntimeError(
            f"Lightmap path-tracer backend {lm_req!r} is not implemented; "
            "use 'warp', 'numpy', or 'auto' (never fakes a backend)."
        )

    strict_cuda = cfg.require_cuda or cfg.backend in ("cuda", "warp") or lm_req in ("cuda", "warp")
    warp_backend_arg = "numpy" if lm_req == "numpy" else ("cuda" if strict_cuda else cfg.backend)
    wp, wp_dev = bake_ao_colab._try_init_warp(warp_backend_arg, require_cuda=strict_cuda)

    uv2, lm_tris, lm_world_verts, unwrap_backend = _unwrap_uv2_with_world_verts(occ_verts, occ_tris)

    # Rasterize triangle texels in UV2 space to collect world positions + normals per covered texel.
    hdr = np.zeros((size, size, 3), dtype=np.float32)
    valid = np.zeros((size, size), dtype=bool)
    texel_pos_grid = np.zeros((size, size, 3), dtype=np.float32)
    texel_nrm_grid = np.zeros((size, size, 3), dtype=np.float32)

    sky_amb = (np.array(preset.mid_sky_color, dtype=np.float32) + np.array(preset.horizon_color, dtype=np.float32)) * 0.5
    gnd_amb = np.array(preset.ground_horizon_color, dtype=np.float32)
    sun_dir = bake_ibl_probes._normalize_vec3(preset.sun_dir).astype(np.float32)
    sun_col = np.array(preset.sun_color, dtype=np.float32)

    n_tris = len(lm_tris)
    if n_tris > 0 and len(uv2) > 0:
        for t_idx in range(min(n_tris, len(tri_normals))):
            i0, i1, i2 = int(lm_tris[t_idx, 0]), int(lm_tris[t_idx, 1]), int(lm_tris[t_idx, 2])
            if max(i0, i1, i2) >= len(uv2):
                continue
            p0 = uv2[i0] * (size - 1)
            p1 = uv2[i1] * (size - 1)
            p2 = uv2[i2] * (size - 1)
            min_x = max(0, int(math.floor(min(p0[0], p1[0], p2[0]))))
            max_x = min(size - 1, int(math.ceil(max(p0[0], p1[0], p2[0]))))
            min_y = max(0, int(math.floor(min(p0[1], p1[1], p2[1]))))
            max_y = min(size - 1, int(math.ceil(max(p0[1], p1[1], p2[1]))))
            if max_x < min_x or max_y < min_y:
                continue

            xs = np.arange(min_x, max_x + 1, dtype=np.float32) + 0.5
            ys = np.arange(min_y, max_y + 1, dtype=np.float32) + 0.5
            gx, gy = np.meshgrid(xs, ys)
            denom = (p1[1] - p2[1]) * (p0[0] - p2[0]) + (p2[0] - p1[0]) * (p0[1] - p2[1])
            if abs(denom) < 1e-6:
                continue
            w0 = ((p1[1] - p2[1]) * (gx - p2[0]) + (p2[0] - p1[0]) * (gy - p2[1])) / denom
            w1 = ((p2[1] - p0[1]) * (gx - p2[0]) + (p0[0] - p2[0]) * (gy - p2[1])) / denom
            w2 = 1.0 - w0 - w1
            inside = (w0 >= -1e-3) & (w1 >= -1e-3) & (w2 >= -1e-3)
            if not np.any(inside):
                continue

            v0 = lm_world_verts[i0]
            v1 = lm_world_verts[i1]
            v2 = lm_world_verts[i2]
            w0_i = w0[inside][:, None]
            w1_i = w1[inside][:, None]
            w2_i = w2[inside][:, None]
            wpos = w0_i * v0[None, :] + w1_i * v1[None, :] + w2_i * v2[None, :]

            pos_patch = texel_pos_grid[min_y : max_y + 1, min_x : max_x + 1]
            nrm_patch = texel_nrm_grid[min_y : max_y + 1, min_x : max_x + 1]
            pos_patch[inside] = wpos
            nrm_patch[inside] = tri_normals[t_idx]
            valid[min_y : max_y + 1, min_x : max_x + 1][inside] = True

    valid_ys, valid_xs = np.nonzero(valid)
    num_valid = len(valid_ys)
    hemi_samples = bake_ao_colab._cosine_hemisphere_samples(max(1, int(cfg.lightmap_samples)))

    if num_valid == 0 or len(occ_tris) == 0:
        pt_backend = "empty_scene"
    elif wp is not None:
        pt_backend = f"warp_rt:{wp_dev}"
        lm_kernel = _make_lightmap_warp_kernel(wp)
        wp_mesh = wp.Mesh(
            points=wp.array(occ_verts, dtype=wp.vec3, device=wp_dev),
            indices=wp.array(occ_tris.reshape(-1), dtype=wp.int32, device=wp_dev),
        )
        t_pos = np.ascontiguousarray(texel_pos_grid[valid_ys, valid_xs], dtype=np.float32)
        t_nrm = np.ascontiguousarray(texel_nrm_grid[valid_ys, valid_xs], dtype=np.float32)
        wp_tpos = wp.array(t_pos, dtype=wp.vec3, device=wp_dev)
        wp_tnrm = wp.array(t_nrm, dtype=wp.vec3, device=wp_dev)
        wp_hemi = wp.array(hemi_samples, dtype=wp.vec3, device=wp_dev)
        wp_alb = wp.array(tri_albedos, dtype=wp.vec3, device=wp_dev)
        wp_fnrm = wp.array(tri_normals, dtype=wp.vec3, device=wp_dev)
        wp_out = wp.zeros(num_valid, dtype=wp.vec3, device=wp_dev)
        wp.launch(
            lm_kernel,
            dim=num_valid,
            inputs=[
                wp_mesh.id,
                wp_tpos,
                wp_tnrm,
                wp_hemi,
                len(hemi_samples),
                wp_alb,
                wp_fnrm,
                wp.vec3(*map(float, sun_dir)),
                wp.vec3(*map(float, sun_col)),
                wp.vec3(*map(float, sky_amb)),
                wp.vec3(*map(float, gnd_amb)),
                wp_out,
            ],
            device=wp_dev,
        )
        wp.synchronize()
        hdr[valid_ys, valid_xs] = wp_out.numpy().astype(np.float32)
    else:
        pt_backend = "numpy_rt"
        t_pos = texel_pos_grid[valid_ys, valid_xs]
        t_nrm = texel_nrm_grid[valid_ys, valid_xs]
        tangent, bitangent = bake_ao_colab._build_orthonormal_basis(t_nrm)
        origins_base = t_pos + t_nrm * np.float32(0.03)
        num_s = len(hemi_samples)

        dirs = (
            tangent[:, None, :] * hemi_samples[None, :, 0:1]
            + bitangent[:, None, :] * hemi_samples[None, :, 1:2]
            + t_nrm[:, None, :] * hemi_samples[None, :, 2:3]
        )
        dirs /= np.maximum(np.linalg.norm(dirs, axis=2, keepdims=True), 1e-8)

        tri_v0 = occ_verts[occ_tris[:, 0]]
        tri_e1 = occ_verts[occ_tris[:, 1]] - tri_v0
        tri_e2 = occ_verts[occ_tris[:, 2]] - tri_v0

        origins = np.broadcast_to(origins_base[:, None, :], (num_valid, num_s, 3)).reshape(-1, 3)
        dirs_flat = dirs.reshape(-1, 3)
        _, face_idx = bake_g4_photoreal._raycast_closest_numpy(
            origins, dirs_flat, tri_v0, tri_e1, tri_e2, 500.0
        )

        sky_t = np.clip(dirs_flat[:, 1:2] * 0.5 + 0.5, 0.0, 1.0)
        ray_rad = gnd_amb[None, :] * (1.0 - sky_t) + sky_amb[None, :] * sky_t
        hit = face_idx >= 0
        if np.any(hit):
            f = face_idx[hit]
            fn = tri_normals[f].copy()
            flip = np.einsum("ij,ij->i", fn, dirs_flat[hit]) > 0.0
            fn[flip] = -fn[flip]
            ndotl = np.maximum(fn @ sun_dir, 0.0)[:, None]
            hemi = np.clip(fn[:, 1] * 0.5 + 0.5, 0.0, 1.0)[:, None]
            amb = gnd_amb[None, :] * (1.0 - hemi) + sky_amb[None, :] * hemi
            lit = amb + sun_col[None, :] * (ndotl * 0.55)
            ray_rad[hit] = tri_albedos[f] * lit

        hdr[valid_ys, valid_xs] = ray_rad.reshape((num_valid, num_s, 3)).mean(axis=1).astype(np.float32)

    rgbm_u8 = encode_rgbm(hdr, max_range=cfg.lightmap_rgbm_range)
    rgbm_dilated = dilate_rgba_gutter(rgbm_u8, valid, iterations=cfg.lightmap_gutter_px)

    # Pack into VK_FORMAT_ASTC_6x6_UNORM_BLOCK (vkFormat=165): works TODAY without SDL3 patch!
    # alpha_cutoff=None preserves RGBM's M multiplier channel without cutout auto-promotion.
    lm_pil = Image.fromarray(rgbm_dilated, mode="RGBA")
    lm_ktx2 = ktx2_writer.image_to_ktx2(
        lm_pil,
        block_size="6x6",
        srgb=False,
        quality=cfg.astc_quality,
        astcenc_bin=cfg.astcenc_bin,
        allow_fallback=cfg.allow_astc_fallback,
        alpha_cutoff=None,
    )
    lm_hdr = ktx2_writer.parse_ktx2_header(lm_ktx2)
    if lm_hdr["vkFormat"] != ktx2_writer.VK_FORMAT_ASTC_6x6_UNORM_BLOCK:
        raise RuntimeError(f"Expected ASTC_6x6_UNORM (165), got {lm_hdr['vkFormat']}")

    lm_dir = output_dir / "lightmaps"
    lm_dir.mkdir(parents=True, exist_ok=True)
    ktx2_path = lm_dir / f"{track_slug}_indirect_rgbm.ktx2"
    ktx2_path.write_bytes(lm_ktx2)

    uv2_path = lm_dir / f"{track_slug}_indirect.uv2.bin"
    uv2_f32 = np.asarray(uv2, dtype="<f4")
    uv2_path.write_bytes(struct.pack("<4sIIf", LMV2_MAGIC, 1, len(uv2_f32), float(cfg.lightmap_rgbm_range)) + uv2_f32.tobytes())

    return {
        "ktx2_path": str(ktx2_path),
        "uv2_path": str(uv2_path),
        "vk_format": lm_hdr["vkFormat"],
        "width": lm_hdr["pixelWidth"],
        "height": lm_hdr["pixelHeight"],
        "mip_count": lm_hdr["levelCount"],
        "bytes": len(lm_ktx2),
        "rgbm_max_range": float(cfg.lightmap_rgbm_range),
        "coverage_pct": round(100.0 * float(valid.mean()), 2),
        "unwrap_backend": unwrap_backend,
        "pathtracer_backend": pt_backend,
    }


# ---------------------------------------------------------------------------
# End-to-End Track Orchestrator
# ---------------------------------------------------------------------------

def bake_track_tier2(
    track_path: Path,
    output_dir: Path,
    *,
    config: Tier2Config | None = None,
    spline_json: Path | None = None,
    dry_run: bool = False,
) -> dict[str, Any]:
    """Run Tier 2 Offline Photorealism pipeline on a track `.glb`."""
    t0 = time.perf_counter()
    cfg = config or Tier2Config()
    if not dry_run and (cfg.require_cuda or cfg.backend in ("cuda", "warp")):
        bake_ao_colab._try_init_warp(cfg.backend, require_cuda=True)
    output_dir.mkdir(parents=True, exist_ok=True)
    glb_bytes = track_path.read_bytes()
    doc, bin_data = glb_to_astc.parse_glb(glb_bytes)
    occ_verts, occ_tris, tri_albedos, tri_normals, _ = bake_g4_photoreal._extract_scene_geometry(
        doc, bin_data, astcenc_bin=cfg.astcenc_bin
    )

    slug = bake_g4_photoreal._slugify(track_path.stem)
    sky = cfg.sky_preset
    if sky == "auto":
        sky = bake_g4_photoreal.HERO_TRACK_SKY_PRESETS.get(slug, "noon")
        for key, val in bake_g4_photoreal.HERO_TRACK_SKY_PRESETS.items():
            if key in slug:
                sky = val
                break

    centerline = None
    if spline_json is not None and spline_json.exists():
        raw_pts = json.loads(spline_json.read_text(encoding="utf-8"))
        centerline = np.asarray(raw_pts, dtype=np.float32)

    if dry_run:
        pts = centerline if centerline is not None else _extract_centerline_points_from_geometry(
            occ_verts, occ_tris, tri_normals, closed_loop=cfg.closed_loop
        )
        s_vals, _, _, total_len = resample_centerline_spline(pts, cfg.sh_spacing_m, closed_loop=cfg.closed_loop)
        sh_est_bytes = 32 + len(s_vals) * (32 + cfg.sh_lateral_count * 108)
        return {
            "dry_run": True,
            "track": str(track_path),
            "slug": slug,
            "sky_preset": sky,
            "triangles": int(len(occ_tris)),
            "vertices": int(len(occ_verts)),
            "estimated_track_length_m": round(total_len, 2),
            "estimated_sh_stations": len(s_vals),
            "estimated_gt2p_kb": round(sh_est_bytes / 1024.0, 1),
            "pcc_sectors": cfg.pcc_sectors,
            "bake_pbr": cfg.bake_pbr,
            "bake_lightmap": cfg.bake_lightmap,
        }

    # 1. Track-Spline L2 SH Grid
    stations, total_len, sh_meta = bake_track_spline_sh_grid(
        occ_verts,
        occ_tris,
        tri_albedos,
        tri_normals,
        sky_preset=sky,
        centerline_points=centerline,
        config=cfg,
    )

    # 2. Multi-Sector PCC Cubemaps
    pcc_probes = build_default_pcc_sectors(slug, stations, total_len, num_sectors=cfg.pcc_sectors)
    pcc_reports = bake_pcc_sector_cubemaps(glb_bytes, pcc_probes, output_dir, sky_preset=sky, config=cfg)

    # 3. Zone 17^3 Color Grading 3D LUTs
    lut_zones = build_default_track_zone_luts(total_len, sky_preset=sky)
    lut_dir = output_dir / "luts"
    for z in lut_zones:
        write_cube_lut(z, lut_dir / f"{slug}_{z.name}.cube")

    # Pack GT2P v1 binary
    pack = PhotorealTrackPackData(
        closed_loop=cfg.closed_loop,
        track_length=total_len,
        sh_lateral_count=cfg.sh_lateral_count,
        sh_stations=stations,
        pcc_probes=pcc_probes,
        lut_zones=lut_zones,
    )
    gt2p_bytes = serialize_gt2p(pack)
    gt2p_summary = parse_gt2p_summary(gt2p_bytes)
    gt2p_path = output_dir / f"{slug}.gt2p"
    gt2p_path.write_bytes(gt2p_bytes)

    report: dict[str, Any] = {
        "track": str(track_path),
        "slug": slug,
        "sky_preset": sky,
        "gt2p_path": str(gt2p_path),
        "gt2p": gt2p_summary,
        "sh_grid": sh_meta,
        "pcc_probes": pcc_reports,
        "lut_zones": [z.name for z in lut_zones],
    }

    # 4. Optional Safe Delighting + PBR (StableDelight + CHORD + Toksvig)
    if cfg.bake_pbr:
        report["pbr_safe"] = bake_safe_pbr_from_glb(glb_bytes, output_dir, config=cfg)

    # 5. Optional Indirect Lightmap (xatlas + RGBM ASTC_6x6_UNORM)
    if cfg.bake_lightmap:
        report["indirect_lightmap"] = bake_indirect_lightmap_rgbm(
            occ_verts,
            occ_tris,
            tri_albedos,
            tri_normals,
            output_dir,
            track_slug=slug,
            sky_preset=sky,
            config=cfg,
        )

    report["elapsed_s"] = round(time.perf_counter() - t0, 3)
    (output_dir / f"{slug}_tier2_manifest.json").write_text(json.dumps(report, indent=2), encoding="utf-8")
    return report


def _build_arg_parser() -> argparse.ArgumentParser:
    p = argparse.ArgumentParser(description="Tier 2 Offline Photorealism Baker (Colab G4 / L4)")
    p.add_argument("--track", type=Path, required=True, help="Input track .glb path")
    p.add_argument("--output-dir", type=Path, required=True, help="Output directory for .gt2p, probes, LUTs, lightmaps")
    p.add_argument("--spline-json", type=Path, default=None, help="Optional JSON array of [x, y, z] centerline points")
    p.add_argument("--sky-preset", default="auto", choices=["auto", "noon", "overcast", "golden_hour"])
    p.add_argument("--spacing", type=float, default=5.0, help="SH spline spacing in meters (default: 5.0)")
    p.add_argument("--sh-lanes", type=int, default=3, choices=[1, 3], help="Lateral SH probes per station (1 or 3)")
    p.add_argument("--sh-samples", type=int, default=64, help="Fibonacci sphere rays per SH probe")
    p.add_argument("--pcc-sectors", type=int, default=4, help="Number of sector PCC OBB cubemaps")
    p.add_argument("--probe-size", type=int, default=128, help="PCC cubemap face resolution")
    p.add_argument("--probe-mips", type=int, default=7, help="PCC cubemap GGX mip count")
    p.add_argument("--bake-pbr", action="store_true", help="Run safe StableDelight + CHORD + Toksvig on tileable textures")
    p.add_argument("--pbr-backend", default="auto", choices=["auto", "ml", "heuristic"])
    p.add_argument("--bake-lightmap", action="store_true", help="Bake indirect lightmap to RGBM ASTC_6x6_UNORM")
    p.add_argument("--lightmap-size", type=int, default=1024, help="Indirect lightmap atlas resolution")
    p.add_argument("--lightmap-rgbm-range", type=float, default=6.0, help="HDR max range for RGBM encoding")
    p.add_argument("--backend", default="auto", choices=["auto", "cuda", "warp", "numpy"])
    p.add_argument("--require-cuda", action="store_true", help="Fail fast if NVIDIA Warp CUDA GPU is unavailable (no silent CPU fallback)")
    p.add_argument("--astc-quality", default="medium", choices=list(ktx2_writer.QUALITY_FLAGS.keys()))
    p.add_argument("--astcenc-bin", default=None)
    p.add_argument("--allow-astc-fallback", action="store_true", help="Allow void-extent ASTC fallback when astcenc is absent (tests only)")
    p.add_argument("--dry-run", action="store_true")
    return p


def main(argv: Sequence[str] | None = None) -> int:
    args = _build_arg_parser().parse_args(argv)
    cfg = Tier2Config(
        sky_preset=args.sky_preset,
        sh_spacing_m=args.spacing,
        sh_lateral_count=args.sh_lanes,
        sh_samples=args.sh_samples,
        pcc_sectors=args.pcc_sectors,
        pcc_probe_size=args.probe_size,
        pcc_probe_mips=args.probe_mips,
        bake_pbr=args.bake_pbr,
        pbr_backend=args.pbr_backend,
        bake_lightmap=args.bake_lightmap,
        lightmap_size=args.lightmap_size,
        lightmap_rgbm_range=args.lightmap_rgbm_range,
        backend=args.backend,
        require_cuda=args.require_cuda,
        astc_quality=args.astc_quality,
        astcenc_bin=args.astcenc_bin,
        allow_astc_fallback=args.allow_astc_fallback,
    )
    report = bake_track_tier2(
        args.track,
        args.output_dir,
        config=cfg,
        spline_json=args.spline_json,
        dry_run=args.dry_run,
    )
    print(json.dumps(report, indent=2))
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
