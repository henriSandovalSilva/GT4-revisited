#!/usr/bin/env python3
"""Offline GPU/CPU vertex ambient occlusion and road sky-visibility baker for glTF 2.0 (.glb).

Designed for Google Colab GPUs via NVIDIA Warp (`warp-lang`), with a deterministic
NumPy/CPU fallback for local verification and unit tests.

Key design guarantees (aligned with gt3r/gt4r native GLB loaders):
  - Pure hemispheric skylight AO + neutral ground bounce (zero directional sunlight,
    keeping dynamic sun angle and time-of-day lighting free in GT4).
  - Writes `COLOR_0` as `VEC3` (`FLOAT`, 12 bytes/vertex), which multiplies only RGB in
    `engine/gt3r/src/formats/model/gltf.cpp` and `src/gt4r/formats/course/gltf_course.cpp`
    while preserving material `baseColorFactor[3]` alpha/transparency untouched.
  - Zero runtime GPU cost on Quest 3 (0.00 ms).
  - Optional `--sky-vis-col` mode bakes upper-hemisphere sky/ceiling visibility into
    `COL_*` drivable road meshes so cars and cockpits darken realistically under bridges,
    tunnels, and grandstands.

Examples:
    # Track with AO + COL_* bridge/tunnel sky visibility on Colab GPU
    python tools/remaster_colab/bake_ao_colab.py spa.glb -o spa_ao.glb --sky-vis-col

    # Car chassis/interior AO bake
    python tools/remaster_colab/bake_ao_colab.py renault_f1_team_r26.glb -o renault_ao.glb --max-distance 4.0
"""

from __future__ import annotations

import argparse
from dataclasses import dataclass
import math
from pathlib import Path
import re
import sys
from typing import Any

import numpy as np

TOOL_DIR = Path(__file__).resolve().parent
if str(TOOL_DIR) not in sys.path:
    sys.path.insert(0, str(TOOL_DIR))

import glb_to_astc  # noqa: E402

GLTF_COMPONENT_BYTE_SIZE = {
    5120: 1,  # BYTE
    5121: 1,  # UNSIGNED_BYTE
    5122: 2,  # SHORT
    5123: 2,  # UNSIGNED_SHORT
    5125: 4,  # UNSIGNED_INT
    5126: 4,  # FLOAT
}

GLTF_COMPONENT_DTYPE = {
    5120: np.int8,
    5121: np.uint8,
    5122: np.int16,
    5123: np.uint16,
    5125: np.uint32,
    5126: np.float32,
}

GLTF_TYPE_COMPS = {
    "SCALAR": 1,
    "VEC2": 2,
    "VEC3": 3,
    "VEC4": 4,
    "MAT2": 4,
    "MAT3": 9,
    "MAT4": 16,
}

NON_OCCLUDER_PREFIXES = ("SKY_", "COL_", "WALL_", "START_", "CP_", "AI_LINE")
NON_VISUAL_PREFIXES = ("SKY_", "WALL_", "START_", "CP_", "AI_LINE")

NON_OCCLUDER_DECAL_TOKENS = (
    "decal",
    "skid",
    "groove",
    "overlay",
    "shadow_plane",
    "shadowplane",
    "blob_shadow",
    "marking",
    "road_line",
    "roadline",
    "track_line",
    "trackline",
    "paint_line",
    "sticker",
    "badge",
)

INTERIOR_NODE_TOKENS = (
    "interior",
    "cockpit",
    "steering_wheel",
    "steering",
    "dashboard",
    "dash",
    "cabin",
    "console",
)

_LOD_TOKEN_RE = re.compile(r"(?:^|[^a-z0-9])lod[_-]?([0-9]+)(?:$|[^a-z0-9])", re.IGNORECASE)


@dataclass
class BakeConfig:
    num_samples: int = 64
    max_distance: float = 25.0
    ray_bias: float = 0.02
    ground_bounce: float = 0.35
    ao_min: float = 0.45
    interior_ao_min: float = 0.60
    ao_power: float = 1.0
    srgb_encode: bool = True
    sky_vis_col: bool = False
    col_height_offset: float = 0.35
    col_sky_min: float = 0.12
    backend: str = "auto"  # "auto" | "cuda" | "warp" | "numpy"
    require_cuda: bool = False


@dataclass
class BakeStats:
    backend_used: str = "numpy"
    occluder_triangles: int = 0
    baked_visual_primitives: int = 0
    baked_visual_vertices: int = 0
    baked_col_primitives: int = 0
    baked_col_vertices: int = 0
    mean_ao: float = 1.0
    mean_col_sky_vis: float = 1.0


def _align_up(value: int, alignment: int) -> int:
    return (value + alignment - 1) & ~(alignment - 1)


def _node_local_matrix(node: dict[str, Any]) -> np.ndarray:
    """Compute a glTF node's 4x4 column-major transform as a row-vector-ready numpy matrix (M @ p)."""
    if "matrix" in node:
        # glTF stores 4x4 matrices in column-major order.
        return np.array(node["matrix"], dtype=np.float64).reshape((4, 4), order="F")

    t = np.array(node.get("translation", [0.0, 0.0, 0.0]), dtype=np.float64)
    q = np.array(node.get("rotation", [0.0, 0.0, 0.0, 1.0]), dtype=np.float64)
    s = np.array(node.get("scale", [1.0, 1.0, 1.0]), dtype=np.float64)

    x, y, z, w = q
    norm = math.sqrt(x * x + y * y + z * z + w * w)
    if norm > 1e-12:
        x /= norm
        y /= norm
        z /= norm
        w /= norm

    rot = np.array(
        [
            [1.0 - 2.0 * (y * y + z * z), 2.0 * (x * y - z * w), 2.0 * (x * z + y * w), 0.0],
            [2.0 * (x * y + z * w), 1.0 - 2.0 * (x * x + z * z), 2.0 * (y * z - x * w), 0.0],
            [2.0 * (x * z - y * w), 2.0 * (y * z + x * w), 1.0 - 2.0 * (x * x + y * y), 0.0],
            [0.0, 0.0, 0.0, 1.0],
        ],
        dtype=np.float64,
    )
    scale_m = np.diag([s[0], s[1], s[2], 1.0])
    trans_m = np.eye(4, dtype=np.float64)
    trans_m[:3, 3] = t
    return trans_m @ rot @ scale_m


def _collect_node_world_matrices(doc: dict[str, Any]) -> list[tuple[int, str, np.ndarray]]:
    """Traverse active scene graph and return (node_idx, node_name, world_mat4x4) for all visited nodes."""
    nodes = doc.get("nodes") or []
    scenes = doc.get("scenes") or []
    if not nodes:
        return []

    if scenes:
        scene_idx = int(doc.get("scene", 0))
        scene_idx = max(0, min(scene_idx, len(scenes) - 1))
        roots = [int(i) for i in (scenes[scene_idx].get("nodes") or [])]
    else:
        children_set: set[int] = set()
        for n in nodes:
            for c in n.get("children") or []:
                children_set.add(int(c))
        roots = [i for i in range(len(nodes)) if i not in children_set]

    result: list[tuple[int, str, np.ndarray]] = []
    visited: set[int] = set()

    def walk(idx: int, parent: np.ndarray) -> None:
        if idx < 0 or idx >= len(nodes) or idx in visited:
            return
        visited.add(idx)
        node = nodes[idx]
        world = parent @ _node_local_matrix(node)
        result.append((idx, str(node.get("name", "")), world))
        for child in node.get("children") or []:
            walk(int(child), world)

    identity = np.eye(4, dtype=np.float64)
    for root in roots:
        walk(root, identity)
    return result


def _parse_lod_from_name(name: str) -> int | None:
    """Extract numeric LOD index (0, 1, 2, ...) from a node name, or None if unspecified."""
    if not name:
        return None
    m = _LOD_TOKEN_RE.search(name)
    if m is not None:
        return int(m.group(1))
    return None


def _collect_node_lod_groups(doc: dict[str, Any]) -> dict[int, int]:
    """Map every visited node index to its inherited LOD group (0 = LOD0/default, 1 = LOD1, 2 = LOD2, ...)."""
    nodes = doc.get("nodes") or []
    scenes = doc.get("scenes") or []
    if not nodes:
        return {}

    if scenes:
        scene_idx = int(doc.get("scene", 0))
        scene_idx = max(0, min(scene_idx, len(scenes) - 1))
        roots = [int(i) for i in (scenes[scene_idx].get("nodes") or [])]
    else:
        children_set: set[int] = set()
        for n in nodes:
            for c in n.get("children") or []:
                children_set.add(int(c))
        roots = [i for i in range(len(nodes)) if i not in children_set]

    lod_map: dict[int, int] = {}

    def walk(idx: int, parent_lod: int) -> None:
        if idx < 0 or idx >= len(nodes) or idx in lod_map:
            return
        node = nodes[idx]
        own_lod = _parse_lod_from_name(str(node.get("name", "")))
        cur_lod = own_lod if own_lod is not None else parent_lod
        lod_map[idx] = cur_lod
        for child in node.get("children") or []:
            walk(int(child), cur_lod)

    for root in roots:
        walk(root, 0)
    return lod_map


def _is_interior_target(node_name: str, doc: dict[str, Any], prim: dict[str, Any]) -> bool:
    """Return True if node or material represents a car cockpit/interior/steering wheel."""
    parts = [node_name.lower()]
    materials = doc.get("materials") or []
    mat_idx = prim.get("material")
    if mat_idx is not None and 0 <= int(mat_idx) < len(materials):
        parts.append(str(materials[int(mat_idx)].get("name", "")).lower())
    combined = " ".join(parts)
    return any(tok in combined for tok in INTERIOR_NODE_TOKENS)


def _read_accessor(doc: dict[str, Any], bin_data: bytes | bytearray, acc_idx: int) -> np.ndarray:
    """Decode a glTF accessor into a contiguous float32 or uint32 NumPy array."""
    acc = doc["accessors"][acc_idx]
    bv_idx = int(acc["bufferView"])
    bv = doc["bufferViews"][bv_idx]
    ctype = int(acc["componentType"])
    atype = str(acc["type"])
    count = int(acc["count"])
    normalized = bool(acc.get("normalized", False))

    comps = GLTF_TYPE_COMPS[atype]
    csize = GLTF_COMPONENT_BYTE_SIZE[ctype]
    dtype = GLTF_COMPONENT_DTYPE[ctype]

    bv_offset = int(bv.get("byteOffset", 0))
    acc_offset = int(acc.get("byteOffset", 0))
    stride = int(bv.get("byteStride", 0)) or (csize * comps)
    start = bv_offset + acc_offset

    if count == 0:
        out_shape = (0,) if comps == 1 else (0, comps)
        return np.zeros(out_shape, dtype=np.float32 if ctype == 5126 or normalized else dtype)

    elem_bytes = csize * comps
    if stride == elem_bytes:
        raw = np.frombuffer(bin_data, dtype=dtype, count=count * comps, offset=start)
        arr = raw.reshape((count, comps)) if comps > 1 else raw.copy()
    else:
        out = np.empty((count, comps), dtype=dtype)
        for i in range(count):
            off = start + i * stride
            out[i] = np.frombuffer(bin_data, dtype=dtype, count=comps, offset=off)
        arr = out[:, 0] if comps == 1 else out

    if normalized:
        arr_f = arr.astype(np.float32)
        if ctype == 5121:  # UNSIGNED_BYTE
            return arr_f / 255.0
        if ctype == 5123:  # UNSIGNED_SHORT
            return arr_f / 65535.0
        if ctype == 5120:  # BYTE
            return np.maximum(arr_f / 127.0, -1.0)
        if ctype == 5122:  # SHORT
            return np.maximum(arr_f / 32767.0, -1.0)
    return arr


def _read_primitive_indices(doc: dict[str, Any], bin_data: bytes, prim: dict[str, Any], vert_count: int) -> np.ndarray:
    if "indices" in prim:
        idx = _read_accessor(doc, bin_data, int(prim["indices"])).astype(np.int32).reshape(-1)
    else:
        idx = np.arange(vert_count, dtype=np.int32)
    tri_count = len(idx) // 3
    return idx[: tri_count * 3].reshape((tri_count, 3))


def _transform_points(points: np.ndarray, world: np.ndarray) -> np.ndarray:
    m3 = world[:3, :3].astype(np.float64)
    t3 = world[:3, 3].astype(np.float64)
    return (points.astype(np.float64) @ m3.T + t3).astype(np.float32)


def _transform_normals(normals: np.ndarray, world: np.ndarray) -> np.ndarray:
    m3 = world[:3, :3].astype(np.float64)
    det = float(np.linalg.det(m3))
    if abs(det) > 1e-12:
        nm = np.linalg.inv(m3).T
    else:
        nm = m3
    out = (normals.astype(np.float64) @ nm.T).astype(np.float32)
    lengths = np.linalg.norm(out, axis=1, keepdims=True)
    safe = lengths > 1e-6
    out = np.where(safe, out / np.where(safe, lengths, 1.0), np.array([0.0, 1.0, 0.0], dtype=np.float32))
    return out.astype(np.float32)


def _compute_smooth_normals(positions: np.ndarray, tris: np.ndarray) -> np.ndarray:
    """Compute area-weighted smooth vertex normals when a primitive lacks NORMAL."""
    normals = np.zeros_like(positions, dtype=np.float64)
    if len(tris) > 0:
        p0 = positions[tris[:, 0]].astype(np.float64)
        p1 = positions[tris[:, 1]].astype(np.float64)
        p2 = positions[tris[:, 2]].astype(np.float64)
        fn = np.cross(p1 - p0, p2 - p0)
        np.add.at(normals, tris[:, 0], fn)
        np.add.at(normals, tris[:, 1], fn)
        np.add.at(normals, tris[:, 2], fn)
    lengths = np.linalg.norm(normals, axis=1, keepdims=True)
    safe = lengths > 1e-8
    out = np.where(safe, normals / np.where(safe, lengths, 1.0), np.array([0.0, 1.0, 0.0], dtype=np.float64))
    return out.astype(np.float32)


def _cosine_hemisphere_samples(num_samples: int) -> np.ndarray:
    """Deterministic Fibonacci cosine-weighted hemisphere directions in tangent space (+Z up)."""
    n = max(1, int(num_samples))
    i = np.arange(n, dtype=np.float64)
    golden_angle = math.pi * (3.0 - math.sqrt(5.0))
    r2 = (i + 0.5) / float(n)
    r = np.sqrt(r2)
    theta = i * golden_angle
    x = r * np.cos(theta)
    y = r * np.sin(theta)
    z = np.sqrt(np.maximum(0.0, 1.0 - r2))
    return np.stack([x, y, z], axis=1).astype(np.float32)


def _upper_sky_hemisphere_samples(num_samples: int) -> np.ndarray:
    """Deterministic cosine-weighted upper sky directions in world space (+Y up)."""
    local = _cosine_hemisphere_samples(num_samples)
    # Map tangent +Z -> world +Y, clamped slightly above horizon to avoid grazing self-hits.
    dirs = np.stack([local[:, 0], np.maximum(local[:, 2], 0.08), local[:, 1]], axis=1)
    dirs /= np.linalg.norm(dirs, axis=1, keepdims=True)
    return dirs.astype(np.float32)


def _build_orthonormal_basis(normals: np.ndarray) -> tuple[np.ndarray, np.ndarray]:
    """Build tangent (T) and bitangent (B) arrays perpendicular to unit `normals`."""
    up = np.where(
        np.abs(normals[:, 1:2]) < 0.99,
        np.array([0.0, 1.0, 0.0], dtype=np.float32),
        np.array([1.0, 0.0, 0.0], dtype=np.float32),
    )
    tangent = np.cross(up, normals)
    t_len = np.linalg.norm(tangent, axis=1, keepdims=True)
    tangent = tangent / np.maximum(t_len, 1e-8)
    bitangent = np.cross(normals, tangent)
    return tangent.astype(np.float32), bitangent.astype(np.float32)


def _raycast_numpy(
    origins: np.ndarray,
    directions: np.ndarray,
    tri_v0: np.ndarray,
    tri_e1: np.ndarray,
    tri_e2: np.ndarray,
    max_distance: float,
    chunk_size: int = 4096,
) -> np.ndarray:
    """Vectorized Moller-Trumbore any-hit raycast on CPU via NumPy.

    Args:
        origins: (N, 3) float32 ray origins.
        directions: (N, 3) float32 unit ray directions.
        tri_v0, tri_e1, tri_e2: (T, 3) float32 triangle vertices/edges.
        max_distance: maximum hit distance.

    Returns:
        (N,) bool array where True means the ray hit an occluder within (0, max_distance].
    """
    num_rays = len(origins)
    num_tris = len(tri_v0)
    hits = np.zeros(num_rays, dtype=bool)
    if num_rays == 0 or num_tris == 0:
        return hits

    eps = 1e-7
    tri_chunk = 512
    for r0 in range(0, num_rays, chunk_size):
        r1 = min(num_rays, r0 + chunk_size)
        ro = origins[r0:r1]  # (R, 3)
        rd = directions[r0:r1]  # (R, 3)
        chunk_hits = np.zeros(r1 - r0, dtype=bool)

        for t0 in range(0, num_tris, tri_chunk):
            if np.all(chunk_hits):
                break
            active = ~chunk_hits
            ro_a = ro[active]  # (A, 3)
            rd_a = rd[active]  # (A, 3)

            t1 = min(num_tris, t0 + tri_chunk)
            v0 = tri_v0[t0:t1]  # (M, 3)
            e1 = tri_e1[t0:t1]  # (M, 3)
            e2 = tri_e2[t0:t1]  # (M, 3)

            # Broadcast (A, 1, 3) x (1, M, 3) -> (A, M, 3)
            pvec = np.cross(rd_a[:, None, :], e2[None, :, :])
            det = np.einsum("amk,mk->am", pvec, e1)
            valid = np.abs(det) > eps
            inv_det = np.where(valid, 1.0 / np.where(valid, det, 1.0), 0.0)

            tvec = ro_a[:, None, :] - v0[None, :, :]
            u = np.einsum("amk,amk->am", tvec, pvec) * inv_det
            valid &= (u >= 0.0) & (u <= 1.0)

            qvec = np.cross(tvec, e1[None, :, :])
            v = np.einsum("ak,amk->am", rd_a, qvec) * inv_det
            valid &= (v >= 0.0) & (u + v <= 1.0)

            t = np.einsum("mk,amk->am", e2, qvec) * inv_det
            valid &= (t > 1e-5) & (t <= max_distance)

            if np.any(valid):
                hit_any = np.any(valid, axis=1)
                active_indices = np.flatnonzero(active)
                chunk_hits[active_indices[hit_any]] = True

        hits[r0:r1] = chunk_hits
    return hits


def _try_init_warp(backend: str, *, require_cuda: bool = False) -> tuple[Any | None, str]:
    """Return (warp_module, device_str) if Warp CUDA is usable, else (None, 'numpy').

    Never silently falls back to CPU when `backend` is `'cuda'` or `'warp'` or `require_cuda=True`.
    """
    b = str(backend or "auto").strip().lower()
    if b == "numpy":
        if require_cuda:
            raise RuntimeError(
                "CUDA GPU is required (--require-cuda) but --backend numpy was explicitly requested."
            )
        return None, "numpy"

    strict_cuda = require_cuda or b in ("cuda", "warp")
    try:
        import warp as wp  # type: ignore[import-not-found]
    except Exception as exc:
        if strict_cuda:
            raise RuntimeError(
                f"NVIDIA Warp CUDA was required (backend={b!r}, require_cuda={require_cuda}) "
                f"but `warp-lang` is not installed: {exc}"
            ) from exc
        print(
            "[bake_ao_colab] WARNING: `warp-lang` not installed; falling back to NumPy CPU. "
            "Pass --require-cuda or --backend cuda to fail fast.",
            file=sys.stderr,
        )
        return None, "numpy"

    wp.init()
    if wp.is_cuda_available():
        return wp, "cuda:0"
    if strict_cuda:
        raise RuntimeError(
            f"CUDA GPU was required (backend={b!r}, require_cuda={require_cuda}) "
            "but NVIDIA Warp reports wp.is_cuda_available() == False. Refusing silent CPU fallback."
        )
    print(
        "[bake_ao_colab] WARNING: NVIDIA Warp found no CUDA GPU; falling back to NumPy CPU. "
        "Pass --require-cuda or --backend cuda to fail fast.",
        file=sys.stderr,
    )
    return None, "numpy"


def _make_warp_kernels(wp: Any):
    """Define NVIDIA Warp GPU kernels lazily so NumPy mode never requires warp-lang."""

    @wp.kernel
    def bake_ao_kernel(
        mesh_id: wp.uint64,
        positions: wp.array(dtype=wp.vec3),
        normals: wp.array(dtype=wp.vec3),
        samples: wp.array(dtype=wp.vec3),
        num_samples: int,
        ray_bias: float,
        max_distance: float,
        ground_bounce: float,
        ao_min: float,
        ao_power: float,
        srgb_encode: int,
        out_ao: wp.array(dtype=float),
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
        accum = float(0.0)
        weight_sum = float(0.0)

        for s in range(num_samples):
            ls = samples[s]
            d = wp.normalize(tangent * ls[0] + bitangent * ls[1] + n * ls[2])
            # Skylight (d.y >= 0) carries weight 1.0; ground hemisphere carries neutral bounce.
            w = ground_bounce
            if d[1] >= 0.0:
                w = 1.0
            weight_sum = weight_sum + w
            q = wp.mesh_query_ray(mesh_id, origin, d, max_distance)
            if not q.result:
                accum = accum + w

        raw_ao = accum / wp.max(weight_sum, 1e-6)
        shaped = wp.pow(wp.clamp(raw_ao, 0.0, 1.0), ao_power)
        if srgb_encode != 0:
            floor_lin = wp.pow(wp.clamp(ao_min, 0.0, 1.0), 2.2)
            ao_lin = floor_lin + (1.0 - floor_lin) * shaped
            out_ao[tid] = wp.pow(wp.clamp(ao_lin, 0.0, 1.0), 1.0 / 2.2)
        else:
            out_ao[tid] = ao_min + (1.0 - ao_min) * shaped

    @wp.kernel
    def bake_sky_vis_kernel(
        mesh_id: wp.uint64,
        positions: wp.array(dtype=wp.vec3),
        sky_samples: wp.array(dtype=wp.vec3),
        num_samples: int,
        height_offset: float,
        max_distance: float,
        sky_min: float,
        out_vis: wp.array(dtype=float),
    ):
        tid = wp.tid()
        p = positions[tid]
        origin = wp.vec3(p[0], p[1] + height_offset, p[2])
        unoccluded = float(0.0)

        for s in range(num_samples):
            d = sky_samples[s]
            q = wp.mesh_query_ray(mesh_id, origin, d, max_distance)
            if not q.result:
                unoccluded = unoccluded + 1.0

        vis = unoccluded / wp.max(float(num_samples), 1.0)
        out_vis[tid] = sky_min + (1.0 - sky_min) * wp.clamp(vis, 0.0, 1.0)

    return bake_ao_kernel, bake_sky_vis_kernel


def _bake_ao_numpy(
    positions: np.ndarray,
    normals: np.ndarray,
    tri_v0: np.ndarray,
    tri_e1: np.ndarray,
    tri_e2: np.ndarray,
    local_samples: np.ndarray,
    cfg: BakeConfig,
    *,
    ao_min_override: float | None = None,
) -> np.ndarray:
    num_verts = len(positions)
    num_samples = len(local_samples)
    if num_verts == 0:
        return np.zeros((0,), dtype=np.float32)
    if len(tri_v0) == 0:
        return np.ones((num_verts,), dtype=np.float32)

    tangent, bitangent = _build_orthonormal_basis(normals)
    origins_base = positions + normals * np.float32(cfg.ray_bias)

    # Expand to (V * S, 3)
    dirs = (
        tangent[:, None, :] * local_samples[None, :, 0:1]
        + bitangent[:, None, :] * local_samples[None, :, 1:2]
        + normals[:, None, :] * local_samples[None, :, 2:3]
    )
    dirs /= np.maximum(np.linalg.norm(dirs, axis=2, keepdims=True), 1e-8)

    origins = np.broadcast_to(origins_base[:, None, :], (num_verts, num_samples, 3)).reshape(-1, 3)
    dirs_flat = dirs.reshape(-1, 3)

    hits = _raycast_numpy(origins, dirs_flat, tri_v0, tri_e1, tri_e2, cfg.max_distance)
    hits_2d = hits.reshape((num_verts, num_samples))

    # Neutral skylight + ground bounce weights (no directional sun).
    weights = np.where(dirs[:, :, 1] >= 0.0, 1.0, float(cfg.ground_bounce)).astype(np.float32)
    unoccluded = (~hits_2d).astype(np.float32)
    raw_ao = np.sum(unoccluded * weights, axis=1) / np.maximum(np.sum(weights, axis=1), 1e-6)
    shaped = np.power(np.clip(raw_ao, 0.0, 1.0), float(cfg.ao_power))
    eff_ao_min = float(cfg.ao_min if ao_min_override is None else ao_min_override)
    if cfg.srgb_encode:
        floor_lin = float(np.clip(eff_ao_min, 0.0, 1.0)) ** 2.2
        ao_lin = floor_lin + (1.0 - floor_lin) * shaped
        return np.power(np.clip(ao_lin, 0.0, 1.0), 1.0 / 2.2).astype(np.float32)
    return (eff_ao_min + (1.0 - eff_ao_min) * shaped).astype(np.float32)


def _bake_sky_vis_numpy(
    positions: np.ndarray,
    tri_v0: np.ndarray,
    tri_e1: np.ndarray,
    tri_e2: np.ndarray,
    sky_samples: np.ndarray,
    cfg: BakeConfig,
) -> np.ndarray:
    num_verts = len(positions)
    num_samples = len(sky_samples)
    if num_verts == 0:
        return np.zeros((0,), dtype=np.float32)
    if len(tri_v0) == 0:
        return np.ones((num_verts,), dtype=np.float32)

    origins_base = positions.copy()
    origins_base[:, 1] += np.float32(cfg.col_height_offset)

    origins = np.broadcast_to(origins_base[:, None, :], (num_verts, num_samples, 3)).reshape(-1, 3)
    dirs_flat = np.broadcast_to(sky_samples[None, :, :], (num_verts, num_samples, 3)).reshape(-1, 3)

    hits = _raycast_numpy(origins, dirs_flat, tri_v0, tri_e1, tri_e2, cfg.max_distance)
    vis = np.mean((~hits).reshape((num_verts, num_samples)).astype(np.float32), axis=1)
    return (float(cfg.col_sky_min) + (1.0 - float(cfg.col_sky_min)) * np.clip(vis, 0.0, 1.0)).astype(np.float32)


def _is_material_blend(doc: dict[str, Any], prim: dict[str, Any]) -> bool:
    materials = doc.get("materials") or []
    mat_idx = prim.get("material")
    if mat_idx is None or mat_idx < 0 or mat_idx >= len(materials):
        return False
    mat = materials[mat_idx]
    return str(mat.get("alphaMode", "OPAQUE")).upper() == "BLEND"


def _is_non_occluder_primitive(doc: dict[str, Any], prim: dict[str, Any], node_name: str = "") -> bool:
    """Return True if a primitive must be excluded from the AO occluder BVH.

    Excludes BLEND (glass), MASK (trees, fences, grilles — avoids solid box shadows),
    and coplanar decals/overlays/skidmarks (avoids black self-intersection patches).
    """
    materials = doc.get("materials") or []
    mat_idx = prim.get("material")
    mat_name = ""
    if mat_idx is not None and 0 <= int(mat_idx) < len(materials):
        mat = materials[int(mat_idx)]
        alpha_mode = str(mat.get("alphaMode", "OPAQUE")).upper()
        if alpha_mode in ("BLEND", "MASK"):
            return True
        mat_name = str(mat.get("name", "")).lower()

    combined = f"{node_name.lower()} {mat_name}"
    if any(tok in combined for tok in NON_OCCLUDER_DECAL_TOKENS):
        return True
    return False


def _append_color_accessor(
    doc: dict[str, Any],
    bin_buf: bytearray,
    color: np.ndarray,
) -> int:
    """Append a VEC3 or VEC4 FLOAT COLOR_0 bufferView + accessor to the GLB and return accessor index."""
    col_f32 = np.ascontiguousarray(np.clip(color, 0.0, 1.0), dtype=np.float32)
    if col_f32.ndim != 2 or col_f32.shape[1] not in (3, 4):
        raise ValueError(f"Expected (N, 3) or (N, 4) color array, got shape {col_f32.shape}")
    atype = "VEC4" if col_f32.shape[1] == 4 else "VEC3"

    pad = _align_up(len(bin_buf), 4) - len(bin_buf)
    if pad:
        bin_buf.extend(b"\x00" * pad)

    byte_offset = len(bin_buf)
    raw = col_f32.tobytes()
    bin_buf.extend(raw)

    buffer_views = doc.setdefault("bufferViews", [])
    bv_idx = len(buffer_views)
    buffer_views.append(
        {
            "buffer": 0,
            "byteOffset": byte_offset,
            "byteLength": len(raw),
            "target": 34962,  # ARRAY_BUFFER
        }
    )

    accessors = doc.setdefault("accessors", [])
    acc_idx = len(accessors)
    acc_entry: dict[str, Any] = {
        "bufferView": bv_idx,
        "componentType": 5126,  # FLOAT
        "count": int(col_f32.shape[0]),
        "type": atype,
    }
    if col_f32.shape[0] > 0:
        acc_entry["min"] = [float(v) for v in col_f32.min(axis=0)]
        acc_entry["max"] = [float(v) for v in col_f32.max(axis=0)]
    accessors.append(acc_entry)
    return acc_idx


def _append_vec3_color_accessor(
    doc: dict[str, Any],
    bin_buf: bytearray,
    rgb: np.ndarray,
) -> int:
    """Append a VEC3 FLOAT COLOR_0 bufferView + accessor to the GLB and return accessor index."""
    if rgb.ndim != 2 or rgb.shape[1] != 3:
        raise ValueError(f"Expected (N, 3) RGB array, got shape {rgb.shape}")
    return _append_color_accessor(doc, bin_buf, rgb)


def bake_glb_bytes(glb_bytes: bytes, config: BakeConfig | None = None) -> tuple[bytes, BakeStats]:
    """Bake hemispheric skylight AO (and optional COL_* sky visibility) into COLOR_0 VEC3."""
    cfg = config or BakeConfig()
    doc, bin_data = glb_to_astc.parse_glb(glb_bytes)
    stats = BakeStats()

    meshes: list[dict[str, Any]] = doc.get("meshes") or []
    nodes: list[dict[str, Any]] = doc.get("nodes") or []
    if not meshes or not nodes:
        return glb_bytes, stats

    visited = _collect_node_world_matrices(doc)
    node_lods = _collect_node_lod_groups(doc)

    # Pass 1: Build isolated world-space occluder meshes per LOD group (LOD0, LOD1, LOD2, ...)
    # so overlapping car LOD meshes never self-occlude each other with black patches.
    occ_verts_by_lod: dict[int, list[np.ndarray]] = {}
    occ_tris_by_lod: dict[int, list[np.ndarray]] = {}
    vert_base_by_lod: dict[int, int] = {}

    for node_idx, node_name, world in visited:
        node = nodes[node_idx]
        mesh_idx = node.get("mesh")
        if mesh_idx is None:
            continue
        uname = node_name.upper()
        if any(uname.startswith(p) for p in NON_OCCLUDER_PREFIXES):
            continue
        lod_group = node_lods.get(node_idx, 0)
        mesh = meshes[int(mesh_idx)]
        for prim in mesh.get("primitives") or []:
            if int(prim.get("mode", 4)) != 4:
                continue
            attrs = prim.get("attributes") or {}
            if "POSITION" not in attrs:
                continue
            if _is_non_occluder_primitive(doc, prim, node_name):
                continue

            local_pos = _read_accessor(doc, bin_data, int(attrs["POSITION"])).astype(np.float32)
            tris = _read_primitive_indices(doc, bin_data, prim, len(local_pos))
            if len(tris) == 0:
                continue
            world_pos = _transform_points(local_pos, world)
            vbase = vert_base_by_lod.get(lod_group, 0)
            occ_verts_by_lod.setdefault(lod_group, []).append(world_pos)
            occ_tris_by_lod.setdefault(lod_group, []).append(tris + vbase)
            vert_base_by_lod[lod_group] = vbase + len(world_pos)

    occ_by_lod: dict[int, tuple[np.ndarray, np.ndarray]] = {}
    for lod_group, vlist in occ_verts_by_lod.items():
        ov = np.ascontiguousarray(np.concatenate(vlist, axis=0), dtype=np.float32)
        ot = np.ascontiguousarray(np.concatenate(occ_tris_by_lod[lod_group], axis=0), dtype=np.int32)
        occ_by_lod[lod_group] = (ov, ot)

    stats.occluder_triangles = int(sum(len(ot) for _, ot in occ_by_lod.values()))

    # Initialize raycast backend (NVIDIA Warp on Colab GPU or NumPy fallback).
    wp, wp_device = _try_init_warp(cfg.backend, require_cuda=cfg.require_cuda)
    local_samples = _cosine_hemisphere_samples(cfg.num_samples)
    sky_samples = _upper_sky_hemisphere_samples(cfg.num_samples)

    wp_meshes_by_lod: dict[int, Any] = {}
    wp_ao_kernel = None
    wp_sky_kernel = None
    wp_local_samples = None
    wp_sky_samples = None
    numpy_tris_by_lod: dict[int, tuple[np.ndarray, np.ndarray, np.ndarray]] = {}
    empty_tri_tuple = (
        np.zeros((0, 3), dtype=np.float32),
        np.zeros((0, 3), dtype=np.float32),
        np.zeros((0, 3), dtype=np.float32),
    )

    if wp is not None and stats.occluder_triangles > 0:
        stats.backend_used = f"warp:{wp_device}"
        wp_ao_kernel, wp_sky_kernel = _make_warp_kernels(wp)
        for lod_group, (ov, ot) in occ_by_lod.items():
            if len(ot) > 0:
                wp_meshes_by_lod[lod_group] = wp.Mesh(
                    points=wp.array(ov, dtype=wp.vec3, device=wp_device),
                    indices=wp.array(ot.reshape(-1), dtype=wp.int32, device=wp_device),
                )
        wp_local_samples = wp.array(local_samples, dtype=wp.vec3, device=wp_device)
        wp_sky_samples = wp.array(sky_samples, dtype=wp.vec3, device=wp_device)
    else:
        stats.backend_used = "numpy"
        for lod_group, (ov, ot) in occ_by_lod.items():
            if len(ot) > 0:
                tv0 = ov[ot[:, 0]]
                te1 = ov[ot[:, 1]] - tv0
                te2 = ov[ot[:, 2]] - tv0
                numpy_tris_by_lod[lod_group] = (tv0, te1, te2)

    # Ensure instanced meshes do not overwrite each other's baked vertex colors.
    mesh_use_count: dict[int, int] = {}
    for node_idx, _, _ in visited:
        m_idx = nodes[node_idx].get("mesh")
        if m_idx is not None:
            mesh_use_count[int(m_idx)] = mesh_use_count.get(int(m_idx), 0) + 1

    # Snapshot original primitive attribute dicts before Pass 2 mutates any mesh in place,
    # so instanced meshes always clone from the unbaked original attributes rather than from
    # a previously baked instance whose COLOR_0 was already multiplied and appended to bin_buf.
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
    ao_count = 0
    col_vis_sum = 0.0
    col_vis_count = 0

    # Pass 2: Bake AO on visual primitives and optional sky visibility on COL_* primitives.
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
        if not is_col and any(uname.startswith(p) for p in NON_VISUAL_PREFIXES):
            claimed_meshes.add(mesh_idx)
            continue

        # Duplicate mesh dict entry if instanced across multiple nodes so each instance keeps its own COLOR_0.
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

            local_pos = _read_accessor(doc, bin_data, int(attrs["POSITION"])).astype(np.float32)
            if len(local_pos) == 0:
                continue
            world_pos = _transform_points(local_pos, world)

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
                    sky_vis = _bake_sky_vis_numpy(world_pos, col_v0, col_e1, col_e2, sky_samples, cfg)

                rgb = np.stack([sky_vis, sky_vis, sky_vis], axis=1)
                attrs["COLOR_0"] = _append_vec3_color_accessor(doc, bin_buf, rgb)
                stats.baked_col_primitives += 1
                stats.baked_col_vertices += len(world_pos)
                col_vis_sum += float(np.sum(sky_vis))
                col_vis_count += len(sky_vis)
            else:
                if "NORMAL" in attrs:
                    local_nrm = _read_accessor(doc, bin_data, int(attrs["NORMAL"])).astype(np.float32)
                    world_nrm = _transform_normals(local_nrm, world)
                else:
                    tris = _read_primitive_indices(doc, bin_data, prim, len(local_pos))
                    world_nrm = _compute_smooth_normals(world_pos, tris)

                lod_group = node_lods.get(node_idx, 0)
                eff_ao_min = cfg.interior_ao_min if _is_interior_target(node_name, doc, prim) else cfg.ao_min
                lod_wp_mesh = wp_meshes_by_lod.get(lod_group)
                lod_v0, lod_e1, lod_e2 = numpy_tris_by_lod.get(lod_group, empty_tri_tuple)

                if wp is not None and lod_wp_mesh is not None and wp_ao_kernel is not None:
                    wp_pos = wp.array(world_pos, dtype=wp.vec3, device=wp_device)
                    wp_nrm = wp.array(world_nrm, dtype=wp.vec3, device=wp_device)
                    wp_out = wp.zeros(len(world_pos), dtype=float, device=wp_device)
                    wp.launch(
                        wp_ao_kernel,
                        dim=len(world_pos),
                        inputs=[
                            lod_wp_mesh.id,
                            wp_pos,
                            wp_nrm,
                            wp_local_samples,
                            len(local_samples),
                            float(cfg.ray_bias),
                            float(cfg.max_distance),
                            float(cfg.ground_bounce),
                            float(eff_ao_min),
                            float(cfg.ao_power),
                            1 if cfg.srgb_encode else 0,
                            wp_out,
                        ],
                        device=wp_device,
                    )
                    wp.synchronize()
                    ao = wp_out.numpy().astype(np.float32)
                else:
                    ao = _bake_ao_numpy(
                        world_pos,
                        world_nrm,
                        lod_v0,
                        lod_e1,
                        lod_e2,
                        local_samples,
                        cfg,
                        ao_min_override=eff_ao_min,
                    )

                # Multiply existing RGB vertex colors if present; preserve VEC4 vertex alpha
                # when COLOR_0 is already VEC4, otherwise write VEC3 so material alpha stays untouched.
                existing_alpha: np.ndarray | None = None
                if "COLOR_0" in attrs:
                    existing = _read_accessor(doc, bin_buf, int(attrs["COLOR_0"])).astype(np.float32)
                    if existing.ndim == 2 and existing.shape[1] >= 3 and len(existing) == len(ao):
                        base_rgb = existing[:, :3]
                        if existing.shape[1] == 4:
                            existing_alpha = existing[:, 3:4]
                    else:
                        base_rgb = np.ones((len(ao), 3), dtype=np.float32)
                else:
                    base_rgb = np.ones((len(ao), 3), dtype=np.float32)

                rgb = base_rgb * ao[:, None]
                if existing_alpha is not None:
                    rgba = np.concatenate([rgb, existing_alpha], axis=1)
                    attrs["COLOR_0"] = _append_color_accessor(doc, bin_buf, rgba)
                else:
                    attrs["COLOR_0"] = _append_vec3_color_accessor(doc, bin_buf, rgb)
                stats.baked_visual_primitives += 1
                stats.baked_visual_vertices += len(world_pos)
                ao_sum += float(np.sum(ao))
                ao_count += len(ao)

    if ao_count > 0:
        stats.mean_ao = ao_sum / float(ao_count)
    if col_vis_count > 0:
        stats.mean_col_sky_vis = col_vis_sum / float(col_vis_count)

    # Update primary GLB buffer length.
    buffers = doc.setdefault("buffers", [{}])
    buffers[0] = {"byteLength": len(bin_buf)}

    out_bytes = glb_to_astc.build_glb(doc, bytes(bin_buf))
    return out_bytes, stats


def bake_glb_file(input_path: str | Path, output_path: str | Path, config: BakeConfig | None = None) -> BakeStats:
    src = Path(input_path)
    dst = Path(output_path)
    out_bytes, stats = bake_glb_bytes(src.read_bytes(), config=config)
    dst.parent.mkdir(parents=True, exist_ok=True)
    dst.write_bytes(out_bytes)
    return stats


def _build_arg_parser() -> argparse.ArgumentParser:
    p = argparse.ArgumentParser(
        description="Bake offline hemispheric skylight AO (+ optional COL_* sky visibility) into glTF COLOR_0 VEC3."
    )
    p.add_argument("input", help="Input .glb file (track or car)")
    p.add_argument("-o", "--output", required=True, help="Output .glb file with baked COLOR_0")
    p.add_argument("--samples", type=int, default=64, help="Hemisphere ray samples per vertex (default: 64)")
    p.add_argument("--max-distance", type=float, default=25.0, help="Maximum raycast distance in meters (default: 25.0)")
    p.add_argument("--ray-bias", type=float, default=0.02, help="Normal offset bias to avoid self-intersection (default: 0.02)")
    p.add_argument("--ground-bounce", type=float, default=0.35, help="Neutral ground bounce weight for downward rays (default: 0.35)")
    p.add_argument("--ao-min", type=float, default=0.45, help="Minimum exterior AO floor in sRGB (default: 0.45)")
    p.add_argument("--interior-ao-min", type=float, default=0.60, help="Minimum interior/cockpit AO floor in sRGB (default: 0.60)")
    p.add_argument("--ao-power", type=float, default=1.0, help="AO contrast exponent (default: 1.0)")
    p.add_argument("--linear-ao", action="store_true", help="Disable sRGB gamma encoding on COLOR_0 output")
    p.add_argument(
        "--sky-vis-col",
        action="store_true",
        help="Also bake upper-hemisphere sky/ceiling visibility into COL_* road vertices",
    )
    p.add_argument("--col-height-offset", type=float, default=0.35, help="Vertical ray origin offset above COL_* road (default: 0.35m)")
    p.add_argument("--col-sky-min", type=float, default=0.12, help="Minimum sky visibility under deep tunnels/bridges (default: 0.12)")
    p.add_argument("--backend", choices=("auto", "cuda", "warp", "numpy"), default="auto", help="Raycast backend (default: auto)")
    p.add_argument("--require-cuda", action="store_true", help="Fail fast if NVIDIA Warp CUDA GPU is unavailable (no CPU fallback)")
    return p


def main(argv: list[str] | None = None) -> int:
    args = _build_arg_parser().parse_args(argv)
    cfg = BakeConfig(
        num_samples=args.samples,
        max_distance=args.max_distance,
        ray_bias=args.ray_bias,
        ground_bounce=args.ground_bounce,
        ao_min=args.ao_min,
        interior_ao_min=args.interior_ao_min,
        ao_power=args.ao_power,
        srgb_encode=not args.linear_ao,
        sky_vis_col=args.sky_vis_col,
        col_height_offset=args.col_height_offset,
        col_sky_min=args.col_sky_min,
        backend=args.backend,
        require_cuda=args.require_cuda,
    )
    stats = bake_glb_file(args.input, args.output, config=cfg)
    print(
        f"[bake_ao_colab] backend={stats.backend_used} occluders={stats.occluder_triangles} tris | "
        f"visual={stats.baked_visual_vertices} verts ({stats.baked_visual_primitives} prims, mean AO={stats.mean_ao:.3f}) | "
        f"COL_*={stats.baked_col_vertices} verts (mean sky_vis={stats.mean_col_sky_vis:.3f})"
    )
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
