"""glTF 2.0 Binary (.glb) writer with Assetto Corsa -> GT4 Revisited node mapping."""

from __future__ import annotations

import configparser
import fnmatch
import json
import math
import re
import struct
from dataclasses import dataclass, field
from pathlib import Path
from typing import Any, Dict, List, Optional, Sequence, Set, Tuple

import numpy as np
from PIL import Image

from .acd_parser import CarData
from .ai_parser import AiPoint, SyntheticCheckpoint
from .kn5_parser import Kn5File, Kn5Material, Kn5Node
from .tex_opt import decode_texture_image, encode_image_to_png, _make_fallback_png


# GT4 Runway uses u16 vertex indices and shares/deduplicates vertices in
# src/gt4r/formats/course/gltf_course.cpp -> hard ceiling is 65,535 vertices and 65,535 triangles.
MAX_COL_VERTICES = 65535
MAX_COL_TRIANGLES = 65535


IDENTITY_MAT4: Tuple[float, ...] = (
    1.0, 0.0, 0.0, 0.0,
    0.0, 1.0, 0.0, 0.0,
    0.0, 0.0, 1.0, 0.0,
    0.0, 0.0, 0.0, 1.0,
)


def _mat4_mul(a: Sequence[float], b: Sequence[float]) -> Tuple[float, ...]:
    """Column-major 4x4 matrix multiplication (matches glTF & KN5 memory layout)."""
    out = [0.0] * 16
    for c in range(4):
        for r in range(4):
            s = 0.0
            for k in range(4):
                s += a[k * 4 + r] * b[c * 4 + k]
            out[c * 4 + r] = s
    return tuple(out)


def _mat4_is_identity(m: Sequence[float]) -> bool:
    for i in range(16):
        if abs(m[i] - IDENTITY_MAT4[i]) > 1e-6:
            return False
    return True


def _mat4_translation(m: Sequence[float]) -> Tuple[float, float, float]:
    return (m[12], m[13], m[14])


def _mat4_rotate_y180_local(m: Sequence[float]) -> Tuple[float, ...]:
    """Post-multiply by diag(-1, 1, -1, 1) so AC local +Z forward becomes glTF/GT4 -Z forward."""
    out = list(m)
    for r in range(3):
        out[0 * 4 + r] = -out[0 * 4 + r]
        out[2 * 4 + r] = -out[2 * 4 + r]
    return tuple(out)


@dataclass
class CarGeometry:
    offset_xyz: Tuple[float, float, float] = (0.0, 0.0, 0.0)
    wheelbase_mm: Optional[int] = None
    front_track_mm: Optional[int] = None
    rear_track_mm: Optional[int] = None
    ride_height_mm: Optional[int] = None
    length_mm: Optional[int] = None
    width_mm: Optional[int] = None
    height_mm: Optional[int] = None
    front_wheel_radius_m: Optional[float] = None
    rear_wheel_radius_m: Optional[float] = None
    front_wheel_width_m: Optional[float] = None
    rear_wheel_width_m: Optional[float] = None
    recentered: bool = False
    adjusted_seat: Optional[Tuple[float, float, float]] = None


@dataclass
class ConversionReport:
    meshes_written: int = 0
    textures_written: int = 0
    materials_written: int = 0
    col_triangles_before: int = 0
    col_triangles_after: int = 0
    col_vertices_after: int = 0
    col_decimated: bool = False
    has_steering_wheel: bool = False
    has_interior: bool = False
    has_thumb: bool = False
    lods_written: List[str] = field(default_factory=list)
    start_markers: int = 0
    checkpoints: int = 0
    skin_used: Optional[str] = None
    skin_textures_applied: int = 0
    failed_textures: int = 0
    batched_nodes_before: int = 0
    batched_nodes_after: int = 0
    vertices_compacted: int = 0
    scenery_nodes_pruned: int = 0
    scenery_tris_pruned: int = 0
    car_geometry: Optional[CarGeometry] = None
    warnings: List[str] = field(default_factory=list)


class _GlbBuilder:
    """Minimal, spec-compliant glTF 2.0 binary (.glb) builder."""

    def __init__(self) -> None:
        self._bin = bytearray()
        self._buffer_views: List[dict] = []
        self._accessors: List[dict] = []
        self._images: List[dict] = []
        self._textures: List[dict] = []
        self._materials: List[dict] = []
        self._meshes: List[dict] = []
        self._nodes: List[dict] = []
        self._scene_roots: List[int] = []

    def _align4(self) -> None:
        rem = len(self._bin) & 3
        if rem:
            self._bin.extend(b"\x00" * (4 - rem))

    def add_buffer_view(self, data: bytes, target: Optional[int] = None) -> int:
        self._align4()
        offset = len(self._bin)
        self._bin.extend(data)
        bv: dict = {
            "buffer": 0,
            "byteOffset": offset,
            "byteLength": len(data),
        }
        if target is not None:
            bv["target"] = target
        idx = len(self._buffer_views)
        self._buffer_views.append(bv)
        return idx

    def add_image_png(self, png_bytes: bytes, name: str) -> int:
        bv_idx = self.add_buffer_view(png_bytes)
        img_idx = len(self._images)
        self._images.append({
            "bufferView": bv_idx,
            "mimeType": "image/png",
            "name": name,
        })
        tex_idx = len(self._textures)
        self._textures.append({
            "source": img_idx,
            "sampler": 0,
        })
        return tex_idx

    def add_material(self, mat_dict: dict) -> int:
        idx = len(self._materials)
        self._materials.append(mat_dict)
        return idx

    def add_mesh(
        self,
        name: str,
        positions: Any,
        normals: Any,
        uvs: Any,
        indices: Any,
        material_idx: Optional[int] = None,
        report: Optional[ConversionReport] = None,
    ) -> Optional[int]:
        pos_arr = np.asarray(positions, dtype=np.float32)
        if pos_arr.ndim != 2 or pos_arr.shape[1] != 3 or len(pos_arr) == 0:
            return None
        vcount = int(pos_arr.shape[0])

        idx_raw = np.asarray(indices, dtype=np.int64).ravel()
        tri_count = len(idx_raw) // 3
        if tri_count <= 0:
            return None
        tris = idx_raw[: tri_count * 3].reshape(-1, 3)

        # Drop out-of-range and degenerate triangles
        valid_mask = (
            (tris[:, 0] >= 0) & (tris[:, 0] < vcount)
            & (tris[:, 1] >= 0) & (tris[:, 1] < vcount)
            & (tris[:, 2] >= 0) & (tris[:, 2] < vcount)
            & (tris[:, 0] != tris[:, 1])
            & (tris[:, 1] != tris[:, 2])
            & (tris[:, 2] != tris[:, 0])
        )
        tris = tris[valid_mask]
        if len(tris) == 0:
            return None

        # Compact vertex buffer to only referenced indices (AC multi-part KN5 exports frequently
        # share a 500k-vertex buffer across tiny 2-triangle sub-meshes).
        flat_idx = tris.ravel()
        uniq_v, remap = np.unique(flat_idx, return_inverse=True)
        compact_count = int(len(uniq_v))
        if compact_count < vcount:
            if report is not None:
                report.vertices_compacted += vcount - compact_count
            pos_out = pos_arr[uniq_v]
            idx_out = remap
        else:
            pos_out = pos_arr
            idx_out = flat_idx

        pos_out = np.nan_to_num(pos_out, nan=0.0, posinf=0.0, neginf=0.0).astype("<f4", copy=False)
        min_p = [float(x) for x in pos_out.min(axis=0)]
        max_p = [float(x) for x in pos_out.max(axis=0)]

        pos_bv = self.add_buffer_view(np.ascontiguousarray(pos_out).tobytes(), target=34962)
        pos_acc = len(self._accessors)
        self._accessors.append({
            "bufferView": pos_bv,
            "componentType": 5126,
            "count": compact_count,
            "type": "VEC3",
            "min": min_p,
            "max": max_p,
        })

        attrs: dict = {"POSITION": pos_acc}

        # NORMAL
        if normals is not None and len(normals) == vcount:
            nrm_arr = np.asarray(normals, dtype=np.float32)
            nrm_out = nrm_arr[uniq_v] if compact_count < vcount else nrm_arr
            nrm_out = np.nan_to_num(nrm_out, nan=0.0, posinf=0.0, neginf=0.0)
            lengths = np.linalg.norm(nrm_out, axis=1, keepdims=True)
            zero_mask = (lengths[:, 0] < 1e-6)
            if np.any(zero_mask):
                nrm_out = nrm_out.copy()
                nrm_out[zero_mask] = (0.0, 1.0, 0.0)
                lengths = np.linalg.norm(nrm_out, axis=1, keepdims=True)
            nrm_out = (nrm_out / np.maximum(lengths, 1e-6)).astype("<f4", copy=False)
            nrm_bv = self.add_buffer_view(np.ascontiguousarray(nrm_out).tobytes(), target=34962)
            nrm_acc = len(self._accessors)
            self._accessors.append({
                "bufferView": nrm_bv,
                "componentType": 5126,
                "count": compact_count,
                "type": "VEC3",
            })
            attrs["NORMAL"] = nrm_acc

        # TEXCOORD_0
        if uvs is not None and len(uvs) == vcount:
            uv_arr = np.asarray(uvs, dtype=np.float32)
            uv_out = uv_arr[uniq_v] if compact_count < vcount else uv_arr
            uv_out = np.nan_to_num(uv_out, nan=0.0, posinf=0.0, neginf=0.0).astype("<f4", copy=False)
            uv_bv = self.add_buffer_view(np.ascontiguousarray(uv_out).tobytes(), target=34962)
            uv_acc = len(self._accessors)
            self._accessors.append({
                "bufferView": uv_bv,
                "componentType": 5126,
                "count": compact_count,
                "type": "VEC2",
            })
            attrs["TEXCOORD_0"] = uv_acc

        # INDICES
        max_idx = int(idx_out.max())
        if max_idx <= 65535:
            idx_bytes = np.ascontiguousarray(idx_out, dtype="<u2").tobytes()
            comp_type = 5123
        else:
            idx_bytes = np.ascontiguousarray(idx_out, dtype="<u4").tobytes()
            comp_type = 5125
        idx_bv = self.add_buffer_view(idx_bytes, target=34963)
        idx_acc = len(self._accessors)
        self._accessors.append({
            "bufferView": idx_bv,
            "componentType": comp_type,
            "count": int(len(idx_out)),
            "type": "SCALAR",
        })

        prim: dict = {
            "attributes": attrs,
            "indices": idx_acc,
            "mode": 4,
        }
        if material_idx is not None and 0 <= material_idx < len(self._materials):
            prim["material"] = material_idx

        mesh_idx = len(self._meshes)
        self._meshes.append({"name": name, "primitives": [prim]})
        return mesh_idx

    def add_node(
        self,
        name: str,
        matrix: Optional[Sequence[float]] = None,
        mesh_idx: Optional[int] = None,
        children: Optional[List[int]] = None,
        is_root: bool = True,
    ) -> int:
        node: dict = {"name": name}
        if matrix is not None and not _mat4_is_identity(matrix):
            node["matrix"] = [round(float(x), 6) for x in matrix]
        if mesh_idx is not None:
            node["mesh"] = mesh_idx
        if children:
            node["children"] = list(children)
        idx = len(self._nodes)
        self._nodes.append(node)
        if is_root:
            self._scene_roots.append(idx)
        return idx

    def to_glb_bytes(self) -> bytes:
        self._align4()
        doc: dict = {
            "asset": {"version": "2.0", "generator": "ac2gt4"},
            "scene": 0,
            "scenes": [{"nodes": self._scene_roots}],
            "nodes": self._nodes,
            "meshes": self._meshes,
            "accessors": self._accessors,
            "bufferViews": self._buffer_views,
            "buffers": [{"byteLength": len(self._bin)}],
        }
        if self._materials:
            doc["materials"] = self._materials
        if self._textures:
            doc["textures"] = self._textures
            doc["images"] = self._images
            doc["samplers"] = [{
                "magFilter": 9729,
                "minFilter": 9987,
                "wrapS": 10497,
                "wrapT": 10497,
            }]

        json_bytes = json.dumps(doc, separators=(",", ":"), ensure_ascii=True).encode("utf-8")
        json_pad = (4 - (len(json_bytes) & 3)) & 3
        json_chunk = json_bytes + (b" " * json_pad)

        bin_chunk = bytes(self._bin)
        total_len = 12 + 8 + len(json_chunk) + 8 + len(bin_chunk)

        out = bytearray()
        out.extend(b"glTF")
        out.extend(struct.pack("<II", 2, total_len))
        out.extend(struct.pack("<II", len(json_chunk), 0x4E4F534A))
        out.extend(json_chunk)
        out.extend(struct.pack("<II", len(bin_chunk), 0x004E4942))
        out.extend(bin_chunk)
        return bytes(out)


_CAR_NON_PAINT_TOKENS = (
    "glass", "window", "vetro", "vetri", "vidro", "vitre", "windscreen", "windshield",
    "chrome", "cromat", "metal", "alu", "steel", "titanium", "exhaust",
    "brake", "tail", "fren", "lamp", "light", "fanali", "led", "lcd", "display", "gauge", "needle",
    "carbon", "carb", "cf_", "tyre", "tire", "tread", "rubber", "gomma",
    "wheel", "rim", "cerchion", "spoke", "hub", "disc", "caliper", "pinz",
    "interior", "cockpit", "int_", "seat", "carpet", "leather", "alca", "suede", "cloth", "fabric", "tessuto",
    "plastic", "plastica", "screw", "bolt", "mirror", "specchiet", "decal", "logo", "loghi",
    "plate", "grille", "grigli", "grid", "mesh", "shadow", "damage", "driver", "helmet", "glove", "suit",
    "engine", "motore", "motor", "susp", "wishbone", "spring", "damper", "pedal",
)

_DOUBLE_SIDED_NAME_TOKENS = (
    "fence", "tree", "bush", "leaf", "leaves", "foliage", "grass", "hedge", "shrub",
    "flag", "banner", "net", "grille", "grigli", "grid", "railing", "wire",
    "glass", "window", "vetro", "vetri", "windscreen", "windshield", "rotor", "decal",
)


def _apply_car_role_hint(mat_name: str, km: Kn5Material) -> str:
    """Preserve or append gt3r gltf.cpp role_of() suffixes for AC car materials."""
    ml = mat_name.lower()
    shader_l = km.shader.lower()
    if any(tok in ml for tok in ("paint", "body", "glass", "window", "chrome", "metal", "brake", "tail", "head", "lamp", "light")):
        if "rear_light" in ml or "taillight" in ml:
            return f"{mat_name}_brake"
        return mat_name

    if "windscreen" in shader_l or any(tok in ml for tok in ("vetro", "vetri", "vidro", "vitre", "windshield")):
        return f"{mat_name}_glass"
    if any(tok in ml for tok in ("luci_posteriori", "stop_light", "fanali_post", "fren")):
        return f"{mat_name}_brake"
    if any(tok in ml for tok in ("cromat", "titanium", "exhaust", "muffler")):
        return f"{mat_name}_metal"

    if km.blend_mode == 0 and not km.alpha_tested and not any(tok in ml for tok in _CAR_NON_PAINT_TOKENS):
        fresnel = km.get_property("fresnelMaxLevel")
        fresnel_max = fresnel.value_a if fresnel is not None else 0.0
        is_damage_paint = "damage_dirt" in shader_l
        is_glossy_multimap = ("multimap" in shader_l or "reflection" in shader_l) and fresnel_max >= 0.25
        if is_damage_paint or is_glossy_multimap:
            return f"{mat_name}_paint"
    return mat_name


def _composite_detail_texture(
    diff_img: Image.Image,
    detail_img: Image.Image,
    detail_mult: float,
    max_tex_dim: int,
) -> Image.Image:
    """Apply AC ksPerPixelMultiMap detail blending: lerp(diff.rgb, diff.rgb * detail.rgb, 1 - diff.a)."""
    diff_rgba = diff_img.convert("RGBA")
    # In DX11/AC, alpha=255 means 0% detail (pure diffuse, e.g. decals/logos/opaque carbon).
    if diff_rgba.getchannel("A").getextrema()[0] >= 254:
        return diff_img

    dw, dh = diff_rgba.size
    tw, th = detail_img.size

    def _resize_diff_rgb_and_mask(target_w: int, target_h: int) -> Tuple[np.ndarray, np.ndarray]:
        # CRITICAL: Resize RGB and the alpha detail-mask separately! Pillow's RGBA resizer
        # premultiplies RGB by alpha internally, which wipes all RGB channels to 0 on AC AO maps
        # where alpha=0 (meaning 100% detail, NOT transparent!).
        rgb_im = diff_rgba.convert("RGB")
        a_im = diff_rgba.getchannel("A")
        if rgb_im.size != (target_w, target_h):
            rgb_im = rgb_im.resize((target_w, target_h), Image.Resampling.LANCZOS)
            a_im = a_im.resize((target_w, target_h), Image.Resampling.LANCZOS)
        return (
            np.asarray(rgb_im, dtype=np.float32),
            np.asarray(a_im, dtype=np.float32)[..., np.newaxis],
        )

    if 0.0 < detail_mult <= 1.5:
        # 1:1 UV-mapped detail livery (e.g. Renault R26 c_renault_06_paint_d.dds over diffuse.dds AO)
        w = max(dw, tw)
        h = max(dh, th)
        if max_tex_dim > 0 and max(w, h) > max_tex_dim:
            scale = max_tex_dim / float(max(w, h))
            w = max(1, int(round(w * scale)))
            h = max(1, int(round(h * scale)))
        rgb, alpha_ch = _resize_diff_rgb_and_mask(w, h)
        det_rgb = detail_img.convert("RGB")
        if det_rgb.size != (w, h):
            det_rgb = det_rgb.resize((w, h), Image.Resampling.LANCZOS)
        det_arr = np.asarray(det_rgb, dtype=np.float32) / 255.0
    else:
        w, h = dw, dh
        if max_tex_dim > 0 and max(w, h) > max_tex_dim:
            scale = max_tex_dim / float(max(w, h))
            w = max(1, int(round(w * scale)))
            h = max(1, int(round(h * scale)))
        rgb, alpha_ch = _resize_diff_rgb_and_mask(w, h)

        det_rgb = detail_img.convert("RGB")
        det_raw = np.asarray(det_rgb, dtype=np.float32)
        det_std = float(det_raw.std())
        if detail_mult <= 1e-4 or detail_mult > 16.0 or det_std < 12.0 or (min(w, h) / max(detail_mult, 1.0)) < 16.0:
            # Uniform metallic flake paint (e.g. Ferrari 458 metal_detail.dds) or ultra-high-frequency
            # micro-detail (e.g. carbon weave at mult=600): modulate by exact mean RGB without moire.
            det_arr = (det_raw.mean(axis=(0, 1), keepdims=True) / 255.0).reshape(1, 1, 3)
        else:
            reps = max(1, int(round(detail_mult)))
            tile_w = max(1, int(round(w / float(reps))))
            tile_h = max(1, int(round(h / float(reps))))
            tile_arr = np.asarray(det_rgb.resize((tile_w, tile_h), Image.Resampling.LANCZOS), dtype=np.float32) / 255.0
            tiled = np.tile(tile_arr, ((h + tile_h - 1) // tile_h, (w + tile_w - 1) // tile_w, 1))
            det_arr = tiled[:h, :w, :]

    mask = 1.0 - (alpha_ch / 255.0)
    out_rgb = rgb * (1.0 - mask + mask * det_arr)
    out_u8 = np.clip(np.rint(out_rgb), 0.0, 255.0).astype(np.uint8)
    return Image.fromarray(out_u8, mode="RGB")


def _composite_multilayer_texture(
    diff_img: Image.Image,
    mask_img: Image.Image,
    detail_imgs: Sequence[Optional[Image.Image]],
    detail_mults: Sequence[float],
    magic_mult: float,
    max_tex_dim: int,
) -> Image.Image:
    """Bake AC ksMultilayer / ksMultilayer_fresnel_nm (txDiffuse * weighted txDetailR/G/B/A * magicMult)."""
    dw, dh = diff_img.size
    mw, mh = mask_img.size
    w = max(dw, mw)
    h = max(dh, mh)
    if max_tex_dim > 0 and max(w, h) > max_tex_dim:
        scale = max_tex_dim / float(max(w, h))
        w = max(1, int(round(w * scale)))
        h = max(1, int(round(h * scale)))

    diff_rgb_im = diff_img.convert("RGB")
    if diff_rgb_im.size != (w, h):
        diff_rgb_im = diff_rgb_im.resize((w, h), Image.Resampling.LANCZOS)
    diff_rgb = np.asarray(diff_rgb_im, dtype=np.float32)

    # Resize mask RGB and A separately so Pillow never premultiplies RGB by alpha=0!
    mask_rgba = mask_img.convert("RGBA")
    mask_rgb_im = mask_rgba.convert("RGB")
    mask_a_im = mask_rgba.getchannel("A")
    if mask_rgb_im.size != (w, h):
        mask_rgb_im = mask_rgb_im.resize((w, h), Image.Resampling.LANCZOS)
        mask_a_im = mask_a_im.resize((w, h), Image.Resampling.LANCZOS)
    m_rgb = np.asarray(mask_rgb_im, dtype=np.float32) / 255.0
    m_a = np.asarray(mask_a_im, dtype=np.float32) / 255.0
    mask_channels = (m_rgb[..., 0], m_rgb[..., 1], m_rgb[..., 2], m_a)

    detail_sum = np.zeros((h, w, 3), dtype=np.float32)
    weight_sum = np.zeros((h, w), dtype=np.float32)
    max_safe_reps = max(1, min(w, h) // 16)

    for ch_idx in range(4):
        det_im = detail_imgs[ch_idx] if ch_idx < len(detail_imgs) else None
        if det_im is None:
            continue
        m_ch = mask_channels[ch_idx]
        if float(m_ch.max()) < 1e-3:
            continue
        mult = float(detail_mults[ch_idx]) if ch_idx < len(detail_mults) else 1.0
        reps = max(1, min(int(round(max(1.0, abs(mult)))), max_safe_reps))
        tile_w = max(1, int(round(w / float(reps))))
        tile_h = max(1, int(round(h / float(reps))))
        det_rgb = det_im.convert("RGB")
        if det_rgb.size != (tile_w, tile_h):
            det_rgb = det_rgb.resize((tile_w, tile_h), Image.Resampling.LANCZOS)
        tile_arr = np.asarray(det_rgb, dtype=np.float32) / 255.0
        tiled = np.tile(tile_arr, ((h + tile_h - 1) // tile_h, (w + tile_w - 1) // tile_w, 1))[:h, :w, :]
        detail_sum += m_ch[..., np.newaxis] * tiled
        weight_sum += m_ch

    if float(weight_sum.max()) < 1e-4:
        return diff_rgb_im

    mm = float(min(3.0, max(0.5, magic_mult if magic_mult > 0.05 else 1.0)))
    # Normalize over-saturated sums (> 1) and fill unmasked areas (< 1) neutrally so diffuse never goes black.
    over = weight_sum > 1.0
    norm_detail = np.where(over[..., np.newaxis], detail_sum / np.maximum(weight_sum[..., np.newaxis], 1.0), detail_sum)
    unmasked = np.clip(1.0 - weight_sum, 0.0, 1.0)[..., np.newaxis]
    blended_factor = norm_detail * mm + unmasked
    out_rgb = diff_rgb * blended_factor
    out_u8 = np.clip(np.rint(out_rgb), 0.0, 255.0).astype(np.uint8)
    return Image.fromarray(out_u8, mode="RGB")


class _MaterialTexResolver:
    """Lazy, deduplicating KN5 -> glTF material & texture resolver.

    Only decodes and embeds textures actually referenced by emitted geometry (pruning unused
    normal/damage/dust/stripped-wheel maps), applies AC useDetail compositing, and reports
    every decode failure via ConversionReport.warnings.
    """

    def __init__(
        self,
        builder: _GlbBuilder,
        max_tex_dim: int,
        report: ConversionReport,
        is_car: bool = False,
        dedup_materials: bool = False,
    ) -> None:
        self._builder = builder
        self._max_tex_dim = max_tex_dim
        self._report = report
        self._is_car = is_car
        self._dedup_materials = dedup_materials
        self._raw_textures: Dict[str, Tuple[str, bytes]] = {}
        self._decoded_cache: Dict[str, Optional[Image.Image]] = {}
        self._failed_reported: Set[str] = set()
        self._encoded_tex_cache: Dict[Tuple, int] = {}
        self._dedup_mat_cache: Dict[str, int] = {}

    def register_kn5_textures(self, kn5: Kn5File) -> None:
        for kn5_tex in kn5.textures:
            if not kn5_tex.data:
                continue
            key = kn5_tex.name.lower()
            if key not in self._raw_textures:
                self._raw_textures[key] = (kn5_tex.name, kn5_tex.data)

    def _get_decoded(self, tex_name: str) -> Optional[Image.Image]:
        key = tex_name.lower()
        if key in self._decoded_cache:
            return self._decoded_cache[key]
        entry = self._raw_textures.get(key)
        if entry is None:
            return None
        orig_name, raw = entry
        img, err = decode_texture_image(raw, name=orig_name)
        self._decoded_cache[key] = img
        if img is None and key not in self._failed_reported:
            self._failed_reported.add(key)
            self._report.failed_textures += 1
            if err:
                self._report.warnings.append(err)
        return img

    def _encode_plain_texture(self, tex_name: str, keep_alpha: bool) -> Optional[int]:
        key = tex_name.lower()
        if key not in self._raw_textures:
            return None
        cache_key = ("plain", key, keep_alpha)
        if cache_key in self._encoded_tex_cache:
            return self._encoded_tex_cache[cache_key]
        orig_name = self._raw_textures[key][0]
        img = self._get_decoded(tex_name)
        if img is None:
            png_bytes, _w, _h = _make_fallback_png()
        else:
            png_bytes, _w, _h = encode_image_to_png(img, max_dim=self._max_tex_dim, keep_alpha=keep_alpha)
        tex_idx = self._builder.add_image_png(png_bytes, orig_name)
        self._encoded_tex_cache[cache_key] = tex_idx
        self._report.textures_written = len(self._builder._images)
        return tex_idx

    def _encode_detail_composite(
        self,
        diff_name: str,
        detail_name: str,
        detail_mult: float,
    ) -> Optional[int]:
        diff_key = diff_name.lower()
        det_key = detail_name.lower()
        if diff_key not in self._raw_textures:
            return self._encode_plain_texture(detail_name, keep_alpha=False)
        if det_key not in self._raw_textures:
            return self._encode_plain_texture(diff_name, keep_alpha=False)

        diff_img = self._get_decoded(diff_name)
        det_img = self._get_decoded(detail_name)
        if diff_img is None and det_img is None:
            return self._encode_plain_texture(diff_name, keep_alpha=False)
        if diff_img is None:
            return self._encode_plain_texture(detail_name, keep_alpha=False)
        if det_img is None:
            return self._encode_plain_texture(diff_name, keep_alpha=False)

        # If diffuse has no detail-mask alpha (< 254), detail has zero effect in AC -> reuse plain diffuse.
        diff_rgba = diff_img.convert("RGBA")
        if diff_rgba.getchannel("A").getextrema()[0] >= 254:
            return self._encode_plain_texture(diff_name, keep_alpha=False)

        mult_bucket = round(float(detail_mult), 2)
        cache_key = ("detail", diff_key, det_key, mult_bucket)
        if cache_key in self._encoded_tex_cache:
            return self._encoded_tex_cache[cache_key]

        comp_img = _composite_detail_texture(diff_img, det_img, detail_mult, self._max_tex_dim)
        png_bytes, _w, _h = encode_image_to_png(comp_img, max_dim=self._max_tex_dim, keep_alpha=False)
        comp_name = f"{Path(self._raw_textures[diff_key][0]).stem}__{Path(self._raw_textures[det_key][0]).stem}.png"
        tex_idx = self._builder.add_image_png(png_bytes, comp_name)
        self._encoded_tex_cache[cache_key] = tex_idx
        self._report.textures_written = len(self._builder._images)
        return tex_idx

    def _encode_multilayer_composite(
        self,
        diff_name: str,
        mask_name: str,
        detail_names: Sequence[Optional[str]],
        detail_mults: Sequence[float],
        magic_mult: float,
    ) -> Optional[int]:
        diff_key = diff_name.lower()
        mask_key = mask_name.lower()
        if diff_key not in self._raw_textures or mask_key not in self._raw_textures:
            return self._encode_plain_texture(diff_name, keep_alpha=False)

        det_keys = tuple(n.lower() if (n and n.lower() in self._raw_textures) else "" for n in detail_names)
        if not any(det_keys):
            return self._encode_plain_texture(diff_name, keep_alpha=False)

        mult_buckets = tuple(round(float(m), 2) for m in detail_mults)
        mm_bucket = round(float(magic_mult), 2)
        cache_key = ("multilayer", diff_key, mask_key, det_keys, mult_buckets, mm_bucket)
        if cache_key in self._encoded_tex_cache:
            return self._encoded_tex_cache[cache_key]

        diff_img = self._get_decoded(diff_name)
        mask_img = self._get_decoded(mask_name)
        if diff_img is None or mask_img is None:
            return self._encode_plain_texture(diff_name, keep_alpha=False)

        det_imgs = [self._get_decoded(n) if (n and n.lower() in self._raw_textures) else None for n in detail_names]
        if not any(im is not None for im in det_imgs):
            return self._encode_plain_texture(diff_name, keep_alpha=False)

        comp_img = _composite_multilayer_texture(
            diff_img=diff_img,
            mask_img=mask_img,
            detail_imgs=det_imgs,
            detail_mults=detail_mults,
            magic_mult=magic_mult,
            max_tex_dim=self._max_tex_dim,
        )
        png_bytes, _w, _h = encode_image_to_png(comp_img, max_dim=self._max_tex_dim, keep_alpha=False)
        comp_name = f"{Path(self._raw_textures[diff_key][0]).stem}__ml.png"
        tex_idx = self._builder.add_image_png(png_bytes, comp_name)
        self._encoded_tex_cache[cache_key] = tex_idx
        self._report.textures_written = len(self._builder._images)
        return tex_idx

    def resolve_material(self, kn5: Kn5File, mat_id: int, local_cache: Dict[int, int]) -> Optional[int]:
        if mat_id < 0 or mat_id >= len(kn5.materials):
            return None
        if mat_id in local_cache:
            return local_cache[mat_id]

        km = kn5.materials[mat_id]
        mat_name = km.name or f"mat_{mat_id}"
        shader_l = km.shader.lower()
        if self._is_car:
            mat_name = _apply_car_role_hint(mat_name, km)
        elif "windscreen" in shader_l and "glass" not in mat_name.lower():
            mat_name = f"{mat_name}_glass"

        is_blend = (km.blend_mode == 1) or ("perpixelalpha" in shader_l and not km.alpha_tested)
        is_mask = (not is_blend) and (
            km.alpha_tested
            or km.blend_mode == 2
            or shader_l.endswith("_at")
            or "_at_" in shader_l
        )

        diff_tex = km.get_texture("txDiffuse")
        detail_tex = km.get_texture("txDetail")

        # Some AC mods (e.g. Renault R26 add_decal / steeringwheel_decal / Glass) rely on CSP
        # ext_config.ini to turn on alpha test/blend for decal/glass materials left with blend=0
        # in the KN5. Without promoting them, floating decal overlays render as solid black sheets.
        if not is_blend and not is_mask and diff_tex and diff_tex.lower() in self._raw_textures:
            ml_probe = mat_name.lower()
            dt_l = diff_tex.lower()
            is_decal_hint = ("decal" in ml_probe) or dt_l.endswith("_da.dds") or dt_l.endswith("_da.png")
            is_glass_hint = any(tok in ml_probe for tok in ("glass", "window", "vetro", "vetri", "windscreen", "windshield"))
            if is_decal_hint or is_glass_hint:
                probe_img = self._get_decoded(diff_tex)
                if probe_img is not None and probe_img.mode in ("RGBA", "LA", "PA"):
                    a_arr = np.asarray(probe_img.convert("RGBA").getchannel("A"), dtype=np.uint8)
                    a_min = int(a_arr.min())
                    if is_decal_hint and a_min <= 16 and float((a_arr < 128).mean()) >= 0.05:
                        is_mask = True
                    elif is_glass_hint and a_min < 220 and float(a_arr.mean()) < 240.0:
                        is_blend = True

        needs_alpha = is_blend or is_mask

        # Derive reasonable PBR metallic/roughness from AC specular/fresnel properties
        ks_spec = km.get_property("ksSpecular")
        ks_exp = km.get_property("ksSpecularEXP")
        fresnel = km.get_property("fresnelMaxLevel")
        spec_v = ks_spec.value_a if ks_spec is not None else 0.15
        exp_v = ks_exp.value_a if ks_exp is not None else 20.0
        fres_v = fresnel.value_a if fresnel is not None else 0.1
        metallic = float(min(0.95, max(0.05, fres_v * 0.6)))
        roughness = float(min(0.95, max(0.12, 1.0 - min(1.0, math.log1p(max(0.0, exp_v)) / 6.2))))
        if spec_v < 0.05:
            roughness = max(roughness, 0.85)

        base_alpha = 1.0
        if is_blend:
            alpha_prop = km.get_property("alpha")
            if alpha_prop is not None and 0.0 < alpha_prop.value_a < 0.999:
                base_alpha = round(float(alpha_prop.value_a), 4)

        pbr: dict = {
            "baseColorFactor": [1.0, 1.0, 1.0, base_alpha],
            "metallicFactor": round(metallic, 3),
            "roughnessFactor": round(roughness, 3),
        }

        use_det_prop = km.get_property("useDetail")
        use_detail = (
            (not needs_alpha)
            and use_det_prop is not None
            and use_det_prop.value_a > 0.5
            and detail_tex is not None
            and detail_tex.lower() in self._raw_textures
        )

        tex_idx: Optional[int] = None
        is_multilayer = (not needs_alpha) and ("multilayer" in shader_l)
        mask_tex = km.get_texture("txMask") if is_multilayer else None
        if is_multilayer and diff_tex and mask_tex and diff_tex.lower() in self._raw_textures and mask_tex.lower() in self._raw_textures:
            det_names = (
                km.get_texture("txDetailR"),
                km.get_texture("txDetailG"),
                km.get_texture("txDetailB"),
                km.get_texture("txDetailA"),
            )
            if any(dn and dn.lower() in self._raw_textures for dn in det_names):
                def _prop_f(pname: str, default: float) -> float:
                    p = km.get_property(pname)
                    return float(p.value_a) if p is not None else default

                det_mults = (
                    _prop_f("multR", 1.0),
                    _prop_f("multG", 1.0),
                    _prop_f("multB", 1.0),
                    _prop_f("multA", 1.0),
                )
                magic_mult = _prop_f("magicMult", 1.0)
                tex_idx = self._encode_multilayer_composite(diff_tex, mask_tex, det_names, det_mults, magic_mult)

        if tex_idx is None:
            if use_detail and diff_tex and diff_tex.lower() in self._raw_textures:
                mult_prop = km.get_property("detailUVMultiplier")
                detail_mult = mult_prop.value_a if mult_prop is not None else 1.0
                tex_idx = self._encode_detail_composite(diff_tex, detail_tex, detail_mult)
            elif diff_tex and diff_tex.lower() in self._raw_textures:
                tex_idx = self._encode_plain_texture(diff_tex, keep_alpha=needs_alpha)
            elif detail_tex and detail_tex.lower() in self._raw_textures:
                tex_idx = self._encode_plain_texture(detail_tex, keep_alpha=needs_alpha)

        if tex_idx is not None:
            pbr["baseColorTexture"] = {"index": tex_idx}

        ks_diff = km.get_property("ksDiffuse")
        # In AC shaders, ksDiffuse scales HDR sun response (often 0.10..0.45); applying it raw to
        # textured glTF materials crushes albedo in GT4's normalized lighting. Keep [1,1,1,a] when
        # a baseColorTexture is present and only use ksDiffuse for untextured materials.
        if "baseColorTexture" not in pbr and ks_diff is not None and 0.05 <= ks_diff.value_a <= 1.0:
            v = round(float(ks_diff.value_a), 4)
            pbr["baseColorFactor"] = [v, v, v, base_alpha]

        mat_dict: dict = {
            "name": mat_name,
            "pbrMetallicRoughness": pbr,
        }
        if is_blend:
            mat_dict["alphaMode"] = "BLEND"
        elif is_mask:
            mat_dict["alphaMode"] = "MASK"
            ar_prop = km.get_property("ksAlphaRef")
            cutoff = 0.5
            if ar_prop is not None and 0.05 <= ar_prop.value_a <= 0.95:
                cutoff = round(float(ar_prop.value_a), 4)
            mat_dict["alphaCutoff"] = cutoff

        # Emissive factor (skip glass/windscreen where some AC mods set dummy ksEmissive=(2,2,2))
        ml = mat_name.lower()
        if "glass" not in ml and "window" not in ml and "windscreen" not in shader_l:
            em_prop = km.get_property("ksEmissive")
            if em_prop is not None and max(em_prop.value_c) > 0.01:
                mat_dict["emissiveFactor"] = [
                    round(min(1.0, max(0.0, float(c))), 4) for c in em_prop.value_c
                ]

        if (
            is_mask
            or "kstree" in shader_l
            or "ksgrass" in shader_l
            or "windscreen" in shader_l
            or any(tok in ml for tok in _DOUBLE_SIDED_NAME_TOKENS)
        ):
            mat_dict["doubleSided"] = True

        if self._dedup_materials:
            # Deduplicate identical track materials (ignoring only material name) so batched
            # multi-KN5 scenery shares one glTF material index and fewer GPU state switches.
            sig_dict = {k: v for k, v in mat_dict.items() if k != "name"}
            sig = json.dumps(sig_dict, sort_keys=True, separators=(",", ":"))
            existing = self._dedup_mat_cache.get(sig)
            if existing is not None:
                local_cache[mat_id] = existing
                return existing
            gl_idx = self._builder.add_material(mat_dict)
            self._dedup_mat_cache[sig] = gl_idx
        else:
            gl_idx = self._builder.add_material(mat_dict)

        local_cache[mat_id] = gl_idx
        self._report.materials_written = len(self._builder._materials)
        return gl_idx


# ---- Car conversion ----------------------------------------------------------------

_CAR_STRIP_RE = re.compile(
    r"^(WHEEL_|DRIVER|COLLIDER|DAMAGE_GLASS|GEO_DAMAGE|RIM_BLUR|TYRE_BLUR|TIRE_BLUR|DISC_BLUR|"
    r"BODY_SHADOW|AC_CREW|PIT_CREW|CINTURE_ON|GEO_CINTURE_ON|BELT_ON|SEATBELT_ON)",
    re.IGNORECASE,
)
_CAR_CPITPARTS_LR_RE = re.compile(r"CPITPARTS_LR", re.IGNORECASE)
_CAR_CPITPARTS_HR_RE = re.compile(r"(?:^COCKPIT_HR$|CPITPARTS_HR)", re.IGNORECASE)
_CAR_STEER_RE = re.compile(r"^(STEER_HR|STEER_LR|STEERING_WHEEL)$", re.IGNORECASE)
_CAR_INTERIOR_RE = re.compile(r"^(COCKPIT_HR|COCKPIT_LR|INTERIOR)$", re.IGNORECASE)
_CAR_INTERIOR_HINT_RE = re.compile(r"(?:^INT_|INTERIOR|COCKPIT|DASHBOARD|DASH_|SEAT)", re.IGNORECASE)
_CAR_WHEEL_CORNER_RE = re.compile(r"(?:^|_)WHEEL_(LF|RF|LR|RR)(?:$|_)", re.IGNORECASE)
_CAR_HUB_CORNER_RE = re.compile(r"(?:^|_)(?:DISC|HUB)_(LF|RF|LR|RR)(?:$|_)", re.IGNORECASE)


def _mat4_translate(tx: float, ty: float, tz: float) -> Tuple[float, ...]:
    return (
        1.0, 0.0, 0.0, 0.0,
        0.0, 1.0, 0.0, 0.0,
        0.0, 0.0, 1.0, 0.0,
        tx, ty, tz, 1.0,
    )


def _should_strip_car_node(name: str, skip_cpitparts_lr: bool = False) -> bool:
    uname = name.strip()
    if _CAR_STRIP_RE.match(uname):
        return True
    if skip_cpitparts_lr and _CAR_CPITPARTS_LR_RE.search(uname):
        return True
    return False


def _subtree_has_mesh(node: Kn5Node) -> bool:
    if node.node_class in (2, 3) and node.positions and len(node.indices) >= 3:
        return True
    return any(_subtree_has_mesh(ch) for ch in node.children)


def _has_cockpit_hr(node: Kn5Node) -> bool:
    if _CAR_CPITPARTS_HR_RE.search(node.name.strip()) and _subtree_has_mesh(node):
        return True
    return any(_has_cockpit_hr(ch) for ch in node.children)


def _collect_subtree_world_points(
    node: Kn5Node,
    parent_world: Tuple[float, ...],
    skip_blur: bool = True,
) -> List[np.ndarray]:
    if skip_blur and "BLUR" in node.name.upper():
        return []
    world = _mat4_mul(parent_world, node.matrix) if node.node_class == 1 else parent_world
    chunks: List[np.ndarray] = []
    if node.node_class in (2, 3) and node.positions and len(node.indices) >= 3:
        idx_arr = np.asarray(node.indices, dtype=np.int64).ravel()
        vcount = len(node.positions)
        valid = idx_arr[(idx_arr >= 0) & (idx_arr < vcount)]
        if len(valid) > 0:
            uniq = np.unique(valid)
            pos_arr = np.asarray(node.positions, dtype=np.float64)[uniq]
            chunks.append(_transform_points_world(pos_arr, world))
    for ch in node.children:
        chunks.extend(_collect_subtree_world_points(ch, world, skip_blur=skip_blur))
    return chunks


def _measure_car_wheels(
    kn5: Kn5File,
    car_data: Optional[CarData] = None,
) -> Tuple[Tuple[float, float, float], CarGeometry]:
    """Measure the 4 wheels (WHEEL_* -> DISC_*/HUB_* -> suspensions.ini) before stripping them.

    Returns ((dx, dy, dz) translation to place Z=0 at wheelbase midpoint & Y=0 at ground, CarGeometry).
    """
    geom = CarGeometry()
    # corner -> (priority, has_mesh_bbox, cx, cy, cz, min_y, radius_y, width_x)
    # priority 0 = WHEEL_* mesh, 1 = DISC_*/HUB_* mesh, 2 = WHEEL_* dummy origin
    corners: Dict[str, Tuple[int, bool, float, float, float, float, float, float]] = {}

    def record_corner(corner: str, prio: int, has_mesh: bool, cx: float, cy: float, cz: float, min_y: float, rad: float, wid: float) -> None:
        prev = corners.get(corner)
        if prev is None or prio < prev[0]:
            corners[corner] = (prio, has_mesh, cx, cy, cz, min_y, rad, wid)

    def scan(node: Kn5Node, parent_world: Tuple[float, ...]) -> None:
        world = _mat4_mul(parent_world, node.matrix) if node.node_class == 1 else parent_world
        uname = node.name.strip()
        m_wh = _CAR_WHEEL_CORNER_RE.search(uname)
        if m_wh and "BLUR" not in uname.upper():
            corner = m_wh.group(1).upper()
            pts_chunks = _collect_subtree_world_points(node, parent_world, skip_blur=True)
            if not pts_chunks:
                pts_chunks = _collect_subtree_world_points(node, parent_world, skip_blur=False)
            if pts_chunks:
                pts = np.vstack(pts_chunks)
                mn = pts.min(axis=0)
                mx = pts.max(axis=0)
                rad_y = 0.5 * float(mx[1] - mn[1])
                wid_x = float(mx[0] - mn[0])
                if rad_y >= 0.15:
                    record_corner(
                        corner, 0, True,
                        0.5 * float(mn[0] + mx[0]),
                        0.5 * float(mn[1] + mx[1]),
                        0.5 * float(mn[2] + mx[2]),
                        float(mn[1]),
                        rad_y,
                        wid_x,
                    )
                else:
                    tx, ty, tz = _mat4_translation(world)
                    record_corner(corner, 2, False, tx, ty, tz, ty, 0.0, 0.0)
            else:
                tx, ty, tz = _mat4_translation(world)
                record_corner(corner, 2, False, tx, ty, tz, ty, 0.0, 0.0)
            return

        m_hub = _CAR_HUB_CORNER_RE.search(uname)
        if m_hub and "BLUR" not in uname.upper():
            corner = m_hub.group(1).upper()
            pts_chunks = _collect_subtree_world_points(node, parent_world, skip_blur=True)
            if pts_chunks:
                pts = np.vstack(pts_chunks)
                mn = pts.min(axis=0)
                mx = pts.max(axis=0)
                record_corner(
                    corner, 1, False,
                    0.5 * float(mn[0] + mx[0]),
                    0.5 * float(mn[1] + mx[1]),
                    0.5 * float(mn[2] + mx[2]),
                    float(mn[1]),
                    0.0,
                    0.0,
                )

        for ch in node.children:
            scan(ch, world)

    scan(kn5.root, IDENTITY_MAT4)

    front_cs = [corners[c] for c in ("LF", "RF") if c in corners]
    rear_cs = [corners[c] for c in ("LR", "RR") if c in corners]

    if front_cs and rear_cs:
        z_front = float(np.mean([c[4] for c in front_cs]))
        z_rear = float(np.mean([c[4] for c in rear_cs]))
        wb = abs(z_front - z_rear)
        if 1.0 <= wb <= 5.5:
            geom.wheelbase_mm = int(round(wb * 1000.0))
            z_mid = 0.5 * (z_front + z_rear)

            x_mids: List[float] = []
            if "LF" in corners and "RF" in corners:
                ft = abs(corners["LF"][2] - corners["RF"][2])
                if 0.8 <= ft <= 2.6:
                    geom.front_track_mm = int(round(ft * 1000.0))
                    x_mids.append(0.5 * (corners["LF"][2] + corners["RF"][2]))
            if "LR" in corners and "RR" in corners:
                rt = abs(corners["LR"][2] - corners["RR"][2])
                if 0.8 <= rt <= 2.6:
                    geom.rear_track_mm = int(round(rt * 1000.0))
                    x_mids.append(0.5 * (corners["LR"][2] + corners["RR"][2]))
            x_mid = float(np.mean(x_mids)) if x_mids else 0.0
            if abs(x_mid) < 1e-4:
                x_mid = 0.0

            # Measure visual wheel radii/widths when WHEEL_* meshes are present
            f_mesh = [c for c in front_cs if c[0] == 0 and c[1]]
            r_mesh = [c for c in rear_cs if c[0] == 0 and c[1]]
            if f_mesh:
                geom.front_wheel_radius_m = float(np.mean([c[6] for c in f_mesh]))
                geom.front_wheel_width_m = float(np.mean([c[7] for c in f_mesh]))
            if r_mesh:
                geom.rear_wheel_radius_m = float(np.mean([c[6] for c in r_mesh]))
                geom.rear_wheel_width_m = float(np.mean([c[7] for c in r_mesh]))

            # Compute ground Y plane from wheel tire bottoms (or hub center - tire radius fallback)
            y_grounds: List[float] = []
            if f_mesh:
                y_grounds.append(float(np.mean([c[5] for c in f_mesh])))
            else:
                r_f = (car_data.front_tire_radius_m if (car_data and car_data.front_tire_radius_m) else 0.33)
                y_grounds.append(float(np.mean([c[3] for c in front_cs])) - r_f)
            if r_mesh:
                y_grounds.append(float(np.mean([c[5] for c in r_mesh])))
            else:
                r_r = (car_data.rear_tire_radius_m if (car_data and car_data.rear_tire_radius_m) else 0.33)
                y_grounds.append(float(np.mean([c[3] for c in rear_cs])) - r_r)

            y_ground = float(np.mean(y_grounds))
            if abs(y_ground) < 1e-4:
                y_ground = 0.0
            if abs(z_mid) < 1e-4:
                z_mid = 0.0

            offset = (-x_mid, -y_ground, -z_mid)
            geom.offset_xyz = offset
            geom.recentered = True
            return (offset, geom)

    # Fallback: populate wheelbase/track from suspensions.ini when KN5 lacks 4 wheel corners
    if car_data is not None:
        if car_data.wheelbase_m and 1.0 <= car_data.wheelbase_m <= 5.5:
            geom.wheelbase_mm = int(round(car_data.wheelbase_m * 1000.0))
        if car_data.front_track_m and 0.8 <= car_data.front_track_m <= 2.6:
            geom.front_track_mm = int(round(car_data.front_track_m * 1000.0))
        if car_data.rear_track_m and 0.8 <= car_data.rear_track_m <= 2.6:
            geom.rear_track_mm = int(round(car_data.rear_track_m * 1000.0))
    return ((0.0, 0.0, 0.0), geom)


def _raycast_triangles_axis(
    origin: Tuple[float, float, float],
    direction: Tuple[float, float, float],
    v0: np.ndarray,
    v1: np.ndarray,
    v2: np.ndarray,
    tri_min: np.ndarray,
    tri_max: np.ndarray,
    min_dist: float,
    max_dist: float,
) -> Optional[float]:
    """Fast AABB-filtered vectorized Moller-Trumbore ray-triangle hit distance along an axis."""
    if len(v0) == 0:
        return None
    ox, oy, oz = origin
    dx, dy, dz = direction
    eps = 1e-4

    if abs(dz) > 0.5:
        mask = (
            (tri_max[:, 0] >= ox - eps) & (tri_min[:, 0] <= ox + eps)
            & (tri_max[:, 1] >= oy - eps) & (tri_min[:, 1] <= oy + eps)
        )
        if dz > 0:
            mask &= (tri_max[:, 2] >= oz + min_dist) & (tri_min[:, 2] <= oz + max_dist)
        else:
            mask &= (tri_min[:, 2] <= oz - min_dist) & (tri_max[:, 2] >= oz - max_dist)
    elif abs(dy) > 0.5:
        mask = (
            (tri_max[:, 0] >= ox - eps) & (tri_min[:, 0] <= ox + eps)
            & (tri_max[:, 2] >= oz - eps) & (tri_min[:, 2] <= oz + eps)
        )
        if dy > 0:
            mask &= (tri_max[:, 1] >= oy + min_dist) & (tri_min[:, 1] <= oy + max_dist)
        else:
            mask &= (tri_min[:, 1] <= oy - min_dist) & (tri_max[:, 1] >= oy - max_dist)
    else:
        mask = np.ones(len(v0), dtype=bool)

    if not np.any(mask):
        return None

    a0 = v0[mask]
    e1 = v1[mask] - a0
    e2 = v2[mask] - a0
    d_vec = np.array([dx, dy, dz], dtype=np.float64)
    h = np.cross(d_vec, e2)
    det = np.einsum("ij,ij->i", e1, h)
    valid = np.abs(det) > 1e-7
    if not np.any(valid):
        return None

    a0 = a0[valid]
    e1 = e1[valid]
    e2 = e2[valid]
    h = h[valid]
    inv_det = 1.0 / det[valid]

    s = np.array([ox, oy, oz], dtype=np.float64) - a0
    u = inv_det * np.einsum("ij,ij->i", s, h)
    in_u = (u >= -1e-4) & (u <= 1.0 + 1e-4)
    if not np.any(in_u):
        return None

    e1 = e1[in_u]
    e2 = e2[in_u]
    s = s[in_u]
    inv_det = inv_det[in_u]
    u = u[in_u]

    q = np.cross(s, e1)
    v = inv_det * (q @ d_vec)
    in_v = (v >= -1e-4) & ((u + v) <= 1.0 + 1e-4)
    if not np.any(in_v):
        return None

    t = inv_det[in_v] * np.einsum("ij,ij->i", e2[in_v], q[in_v])
    in_t = (t >= min_dist) & (t <= max_dist)
    if not np.any(in_t):
        return None
    return float(t[in_t].min())


def _validate_and_adjust_seat(
    seat: Tuple[float, float, float],
    opaque_tri_chunks: List[Tuple[np.ndarray, np.ndarray, np.ndarray]],
) -> Tuple[Tuple[float, float, float], Optional[str]]:
    """Ensure [cockpit] seat has >=0.18m backrest clearance (-Z) and clear +Z sightline over nose/fairing."""
    if not opaque_tri_chunks:
        return (seat, None)

    v0 = np.vstack([c[0] for c in opaque_tri_chunks])
    v1 = np.vstack([c[1] for c in opaque_tri_chunks])
    v2 = np.vstack([c[2] for c in opaque_tri_chunks])
    tri_min = np.minimum(np.minimum(v0, v1), v2)
    tri_max = np.maximum(np.maximum(v0, v1), v2)

    sx, sy, sz = seat
    orig = seat

    def min_backrest_dist(x: float, y: float, z: float) -> Optional[float]:
        hits: List[float] = []
        for ox, oy in ((x, y), (x - 0.05, y), (x + 0.05, y), (x, y - 0.04)):
            d = _raycast_triangles_axis((ox, oy, z), (0.0, 0.0, -1.0), v0, v1, v2, tri_min, tri_max, 0.005, 0.25)
            if d is not None:
                hits.append(d)
        return min(hits) if hits else None

    def forward_blocked(x: float, y: float, z: float) -> bool:
        for oy in (y, y - 0.02):
            d = _raycast_triangles_axis((x, oy, z), (0.0, 0.0, 1.0), v0, v1, v2, tri_min, tri_max, 0.25, 2.5)
            if d is not None:
                return True
        return False

    # 1. Backrest clearance: keep >= 0.18 m in front of opaque seatback (near plane is 0.10 m)
    d_back = min_backrest_dist(sx, sy, sz)
    if d_back is not None and d_back < 0.18:
        nudge_z = min(0.25, (0.18 - d_back) + 0.005)
        # Do not push the head into a forward structure (dash/windscreen frame) closer than 0.15 m
        d_fwd_near = _raycast_triangles_axis((sx, sy, sz), (0.0, 0.0, 1.0), v0, v1, v2, tri_min, tri_max, 0.05, 0.45)
        if d_fwd_near is not None:
            nudge_z = min(nudge_z, max(0.0, d_fwd_near - 0.18))
        sz += nudge_z

    # 2. Forward +Z sightline clearance over nose cone / fairing / cowling
    d_roof = _raycast_triangles_axis((sx, sy, sz), (0.0, 1.0, 0.0), v0, v1, v2, tri_min, tri_max, 0.05, 1.5)
    max_safe_y = (sy + max(0.0, d_roof - 0.12)) if d_roof is not None else (sy + 0.18)

    if forward_blocked(sx, sy, sz):
        cur_y = sy
        cleared = False
        for _ in range(18):
            nxt_y = cur_y + 0.01
            if nxt_y > max_safe_y + 1e-5:
                break
            cur_y = nxt_y
            if not forward_blocked(sx, cur_y, sz):
                # Add +0.02 m vertical breathing room when headroom permits
                cur_y = min(max_safe_y, cur_y + 0.02)
                cleared = True
                break
        if cleared:
            sy = cur_y

    # 3. Re-check backrest clearance after any vertical lift (slanted headrest)
    d_back2 = min_backrest_dist(sx, sy, sz)
    if d_back2 is not None and d_back2 < 0.18:
        nudge_z2 = min(0.15, (0.18 - d_back2) + 0.005)
        d_fwd_near2 = _raycast_triangles_axis((sx, sy, sz), (0.0, 0.0, 1.0), v0, v1, v2, tri_min, tri_max, 0.05, 0.45)
        if d_fwd_near2 is not None:
            nudge_z2 = min(nudge_z2, max(0.0, d_fwd_near2 - 0.18))
        sz += nudge_z2

    adjusted = (sx, sy, sz)
    delta = math.sqrt((sx - orig[0]) ** 2 + (sy - orig[1]) ** 2 + (sz - orig[2]) ** 2)
    if delta >= 0.005:
        note = (
            f"Adjusted [cockpit] seat from ({orig[0]:.3f}, {orig[1]:.3f}, {orig[2]:.3f}) "
            f"to ({sx:.3f}, {sy:.3f}, {sz:.3f}) for backrest/sightline clearance."
        )
        return (adjusted, note)
    return (orig, None)


def _is_opaque_non_glass_mat(builder: _GlbBuilder, mat_idx: Optional[int]) -> bool:
    if mat_idx is None or mat_idx < 0 or mat_idx >= len(builder._materials):
        return True
    m = builder._materials[mat_idx]
    if m.get("alphaMode") in ("BLEND", "MASK"):
        return False
    ml = str(m.get("name", "")).lower()
    if any(tok in ml for tok in ("glass", "window", "vetro", "vetri", "windscreen", "windshield")):
        return False
    return True


def _extract_world_tris(
    positions: Sequence[Tuple[float, float, float]],
    indices: Sequence[int],
    world: Sequence[float],
) -> Optional[Tuple[np.ndarray, np.ndarray, np.ndarray]]:
    idx_raw = np.asarray(indices, dtype=np.int64).ravel()
    tri_count = len(idx_raw) // 3
    if tri_count <= 0 or not positions:
        return None
    tris = idx_raw[: tri_count * 3].reshape(-1, 3)
    vc = len(positions)
    valid = (
        (tris[:, 0] >= 0) & (tris[:, 0] < vc)
        & (tris[:, 1] >= 0) & (tris[:, 1] < vc)
        & (tris[:, 2] >= 0) & (tris[:, 2] < vc)
        & (tris[:, 0] != tris[:, 1]) & (tris[:, 1] != tris[:, 2]) & (tris[:, 2] != tris[:, 0])
    )
    tris = tris[valid]
    if len(tris) == 0:
        return None
    uniq, remap = np.unique(tris.ravel(), return_inverse=True)
    pos_c = np.asarray(positions, dtype=np.float64)[uniq]
    pos_w = _transform_points_world(pos_c, world)
    rtris = remap.reshape(-1, 3)
    return (pos_w[rtris[:, 0]], pos_w[rtris[:, 1]], pos_w[rtris[:, 2]])


def _emit_kn5_subtree_local(
    node: Kn5Node,
    parent_local: Tuple[float, ...],
    builder: _GlbBuilder,
    kn5: Kn5File,
    resolver: _MaterialTexResolver,
    mat_cache: Dict[int, int],
    report: ConversionReport,
    out_children: List[int],
    skip_names: Sequence[re.Pattern] = (),
    skip_cpitparts_lr: bool = False,
    opaque_tri_chunks: Optional[List[Tuple[np.ndarray, np.ndarray, np.ndarray]]] = None,
) -> None:
    """Emit meshes in a subtree relative to a local pivot (e.g. steering_wheel or interior)."""
    if not node.active or _should_strip_car_node(node.name, skip_cpitparts_lr=skip_cpitparts_lr):
        return
    for pat in skip_names:
        if pat.match(node.name.strip()):
            return

    local_m = _mat4_mul(parent_local, node.matrix) if node.node_class == 1 else parent_local
    if node.node_class in (2, 3) and node.is_visible and node.is_renderable and node.positions and len(node.indices) >= 3:
        mat_idx = resolver.resolve_material(kn5, node.material_id, mat_cache)
        mesh_idx = builder.add_mesh(
            name=node.name or "mesh",
            positions=node.positions,
            normals=node.normals,
            uvs=node.uvs,
            indices=node.indices,
            material_idx=mat_idx,
            report=report,
        )
        if mesh_idx is not None:
            report.meshes_written += 1
            n_idx = builder.add_node(name=node.name or "mesh", matrix=local_m, mesh_idx=mesh_idx, is_root=False)
            out_children.append(n_idx)
            if opaque_tri_chunks is not None and _is_opaque_non_glass_mat(builder, mat_idx):
                tri_c = _extract_world_tris(node.positions, node.indices, local_m)
                if tri_c is not None:
                    opaque_tri_chunks.append(tri_c)

    for ch in node.children:
        _emit_kn5_subtree_local(
            ch, local_m, builder, kn5, resolver, mat_cache, report, out_children,
            skip_names=skip_names, skip_cpitparts_lr=skip_cpitparts_lr,
            opaque_tri_chunks=opaque_tri_chunks,
        )


def convert_car_kn5_to_glb(
    kn5: Kn5File,
    out_path: Path | str,
    max_tex_dim: int = 1024,
    lod_kn5s: Optional[Dict[str, Kn5File]] = None,
    car_data: Optional[CarData] = None,
) -> ConversionReport:
    """Convert an Assetto Corsa car .kn5 (and optional lod1/lod2 .kn5s) to a GT4 Revisited .glb."""
    report = ConversionReport()
    builder = _GlbBuilder()
    resolver = _MaterialTexResolver(
        builder, max_tex_dim=max_tex_dim, report=report, is_car=True, dedup_materials=False
    )
    resolver.register_kn5_textures(kn5)
    mat_cache: Dict[int, int] = {}

    offset_xyz, car_geom = _measure_car_wheels(kn5, car_data=car_data)
    root_offset_mat = (
        _mat4_translate(*offset_xyz)
        if any(abs(v) > 1e-6 for v in offset_xyz)
        else IDENTITY_MAT4
    )
    skip_cpitparts_lr = _has_cockpit_hr(kn5.root)

    steer_nodes: List[Tuple[Kn5Node, Tuple[float, ...]]] = []
    interior_nodes: List[Tuple[Kn5Node, Tuple[float, ...]]] = []
    body_points_world: List[np.ndarray] = []
    opaque_tri_chunks: List[Tuple[np.ndarray, np.ndarray, np.ndarray]] = []
    body_has_interior_mesh = False

    def walk_body(node: Kn5Node, parent_world: Tuple[float, ...]) -> None:
        nonlocal body_has_interior_mesh
        if _should_strip_car_node(node.name, skip_cpitparts_lr=skip_cpitparts_lr):
            return
        world = _mat4_mul(parent_world, node.matrix) if node.node_class == 1 else parent_world

        uname = node.name.strip()
        # AC routinely stores COCKPIT_HR / STEER_HR with active=False (toggled at runtime in cockpit view).
        if _CAR_STEER_RE.match(uname):
            steer_nodes.append((node, world))
            return
        if _CAR_INTERIOR_RE.match(uname):
            interior_nodes.append((node, world))
            # Also scan inside COCKPIT_HR for a nested STEER_HR so the steering wheel stays separate!
            _find_nested_steer(node, world, steer_nodes)
            return

        if not node.active:
            return

        if node.node_class in (2, 3) and node.is_visible and node.is_renderable and node.positions and len(node.indices) >= 3:
            mat_idx = resolver.resolve_material(kn5, node.material_id, mat_cache)
            mesh_idx = builder.add_mesh(
                name=node.name or "body_part",
                positions=node.positions,
                normals=node.normals,
                uvs=node.uvs,
                indices=node.indices,
                material_idx=mat_idx,
                report=report,
            )
            if mesh_idx is not None:
                report.meshes_written += 1
                builder.add_node(name=node.name or "body_part", matrix=world, mesh_idx=mesh_idx, is_root=True)
                if _CAR_INTERIOR_HINT_RE.search(uname):
                    body_has_interior_mesh = True
                idx_arr = np.asarray(node.indices, dtype=np.int64).ravel()
                vc = len(node.positions)
                valid_i = idx_arr[(idx_arr >= 0) & (idx_arr < vc)]
                if len(valid_i) > 0:
                    uniq_i = np.unique(valid_i)
                    body_points_world.append(
                        _transform_points_world(np.asarray(node.positions, dtype=np.float64)[uniq_i], world)
                    )
                if _is_opaque_non_glass_mat(builder, mat_idx):
                    tri_c = _extract_world_tris(node.positions, node.indices, world)
                    if tri_c is not None:
                        opaque_tri_chunks.append(tri_c)

        for ch in node.children:
            walk_body(ch, world)

    def _find_nested_steer(
        node: Kn5Node,
        node_world: Tuple[float, ...],
        found: List[Tuple[Kn5Node, Tuple[float, ...]]],
    ) -> None:
        for ch in node.children:
            if _should_strip_car_node(ch.name, skip_cpitparts_lr=skip_cpitparts_lr):
                continue
            ch_world = _mat4_mul(node_world, ch.matrix) if ch.node_class == 1 else node_world
            if _CAR_STEER_RE.match(ch.name.strip()):
                found.append((ch, ch_world))
            else:
                _find_nested_steer(ch, ch_world, found)

    walk_body(kn5.root, root_offset_mat)

    # Prefer HR over LR when both exist
    steer_nodes.sort(key=lambda pair: (0 if pair[0].name.strip().upper().endswith("_HR") else 1))
    interior_nodes.sort(key=lambda pair: (0 if pair[0].name.strip().upper().endswith("_HR") else 1))

    # Emit steering_wheel with pivot preserved at local (0,0,0)
    if steer_nodes:
        steer_node, steer_world = steer_nodes[0]
        children: List[int] = []
        # Children of STEER_HR start from IDENTITY so pivot stays at (0,0,0)
        if steer_node.node_class in (2, 3) and steer_node.positions and len(steer_node.indices) >= 3:
            mat_idx = resolver.resolve_material(kn5, steer_node.material_id, mat_cache)
            m_idx = builder.add_mesh(
                name="steering_wheel_mesh",
                positions=steer_node.positions,
                normals=steer_node.normals,
                uvs=steer_node.uvs,
                indices=steer_node.indices,
                material_idx=mat_idx,
                report=report,
            )
            if m_idx is not None:
                report.meshes_written += 1
                builder.add_node(name="steering_wheel", matrix=steer_world, mesh_idx=m_idx, is_root=True)
                report.has_steering_wheel = True
        else:
            for ch in steer_node.children:
                _emit_kn5_subtree_local(
                    ch, IDENTITY_MAT4, builder, kn5, resolver, mat_cache, report, children,
                    skip_cpitparts_lr=skip_cpitparts_lr,
                )
            if children:
                builder.add_node(name="steering_wheel", matrix=steer_world, children=children, is_root=True)
                report.has_steering_wheel = True

    # Emit interior (preferring COCKPIT_HR over COCKPIT_LR to avoid z-fighting in VR),
    # skipping any nested STEER_HR already extracted above.
    if interior_nodes:
        int_children: List[int] = []
        hr_emitted = False
        for int_node, int_world in interior_nodes:
            uname_upper = int_node.name.strip().upper()
            if hr_emitted and uname_upper.endswith("_LR"):
                continue
            before = len(int_children)
            if int_node.node_class in (2, 3) and int_node.positions and len(int_node.indices) >= 3:
                mat_idx = resolver.resolve_material(kn5, int_node.material_id, mat_cache)
                m_idx = builder.add_mesh(
                    name=int_node.name or "interior_mesh",
                    positions=int_node.positions,
                    normals=int_node.normals,
                    uvs=int_node.uvs,
                    indices=int_node.indices,
                    material_idx=mat_idx,
                    report=report,
                )
                if m_idx is not None:
                    report.meshes_written += 1
                    int_children.append(builder.add_node(name=int_node.name or "interior_mesh", matrix=int_world, mesh_idx=m_idx, is_root=False))
                    if _is_opaque_non_glass_mat(builder, mat_idx):
                        tri_c = _extract_world_tris(int_node.positions, int_node.indices, int_world)
                        if tri_c is not None:
                            opaque_tri_chunks.append(tri_c)
            else:
                for ch in int_node.children:
                    _emit_kn5_subtree_local(
                        ch, int_world, builder, kn5, resolver, mat_cache, report, int_children,
                        skip_names=(_CAR_STEER_RE,), skip_cpitparts_lr=skip_cpitparts_lr,
                        opaque_tri_chunks=opaque_tri_chunks,
                    )
            if uname_upper.endswith("_HR") and len(int_children) > before:
                hr_emitted = True
        if int_children:
            builder.add_node(name="interior", children=int_children, is_root=True)
            report.has_interior = True

    if not report.has_interior and (report.has_steering_wheel or body_has_interior_mesh):
        report.has_interior = True

    # Derive real recentered body dimensions (length, width, height, ride_height)
    if body_points_world:
        all_b = np.vstack(body_points_world)
        mn_b = all_b.min(axis=0)
        mx_b = all_b.max(axis=0)
        ext_x = float(mx_b[0] - mn_b[0])
        ext_y = float(mx_b[1] - mn_b[1])
        ext_z = float(mx_b[2] - mn_b[2])
        if ext_y > 0.4 and ext_z > 1.5 and ext_x > 0.8:
            car_geom.length_mm = int(round(ext_z * 1000.0))
            car_geom.width_mm = int(round(ext_x * 1000.0))
            car_geom.height_mm = int(round(max(float(mx_b[1]), ext_y) * 1000.0))
            above_ground = all_b[:, 1][all_b[:, 1] >= 0.015]
            if len(above_ground) > 0:
                rh_m = float(np.percentile(above_ground, 2.0))
                car_geom.ride_height_mm = int(max(40, min(200, round(rh_m * 1000.0))))

    # Translate and validate [cockpit] seat against opaque body + interior geometry
    if car_data is not None and car_data.driver_eyes is not None:
        ox, oy, oz = offset_xyz
        shifted_seat = (
            car_data.driver_eyes[0] + ox,
            car_data.driver_eyes[1] + oy,
            car_data.driver_eyes[2] + oz,
        )
        adj_seat, seat_note = _validate_and_adjust_seat(shifted_seat, opaque_tri_chunks)
        car_geom.adjusted_seat = adj_seat
        if seat_note:
            report.warnings.append(seat_note)

    report.car_geometry = car_geom

    # Emit native AC car LODs (_lod_b/_lod_1 -> lod1, _lod_c/_lod_2 -> lod2) matching gltf.cpp separate_lods
    if lod_kn5s:
        for lod_name in ("lod1", "lod2"):
            lod_kn5 = lod_kn5s.get(lod_name)
            if lod_kn5 is None:
                continue
            resolver.register_kn5_textures(lod_kn5)
            lod_mat_cache: Dict[int, int] = {}
            lod_children: List[int] = []
            lod_skip_lr = _has_cockpit_hr(lod_kn5.root)
            _emit_kn5_subtree_local(
                lod_kn5.root, root_offset_mat, builder, lod_kn5, resolver, lod_mat_cache, report, lod_children,
                skip_cpitparts_lr=lod_skip_lr,
            )
            if lod_children:
                builder.add_node(name=lod_name, children=lod_children, is_root=True)
                report.lods_written.append(lod_name)

    Path(out_path).write_bytes(builder.to_glb_bytes())
    return report


# ---- Track conversion --------------------------------------------------------------

_TRACK_COL_RULES: List[Tuple[re.Pattern, str, int]] = [
    # (pattern, gt4_prefix, priority: lower = higher priority kept during simplification)
    (re.compile(r"^[0-9]+(ROAD|ASPH|TARM|TRM)", re.IGNORECASE), "COL_ASPHALT_", 0),
    (re.compile(r"^[0-9]+PIT", re.IGNORECASE), "COL_PIT_", 0),
    (re.compile(r"^[0-9]+(KERB|CURB|KRB|CRB)", re.IGNORECASE), "COL_CURB_", 1),
    (re.compile(r"^[0-9]+(CONC|CNC)", re.IGNORECASE), "COL_CONCRETE_", 1),
    (re.compile(r"^[0-9]+(SAND|GRAVEL|GRV)", re.IGNORECASE), "COL_GRAVEL_", 2),
    (re.compile(r"^[0-9]+DIRT", re.IGNORECASE), "COL_DIRT_", 2),
    (re.compile(r"^[0-9]+(GRASS|GRS|TURF)", re.IGNORECASE), "COL_GRASS_", 3),
    (re.compile(r"^[0-9]+(SNOW|ICE)", re.IGNORECASE), "COL_SNOW_", 2),
]

_TRACK_WALL_RE = re.compile(r"^[0-9]*WALL", re.IGNORECASE)
_AC_START_RE = re.compile(r"^AC_START_(\d+)$", re.IGNORECASE)
_AC_TIME_LR_RE = re.compile(r"^AC_TIME_(\d+)_(L|R)$", re.IGNORECASE)
_AC_TIME_SINGLE_RE = re.compile(r"^AC_TIME_(\d+)$", re.IGNORECASE)


def _classify_surface_ini_entry(
    key: str,
    is_pitlane: bool,
    is_valid_track: bool,
    friction: float,
    dirt_additive: float,
    wav: str,
) -> Tuple[str, int]:
    """Map an AC surfaces.ini [SURFACE_N] entry to (gt4_prefix, priority)."""
    ku = key.upper()
    wl = wav.lower()
    if is_pitlane or "PIT" in ku:
        return ("COL_PIT_", 0)
    if any(tok in ku for tok in ("KERB", "CURB", "KRB", "CRB")) or "kerb" in wl:
        return ("COL_CURB_", 1)
    if any(tok in ku for tok in ("SAND", "GRAVEL", "GRV")) or "sand" in wl or "gravel" in wl:
        return ("COL_GRAVEL_", 2)
    if "DIRT" in ku or "dirt" in wl:
        return ("COL_DIRT_", 2)
    if any(tok in ku for tok in ("GRASS", "GRS", "TURF", "CARPET", "CRP")) or "grass" in wl or "turf" in wl:
        return ("COL_GRASS_", 3)
    if any(tok in ku for tok in ("SNOW", "ICE")):
        return ("COL_SNOW_", 2)
    if any(tok in ku for tok in ("CONC", "CNC")):
        return ("COL_CONCRETE_", 1)
    if is_valid_track or friction >= 0.90:
        return ("COL_ASPHALT_", 0)
    if dirt_additive >= 0.3 or friction < 0.70:
        return ("COL_GRASS_", 3)
    return ("COL_ASPHALT_", 1)


def parse_surfaces_ini_text(text: str) -> List[Tuple[re.Pattern, str, int]]:
    """Parse AC surfaces.ini content into (pattern, gt4_prefix, priority) collision rules."""
    cfg = configparser.ConfigParser(strict=False, interpolation=None)
    cfg.read_string(text)
    raw_rules: List[Tuple[str, str, int]] = []
    seen_keys: set[str] = set()
    for section in cfg.sections():
        if not section.upper().startswith("SURFACE_"):
            continue
        key = cfg.get(section, "KEY", fallback="").strip()
        if not key or key.upper() in seen_keys:
            continue
        seen_keys.add(key.upper())
        try:
            is_pit = int(float(cfg.get(section, "IS_PITLANE", fallback="0").strip() or "0")) != 0
        except ValueError:
            is_pit = False
        try:
            is_valid = int(float(cfg.get(section, "IS_VALID_TRACK", fallback="1").strip() or "1")) != 0
        except ValueError:
            is_valid = True
        try:
            friction = float(cfg.get(section, "FRICTION", fallback="0.96").strip() or "0.96")
        except ValueError:
            friction = 0.96
        try:
            dirt = float(cfg.get(section, "DIRT_ADDITIVE", fallback="0").strip() or "0")
        except ValueError:
            dirt = 0.0
        wav = cfg.get(section, "WAV", fallback="").strip()
        prefix, prio = _classify_surface_ini_entry(key, is_pit, is_valid, friction, dirt, wav)
        raw_rules.append((key, prefix, prio))

    # Match longest KEY first (e.g. ASPH-SPA_BLACK before ASPH)
    raw_rules.sort(key=lambda r: len(r[0]), reverse=True)
    return [
        (re.compile(rf"^[0-9]+{re.escape(key)}", re.IGNORECASE), prefix, prio)
        for key, prefix, prio in raw_rules
    ]


def _classify_track_col(
    name: str,
    extra_rules: Sequence[Tuple[re.Pattern, str, int]] = (),
) -> Optional[Tuple[str, int]]:
    for pat, prefix, prio in extra_rules:
        if pat.match(name):
            return (prefix, prio)
    for pat, prefix, prio in _TRACK_COL_RULES:
        if pat.match(name):
            return (prefix, prio)
    return None


@dataclass
class _ColEntry:
    gt4_name: str
    prefix: str
    priority: int
    world: Tuple[float, ...]
    positions: List[Tuple[float, float, float]]
    indices: List[int]

    @property
    def tri_count(self) -> int:
        return len(self.indices) // 3


def _transform_points_world(positions: Sequence[Tuple[float, float, float]], world: Sequence[float]) -> np.ndarray:
    """Transform local positions to world space using column-major 4x4 matrix."""
    pts = np.asarray(positions, dtype=np.float64)
    if _mat4_is_identity(world):
        return pts
    m = np.asarray(world, dtype=np.float64).reshape(4, 4)
    # Column-major m: row k is column k of the mathematical matrix -> pts @ m[:3, :3] + m[3, :3]
    return pts @ m[:3, :3] + m[3, :3]


def _filter_walkable_faces(verts: np.ndarray, faces: np.ndarray) -> np.ndarray:
    """Drop degenerate and near-vertical triangles (matches gltf_course.cpp |ny/nl| < 0.05)."""
    if len(faces) == 0:
        return np.zeros(0, dtype=bool)
    p0 = verts[faces[:, 0]]
    p1 = verts[faces[:, 1]]
    p2 = verts[faces[:, 2]]
    u = p1 - p0
    v = p2 - p0
    n = np.cross(u, v)
    nl = np.linalg.norm(n, axis=1)
    return (nl >= 1e-6) & (np.abs(n[:, 1]) >= 0.05 * nl)


def _orient_faces_up(verts: np.ndarray, faces: np.ndarray) -> np.ndarray:
    """Ensure every triangle's (p1 - p0) x (p2 - p0) points +Y (matches GT4 RNW4 contract)."""
    if len(faces) == 0:
        return faces
    p0 = verts[faces[:, 0]]
    p1 = verts[faces[:, 1]]
    p2 = verts[faces[:, 2]]
    ny = (p1[:, 2] - p0[:, 2]) * (p2[:, 0] - p0[:, 0]) - (p1[:, 0] - p0[:, 0]) * (p2[:, 2] - p0[:, 2])
    neg = ny < 0.0
    if np.any(neg):
        out = faces.copy()
        out[neg, 1] = faces[neg, 2]
        out[neg, 2] = faces[neg, 1]
        return out
    return faces


def _compact_mesh(
    verts: np.ndarray,
    faces: np.ndarray,
    surfs: np.ndarray,
) -> Tuple[np.ndarray, np.ndarray, np.ndarray]:
    if len(faces) == 0:
        return (np.zeros((0, 3), dtype=np.float64), np.zeros((0, 3), dtype=np.int64), np.zeros(0, dtype=np.int32))
    uniq, remap = np.unique(faces.ravel(), return_inverse=True)
    return (verts[uniq], remap.reshape(-1, 3), surfs)


def _dedup_faces_keep_priority(
    faces: np.ndarray,
    surfs: np.ndarray,
    num_verts: int,
) -> Tuple[np.ndarray, np.ndarray]:
    if len(faces) == 0:
        return (faces, surfs)
    sf = np.sort(faces, axis=1)
    if num_verts < (1 << 20):
        tkeys = (sf[:, 0].astype(np.int64) << 40) | (sf[:, 1].astype(np.int64) << 20) | sf[:, 2].astype(np.int64)
        order = np.lexsort((surfs, tkeys))
        tkeys_s = tkeys[order]
        keep = np.empty(len(tkeys_s), dtype=bool)
        keep[0] = True
        keep[1:] = tkeys_s[1:] != tkeys_s[:-1]
        sel = order[keep]
    else:
        order = np.lexsort((surfs, sf[:, 2], sf[:, 1], sf[:, 0]))
        sf_s = sf[order]
        keep = np.empty(len(sf_s), dtype=bool)
        keep[0] = True
        keep[1:] = np.any(sf_s[1:] != sf_s[:-1], axis=1)
        sel = order[keep]
    return (faces[sel], surfs[sel])


def _weld_and_merge_tier(
    entries: List[_ColEntry],
    weld_eps: float = 1e-3,
) -> Tuple[np.ndarray, np.ndarray, np.ndarray, List[str], Dict[str, int]]:
    """Transform a tier's collision entries to world space, weld shared vertices, and deduplicate faces."""
    if not entries:
        return (
            np.zeros((0, 3), dtype=np.float64),
            np.zeros((0, 3), dtype=np.int64),
            np.zeros(0, dtype=np.int32),
            [],
            {},
        )
    prefix_prio: Dict[str, int] = {}
    for e in entries:
        if e.prefix not in prefix_prio or e.priority < prefix_prio[e.prefix]:
            prefix_prio[e.prefix] = e.priority
    ordered_prefixes = sorted(prefix_prio.keys(), key=lambda p: (prefix_prio[p], p))
    prefix_to_id = {p: i for i, p in enumerate(ordered_prefixes)}

    v_chunks: List[np.ndarray] = []
    f_chunks: List[np.ndarray] = []
    s_chunks: List[np.ndarray] = []
    v_offset = 0
    for e in entries:
        if len(e.indices) < 3 or not e.positions:
            continue
        wv = _transform_points_world(e.positions, e.world)
        fi = np.asarray(e.indices, dtype=np.int64).reshape(-1, 3)
        mask = _filter_walkable_faces(wv, fi)
        fi = fi[mask]
        if len(fi) == 0:
            continue
        v_chunks.append(wv)
        f_chunks.append(fi + v_offset)
        s_chunks.append(np.full(len(fi), prefix_to_id[e.prefix], dtype=np.int32))
        v_offset += len(wv)

    if not f_chunks:
        return (
            np.zeros((0, 3), dtype=np.float64),
            np.zeros((0, 3), dtype=np.int64),
            np.zeros(0, dtype=np.int32),
            ordered_prefixes,
            prefix_prio,
        )

    verts = np.vstack(v_chunks)
    faces = np.vstack(f_chunks)
    surfs = np.concatenate(s_chunks)

    # Weld shared vertices within weld_eps (e.g. 1 mm) so gltf_course.cpp and edge-collapse see a manifold mesh
    q = np.rint(verts / weld_eps).astype(np.int64)
    q -= q.min(axis=0)
    q_c = np.ascontiguousarray(q)
    q_view = q_c.view([("x", np.int64), ("y", np.int64), ("z", np.int64)]).ravel()
    _, first_idx, inv = np.unique(q_view, return_index=True, return_inverse=True)
    k = len(first_idx)
    if k < len(verts):
        counts = np.bincount(inv, minlength=k).astype(np.float64)
        new_v = np.empty((k, 3), dtype=np.float64)
        new_v[:, 0] = np.bincount(inv, weights=verts[:, 0], minlength=k) / counts
        new_v[:, 1] = np.bincount(inv, weights=verts[:, 1], minlength=k) / counts
        new_v[:, 2] = np.bincount(inv, weights=verts[:, 2], minlength=k) / counts
        verts = new_v
        faces = inv[faces]

    non_deg = (faces[:, 0] != faces[:, 1]) & (faces[:, 1] != faces[:, 2]) & (faces[:, 2] != faces[:, 0])
    faces = faces[non_deg]
    surfs = surfs[non_deg]
    faces, surfs = _dedup_faces_keep_priority(faces, surfs, len(verts))
    walk = _filter_walkable_faces(verts, faces)
    faces = _orient_faces_up(verts, faces[walk])
    surfs = surfs[walk]
    verts, faces, surfs = _compact_mesh(verts, faces, surfs)
    return (verts, faces, surfs, ordered_prefixes, prefix_prio)


def _simplify_mesh_edge_collapse(
    verts: np.ndarray,
    faces: np.ndarray,
    surfs: np.ndarray,
    max_verts: int,
    max_tris: int,
) -> Tuple[np.ndarray, np.ndarray, np.ndarray]:
    """Topology- and boundary-preserving vectorized manifold edge collapse for smooth track surfaces.

    Guarantees zero holes, zero overlapping faces, preserved road edges, and low-curvature priority.
    """
    if len(faces) <= max_tris and len(verts) <= max_verts:
        return (verts, faces, surfs)

    verts = verts.copy()
    faces = _orient_faces_up(verts, faces.copy())
    surfs = surfs.copy()

    min_dot_thresholds = (0.96, 0.90, 0.80)
    thresh_idx = 0

    for _pass in range(48):
        n_v = len(verts)
        n_f = len(faces)
        if n_f <= max_tris and n_v <= max_verts:
            break
        if n_f == 0 or n_v < 4:
            break

        # Face unit normals
        p0 = verts[faces[:, 0]]
        p1 = verts[faces[:, 1]]
        p2 = verts[faces[:, 2]]
        fn = np.cross(p1 - p0, p2 - p0)
        fn_len = np.linalg.norm(fn, axis=1, keepdims=True)
        fn = fn / np.maximum(fn_len, 1e-12)

        # Undirected edges across all faces: (3*F, 2) with u < v
        e_a = np.concatenate((faces[:, 0], faces[:, 1], faces[:, 2]))
        e_b = np.concatenate((faces[:, 1], faces[:, 2], faces[:, 0]))
        e_f = np.tile(np.arange(n_f, dtype=np.int64), 3)
        u = np.minimum(e_a, e_b)
        v = np.maximum(e_a, e_b)
        ek = u * np.int64(n_v) + v

        order = np.argsort(ek, kind="mergesort")
        ek_s = ek[order]
        u_s = u[order]
        v_s = v[order]
        f_s = e_f[order]

        # Run-length encode edge multiplicity
        is_new = np.empty(len(ek_s), dtype=bool)
        is_new[0] = True
        is_new[1:] = ek_s[1:] != ek_s[:-1]
        starts = np.nonzero(is_new)[0]
        ends = np.empty_like(starts)
        ends[:-1] = starts[1:]
        ends[-1] = len(ek_s)
        deg = ends - starts

        eu = u_s[starts]
        ev = v_s[starts]

        # Boundary or non-manifold vertices (incident to any edge with deg != 2)
        is_fixed = np.zeros(n_v, dtype=bool)
        bad_e = deg != 2
        if np.any(bad_e):
            is_fixed[eu[bad_e]] = True
            is_fixed[ev[bad_e]] = True

        # Surface-seam vertices (shared between different surface prefixes)
        v_min_s = np.full(n_v, 1 << 30, dtype=np.int32)
        v_max_s = np.full(n_v, -1, dtype=np.int32)
        for col in range(3):
            np.minimum.at(v_min_s, faces[:, col], surfs)
            np.maximum.at(v_max_s, faces[:, col], surfs)
        is_fixed |= (v_min_s != v_max_s)

        # Manifold interior edges (deg == 2, same surface on both faces, at least one non-fixed endpoint)
        m2 = deg == 2
        if not np.any(m2):
            break
        s2 = starts[m2]
        f0 = f_s[s2]
        f1 = f_s[s2 + 1]
        cu = eu[m2]
        cv = ev[m2]
        same_surf = surfs[f0] == surfs[f1]
        can_move = ~(is_fixed[cu] & is_fixed[cv])
        cand_mask = same_surf & can_move
        if not np.any(cand_mask):
            break

        cu = cu[cand_mask]
        cv = cv[cand_mask]
        f0 = f0[cand_mask]
        f1 = f1[cand_mask]

        # Curvature / dihedral cost: collapse flattest, shortest edges first
        diff = verts[cv] - verts[cu]
        edge_len = np.linalg.norm(diff, axis=1)
        dihedral = np.clip(1.0 - np.einsum("ij,ij->i", fn[f0], fn[f1]), 0.0, 2.0)

        # Vertex normal spread (penalizes vertices sitting on crests/curbs/camber transitions)
        v_nrm = np.zeros((n_v, 3), dtype=np.float64)
        for col in range(3):
            np.add.at(v_nrm, faces[:, col], fn)
        v_nrm /= np.maximum(np.linalg.norm(v_nrm, axis=1, keepdims=True), 1e-12)
        v_curv = np.zeros(n_v, dtype=np.float64)
        for col in range(3):
            dot_c = np.clip(1.0 - np.einsum("ij,ij->i", fn, v_nrm[faces[:, col]]), 0.0, 2.0)
            np.maximum.at(v_curv, faces[:, col], dot_c)

        one_fixed = is_fixed[cu] | is_fixed[cv]
        cost = edge_len * (0.02 + 25.0 * dihedral + 15.0 * np.maximum(v_curv[cu], v_curv[cv]))
        cost = np.where(one_fixed, cost * 1.5, cost)

        c_order = np.argsort(cost)

        # Build vertex -> incident faces & vertex -> neighbor vertices adjacency for link + foldover check
        v_faces: List[List[int]] = [[] for _ in range(n_v)]
        v_nbrs: List[Set[int]] = [set() for _ in range(n_v)]
        f_list = faces.tolist()
        for fi_idx, (a_i, b_i, c_i) in enumerate(f_list):
            v_faces[a_i].append(fi_idx)
            v_faces[b_i].append(fi_idx)
            v_faces[c_i].append(fi_idx)
            v_nbrs[a_i].add(b_i)
            v_nbrs[a_i].add(c_i)
            v_nbrs[b_i].add(a_i)
            v_nbrs[b_i].add(c_i)
            v_nbrs[c_i].add(a_i)
            v_nbrs[c_i].add(b_i)

        need_collapses = max((n_f - max_tris + 1) // 2, n_v - max_verts)
        batch_cap = max(1, min(need_collapses, max(1, n_v // 4)))

        locked = bytearray(n_v)
        remap = np.arange(n_v, dtype=np.int64)
        new_verts = verts.copy()
        min_dot = min_dot_thresholds[thresh_idx]
        collapses = 0

        v_arr = verts
        fn_arr = fn

        for idx_c in c_order:
            a_v = int(cu[idx_c])
            b_v = int(cv[idx_c])
            if locked[a_v] or locked[b_v]:
                continue
            # Link condition: an interior manifold edge MUST have exactly 2 common neighbor vertices
            common = v_nbrs[a_v].intersection(v_nbrs[b_v])
            if len(common) != 2:
                continue

            if is_fixed[a_v]:
                keep_v, drop_v = a_v, b_v
                target_p = v_arr[keep_v]
            elif is_fixed[b_v]:
                keep_v, drop_v = b_v, a_v
                target_p = v_arr[keep_v]
            else:
                keep_v, drop_v = a_v, b_v
                target_p = 0.5 * (v_arr[a_v] + v_arr[b_v])

            tx, ty, tz = float(target_p[0]), float(target_p[1]), float(target_p[2])
            ok = True
            for fi_idx in v_faces[keep_v] + v_faces[drop_v]:
                va, vb, vc = f_list[fi_idx]
                has_k = (va == keep_v or vb == keep_v or vc == keep_v)
                has_d = (va == drop_v or vb == drop_v or vc == drop_v)
                if has_k and has_d:
                    continue  # Collapsed away
                pa = (tx, ty, tz) if (va == keep_v or va == drop_v) else (float(v_arr[va, 0]), float(v_arr[va, 1]), float(v_arr[va, 2]))
                pb = (tx, ty, tz) if (vb == keep_v or vb == drop_v) else (float(v_arr[vb, 0]), float(v_arr[vb, 1]), float(v_arr[vb, 2]))
                pc = (tx, ty, tz) if (vc == keep_v or vc == drop_v) else (float(v_arr[vc, 0]), float(v_arr[vc, 1]), float(v_arr[vc, 2]))
                ux, uy, uz = pb[0] - pa[0], pb[1] - pa[1], pb[2] - pa[2]
                vx, vy, vz = pc[0] - pa[0], pc[1] - pa[1], pc[2] - pa[2]
                nx = uy * vz - uz * vy
                ny = uz * vx - ux * vz
                nz = ux * vy - uy * vx
                nl = math.sqrt(nx * nx + ny * ny + nz * nz)
                if nl < 1e-6 or ny < 0.05 * nl:
                    ok = False
                    break
                inv_nl = 1.0 / nl
                dot_n = (nx * float(fn_arr[fi_idx, 0]) + ny * float(fn_arr[fi_idx, 1]) + nz * float(fn_arr[fi_idx, 2])) * inv_nl
                if dot_n < min_dot:
                    ok = False
                    break

            if not ok:
                continue

            remap[drop_v] = keep_v
            new_verts[keep_v] = target_p
            locked[keep_v] = 1
            locked[drop_v] = 1
            for nb in v_nbrs[keep_v]:
                locked[nb] = 1
            for nb in v_nbrs[drop_v]:
                locked[nb] = 1
            collapses += 1
            if collapses >= batch_cap:
                break

        if collapses == 0:
            if thresh_idx + 1 < len(min_dot_thresholds):
                thresh_idx += 1
                continue
            break

        faces = remap[faces]
        non_deg = (faces[:, 0] != faces[:, 1]) & (faces[:, 1] != faces[:, 2]) & (faces[:, 2] != faces[:, 0])
        faces = faces[non_deg]
        surfs = surfs[non_deg]
        verts = new_verts
        faces, surfs = _dedup_faces_keep_priority(faces, surfs, len(verts))
        walk = _filter_walkable_faces(verts, faces)
        faces = _orient_faces_up(verts, faces[walk])
        surfs = surfs[walk]
        verts, faces, surfs = _compact_mesh(verts, faces, surfs)

    return (verts, faces, surfs)


def _cluster_tier_clean_fallback(
    verts: np.ndarray,
    faces: np.ndarray,
    surfs: np.ndarray,
    max_verts: int,
    max_tris: int,
) -> Tuple[np.ndarray, np.ndarray, np.ndarray]:
    """Clean spatial vertex clustering fallback WITHOUT blind q4 gap-bridging or overlapping faces."""
    if len(faces) <= max_tris and len(verts) <= max_verts:
        return (verts, faces, surfs)
    if len(faces) == 0 or max_verts < 3 or max_tris < 1:
        return (np.zeros((0, 3), dtype=np.float64), np.zeros((0, 3), dtype=np.int64), np.zeros(0, dtype=np.int32))

    def run_cluster(cell_size: float) -> Tuple[np.ndarray, np.ndarray, np.ndarray]:
        q = np.floor(verts / cell_size).astype(np.int64)
        q -= q.min(axis=0)
        q_c = np.ascontiguousarray(q)
        view = q_c.view([("x", np.int64), ("y", np.int64), ("z", np.int64)]).ravel()
        _, first_idx, inv = np.unique(view, return_index=True, return_inverse=True)
        k = len(first_idx)
        counts = np.bincount(inv, minlength=k).astype(np.float64)
        new_v = np.empty((k, 3), dtype=np.float64)
        new_v[:, 0] = np.bincount(inv, weights=verts[:, 0], minlength=k) / counts
        new_v[:, 1] = np.bincount(inv, weights=verts[:, 1], minlength=k) / counts
        new_v[:, 2] = np.bincount(inv, weights=verts[:, 2], minlength=k) / counts

        nf = inv[faces]
        non_deg = (nf[:, 0] != nf[:, 1]) & (nf[:, 1] != nf[:, 2]) & (nf[:, 2] != nf[:, 0])
        nf = nf[non_deg]
        ns = surfs[non_deg]
        nf, ns = _dedup_faces_keep_priority(nf, ns, k)
        walk = _filter_walkable_faces(new_v, nf)
        nf = _orient_faces_up(new_v, nf[walk])
        ns = ns[walk]
        return _compact_mesh(new_v, nf, ns)

    lo = 0.05
    hi = 0.5
    best = run_cluster(hi)
    while (len(best[1]) > max_tris or len(best[0]) > max_verts) and hi < 256.0:
        lo = hi
        hi *= 2.0
        best = run_cluster(hi)

    if len(best[1]) <= max_tris and len(best[0]) <= max_verts:
        for _ in range(12):
            mid = 0.5 * (lo + hi)
            cand = run_cluster(mid)
            if len(cand[1]) <= max_tris and len(cand[0]) <= max_verts:
                hi = mid
                best = cand
            else:
                lo = mid
    return best


def _filter_tier1_over_tier0(
    t1_verts: np.ndarray,
    t1_faces: np.ndarray,
    t1_surfs: np.ndarray,
    t0_verts: np.ndarray,
    t0_faces: np.ndarray,
    drop_spanning_margin: float = 0.02,
) -> Tuple[np.ndarray, np.ndarray, np.ndarray, int]:
    """Remove tier1 (grass/gravel/dirt) triangles that bridge over or poke above tier0 (road/pit/curb)."""
    if len(t1_faces) == 0 or len(t0_faces) == 0:
        return (t1_verts, t1_faces, t1_surfs, 0)

    cell_size = 4.0
    a0 = t0_verts[t0_faces[:, 0]]
    b0 = t0_verts[t0_faces[:, 1]]
    c0 = t0_verts[t0_faces[:, 2]]

    t0_min_x = np.minimum(np.minimum(a0[:, 0], b0[:, 0]), c0[:, 0])
    t0_max_x = np.maximum(np.maximum(a0[:, 0], b0[:, 0]), c0[:, 0])
    t0_min_z = np.minimum(np.minimum(a0[:, 2], b0[:, 2]), c0[:, 2])
    t0_max_z = np.maximum(np.maximum(a0[:, 2], b0[:, 2]), c0[:, 2])

    gx0 = np.floor(t0_min_x / cell_size).astype(np.int64)
    gx1 = np.floor(t0_max_x / cell_size).astype(np.int64)
    gz0 = np.floor(t0_min_z / cell_size).astype(np.int64)
    gz1 = np.floor(t0_max_z / cell_size).astype(np.int64)

    grid: Dict[Tuple[int, int], List[int]] = {}
    for fi in range(len(t0_faces)):
        x_lo, x_hi = int(gx0[fi]), int(gx1[fi])
        z_lo, z_hi = int(gz0[fi]), int(gz1[fi])
        # Guard against absurdly huge degenerate triangles bloating the grid
        if (x_hi - x_lo) > 64 or (z_hi - z_lo) > 64:
            continue
        for gx in range(x_lo, x_hi + 1):
            for gz in range(z_lo, z_hi + 1):
                grid.setdefault((gx, gz), []).append(fi)

    if not grid:
        return (t1_verts, t1_faces, t1_surfs, 0)

    # Precompute barycentric XZ denominators for all tier0 triangles
    ax, ay, az = a0[:, 0], a0[:, 1], a0[:, 2]
    v0x, v0z = b0[:, 0] - ax, b0[:, 2] - az
    v1x, v1z = c0[:, 0] - ax, c0[:, 2] - az
    denom = v0x * v1z - v1x * v0z
    inv_denom = np.where(np.abs(denom) > 1e-8, 1.0 / np.where(np.abs(denom) > 1e-8, denom, 1.0), 0.0)
    by, cy = b0[:, 1], c0[:, 1]

    # Convert grid lists to numpy arrays once
    grid_arr: Dict[Tuple[int, int], np.ndarray] = {k: np.asarray(v, dtype=np.int64) for k, v in grid.items()}

    p0 = t1_verts[t1_faces[:, 0]]
    p1 = t1_verts[t1_faces[:, 1]]
    p2 = t1_verts[t1_faces[:, 2]]
    centroid = (p0 + p1 + p2) / 3.0
    m01 = 0.5 * (p0 + p1)
    m12 = 0.5 * (p1 + p2)
    m20 = 0.5 * (p2 + p0)
    i0 = 0.8 * p0 + 0.2 * centroid
    i1 = 0.8 * p1 + 0.2 * centroid
    i2 = 0.8 * p2 + 0.2 * centroid

    # Longest XZ edge length per tier1 triangle (detects long spanning chords across the track)
    e01_xz = np.hypot(p1[:, 0] - p0[:, 0], p1[:, 2] - p0[:, 2])
    e12_xz = np.hypot(p2[:, 0] - p1[:, 0], p2[:, 2] - p1[:, 2])
    e20_xz = np.hypot(p0[:, 0] - p2[:, 0], p0[:, 2] - p2[:, 2])
    max_edge_xz = np.maximum(np.maximum(e01_xz, e12_xz), e20_xz)

    samples = (centroid, m01, m12, m20, i0, i1, i2)
    keep = np.ones(len(t1_faces), dtype=bool)

    for s_idx, pts in enumerate(samples):
        alive = np.nonzero(keep)[0]
        if len(alive) == 0:
            break
        px = pts[alive, 0]
        py = pts[alive, 1]
        pz = pts[alive, 2]
        sgx = np.floor(px / cell_size).astype(np.int64)
        sgz = np.floor(pz / cell_size).astype(np.int64)

        for local_i, fi_t1 in enumerate(alive):
            cands = grid_arr.get((int(sgx[local_i]), int(sgz[local_i])))
            if cands is None:
                continue
            x = float(px[local_i])
            y = float(py[local_i])
            z = float(pz[local_i])
            # Vectorized barycentric point-in-triangle XZ test against tier0 triangles in this cell
            dx = x - ax[cands]
            dz = z - az[cands]
            u_b = (dx * v1z[cands] - v1x[cands] * dz) * inv_denom[cands]
            v_b = (v0x[cands] * dz - dx * v0z[cands]) * inv_denom[cands]
            inside = (u_b >= -1e-4) & (v_b >= -1e-4) & ((u_b + v_b) <= 1.0 + 1e-4) & (inv_denom[cands] != 0.0)
            if not np.any(inside):
                continue
            ci = cands[inside]
            u_in = u_b[inside]
            v_in = v_b[inside]
            y_t0 = (1.0 - u_in - v_in) * ay[ci] + u_in * by[ci] + v_in * cy[ci]
            below_margin = (
                drop_spanning_margin
                if (s_idx == 0 and float(max_edge_xz[fi_t1]) > 12.0)
                else min(drop_spanning_margin, 0.02)
            )
            if np.any((y >= y_t0 - below_margin) & (y <= y_t0 + 5.0)):
                keep[fi_t1] = False

    dropped = int((~keep).sum())
    if dropped == 0:
        return (t1_verts, t1_faces, t1_surfs, 0)
    out_v, out_f, out_s = _compact_mesh(t1_verts, t1_faces[keep], t1_surfs[keep])
    return (out_v, out_f, out_s, dropped)


def _emit_tier_col_entries(
    verts: np.ndarray,
    faces: np.ndarray,
    surfs: np.ndarray,
    ordered_prefixes: List[str],
    prefix_prio: Dict[str, int],
) -> Tuple[List[_ColEntry], int, int]:
    result: List[_ColEntry] = []
    total_v = 0
    total_f = 0
    for sid, prefix in enumerate(ordered_prefixes):
        f_sub = faces[surfs == sid]
        if len(f_sub) == 0:
            continue
        uniq_v, remap = np.unique(f_sub.ravel(), return_inverse=True)
        sub_v = verts[uniq_v]
        positions = [tuple(map(float, row)) for row in sub_v]
        indices = [int(i) for i in remap]
        result.append(
            _ColEntry(
                gt4_name=prefix.rstrip("_"),
                prefix=prefix,
                priority=prefix_prio[prefix],
                world=IDENTITY_MAT4,
                positions=positions,
                indices=indices,
            )
        )
        total_v += len(sub_v)
        total_f += len(f_sub)
    return (result, total_v, total_f)


def _ai_corridor_points_xz(ai_points: Optional[Sequence[AiPoint]]) -> Optional[np.ndarray]:
    if not ai_points or len(ai_points) < 8:
        return None
    pts = np.asarray([(p.x, p.z) for p in ai_points], dtype=np.float64)
    # Downsample to <= 400 evenly spaced points for fast vectorized nearest-point checks
    if len(pts) > 400:
        step = max(1, len(pts) // 400)
        pts = pts[::step]
    return pts


def _min_dist_xz_to_corridor(pts_xz: np.ndarray, corridor_xz: np.ndarray) -> float:
    """Minimum XZ distance from any point in pts_xz to corridor_xz."""
    if len(pts_xz) == 0 or len(corridor_xz) == 0:
        return 0.0
    # Sample at most 64 representative points from pts_xz (bbox corners + strided vertices)
    if len(pts_xz) > 64:
        step = max(1, len(pts_xz) // 64)
        sample = pts_xz[::step]
    else:
        sample = pts_xz
    dx = sample[:, 0:1] - corridor_xz[np.newaxis, :, 0]
    dz = sample[:, 1:2] - corridor_xz[np.newaxis, :, 1]
    return float(math.sqrt(float((dx * dx + dz * dz).min())))


_COL_OVERLAY_DUP_RE = re.compile(r"(marbles|skid|groove)", re.IGNORECASE)


def _simplify_col_entries_topological(
    col_entries: List[_ColEntry],
    max_triangles: int = MAX_COL_TRIANGLES,
    max_vertices: int = MAX_COL_VERTICES,
    ai_points: Optional[Sequence[AiPoint]] = None,
) -> Tuple[List[_ColEntry], int, int, int, bool]:
    """Preserve smooth tier0 racing surface, prevent tier1 grass bridges over road, and enforce Runway 65,535 caps.

    Returns (out_entries, tris_before, tris_after, verts_after, was_simplified).
    """
    if not col_entries:
        return ([], 0, 0, 0, False)

    tier0: List[_ColEntry] = []
    tier1: List[_ColEntry] = []
    t0_valid = 0
    t1_valid = 0
    t0_world_xz_samples: List[np.ndarray] = []

    for e in col_entries:
        if len(e.indices) < 3 or not e.positions:
            continue
        wv = _transform_points_world(e.positions, e.world)
        fi = np.asarray(e.indices, dtype=np.int64).reshape(-1, 3)
        n_valid = int(_filter_walkable_faces(wv, fi).sum())
        if n_valid == 0:
            continue
        if e.priority <= 1:
            tier0.append(e)
            t0_valid += n_valid
            t0_world_xz_samples.append(wv[:, [0, 2]])
        else:
            tier1.append(e)
            t1_valid += n_valid

    total_before = t0_valid + t1_valid
    if total_before == 0:
        return ([], 0, 0, 0, False)

    # Drop non-structural overlay duplicates (e.g. RDMARBLESA on top of 1road001) when primary road exists
    pruned_any = False
    primary_t0 = [e for e in tier0 if not _COL_OVERLAY_DUP_RE.search(e.gt4_name)]
    if primary_t0 and len(primary_t0) < len(tier0):
        tier0 = primary_t0
        pruned_any = True

    # Drop distant stray COL_* chunks (> 180 m off-track) when fast_lane.ai aligns with the road
    corridor_xz = _ai_corridor_points_xz(ai_points)
    if corridor_xz is not None and t0_world_xz_samples:
        all_t0_xz = np.vstack(t0_world_xz_samples)
        if _min_dist_xz_to_corridor(all_t0_xz, corridor_xz) <= 30.0:
            def _keep_in_corridor(entries: List[_ColEntry]) -> List[_ColEntry]:
                kept: List[_ColEntry] = []
                for e in entries:
                    wv = _transform_points_world(e.positions, e.world)
                    if _min_dist_xz_to_corridor(wv[:, [0, 2]], corridor_xz) <= 180.0:
                        kept.append(e)
                return kept if kept else entries

            new_t0 = _keep_in_corridor(tier0)
            new_t1 = _keep_in_corridor(tier1)
            if len(new_t0) < len(tier0) or len(new_t1) < len(tier1):
                tier0, tier1 = new_t0, new_t1
                pruned_any = True

    t0_v, t0_f, t0_s, t0_prefixes, t0_prio = _weld_and_merge_tier(tier0)
    t1_v, t1_f, t1_s, t1_prefixes, t1_prio = _weld_and_merge_tier(tier1)

    cap_v = max(64, max_vertices - 128)
    cap_t = max(64, max_triangles - 128)
    needs_simplify = (len(t0_v) + len(t1_v) > cap_v) or (len(t0_f) + len(t1_f) > cap_t)

    if not needs_simplify:
        # Strip any raw tier1 grass/gravel triangle poking strictly above (> 2 mm) tier0 road
        t1_v_f, t1_f_f, t1_s_f, dropped_bridges = _filter_tier1_over_tier0(
            t1_v, t1_f, t1_s, t0_v, t0_f, drop_spanning_margin=-0.002
        )
        if not pruned_any and dropped_bridges == 0:
            # Fits cleanly under 65,535 verts & tris with zero grass poke-through -> preserve exact node names
            out_v_count = len(t0_v) + len(t1_v)
            ordered_orig = tier0 + tier1
            return (ordered_orig, total_before, total_before, out_v_count, False)
        out_entries: List[_ColEntry] = []
        e0, v0, f0 = _emit_tier_col_entries(t0_v, t0_f, t0_s, t0_prefixes, t0_prio)
        e1, v1, f1 = _emit_tier_col_entries(t1_v_f, t1_f_f, t1_s_f, t1_prefixes, t1_prio)
        out_entries.extend(e0)
        out_entries.extend(e1)
        return (out_entries, total_before, f0 + f1, v0 + v1, pruned_any or (dropped_bridges > 0))

    # Budget allocation: protect smooth tier0 (road/pit/curb) with up to 85% of Runway capacity
    if len(t0_f) > 0 and len(t1_f) > 0:
        budget_t0_v = min(len(t0_v), max(int(cap_v * 0.85), cap_v - len(t1_v)))
        budget_t0_t = min(len(t0_f), max(int(cap_t * 0.85), cap_t - len(t1_f)))
    elif len(t0_f) > 0:
        budget_t0_v = cap_v
        budget_t0_t = cap_t
    else:
        budget_t0_v = 0
        budget_t0_t = 0

    if len(t0_f) > 0 and (len(t0_v) > budget_t0_v or len(t0_f) > budget_t0_t):
        t0_v, t0_f, t0_s = _simplify_mesh_edge_collapse(t0_v, t0_f, t0_s, budget_t0_v, budget_t0_t)
        if len(t0_v) > budget_t0_v or len(t0_f) > budget_t0_t:
            t0_v, t0_f, t0_s = _cluster_tier_clean_fallback(t0_v, t0_f, t0_s, budget_t0_v, budget_t0_t)

    rem_v = max(0, cap_v - len(t0_v))
    rem_t = max(0, cap_t - len(t0_f))
    t1_simplified = False
    if len(t1_f) > 0 and (len(t1_v) > rem_v or len(t1_f) > rem_t):
        t1_simplified = True
        if rem_v < 3 or rem_t < 1:
            t1_v = np.zeros((0, 3), dtype=np.float64)
            t1_f = np.zeros((0, 3), dtype=np.int64)
            t1_s = np.zeros(0, dtype=np.int32)
        else:
            t1_v, t1_f, t1_s = _simplify_mesh_edge_collapse(t1_v, t1_f, t1_s, rem_v, rem_t)
            if len(t1_v) > rem_v or len(t1_f) > rem_t:
                t1_v, t1_f, t1_s = _cluster_tier_clean_fallback(t1_v, t1_f, t1_s, rem_v, rem_t)

    # Always strip any tier1 (grass/gravel) triangles bridging across or poking above tier0
    t1_v, t1_f, t1_s, _dropped = _filter_tier1_over_tier0(
        t1_v, t1_f, t1_s, t0_v, t0_f,
        drop_spanning_margin=2.5 if t1_simplified else -0.002,
    )

    out_entries = []
    e0, v0, f0 = _emit_tier_col_entries(t0_v, t0_f, t0_s, t0_prefixes, t0_prio)
    e1, v1, f1 = _emit_tier_col_entries(t1_v, t1_f, t1_s, t1_prefixes, t1_prio)
    out_entries.extend(e0)
    out_entries.extend(e1)
    return (out_entries, total_before, f0 + f1, v0 + v1, True)


_KSLAYER_ULTRA_RE = re.compile(r"^KSLAYER[45](?:$|_)", re.IGNORECASE)
_BB_GRASS_RE = re.compile(r"(?:bb_?grass|grass_?bb|bb-?bush|3d_?grass|grass_?3d)", re.IGNORECASE)
_SCENERY_CLUTTER_RE = re.compile(
    r"(?:heli_redfly|^heli_|helicopter|airliner|airplane|blimp|zeppelin|^bal_|balloon|"
    r"outerhouse|bghouse|^flats[a-z0-9_]*|smallflats|powerplant|"
    r"^kart(?:build|track|ing)|sandgrasskart|"
    r"vheicles|^vehicles|sprinter|tractor|^bus_|^van_|^sedan_|^truck_|ambulance|firetruck|camper|caravan|parked_car|"
    r"pitlane_props|driver_suit|pit_kit_flightcase|flightcase|loudspeaker|^pitstd|"
    r"tv_stuff|tv_screen|tv_cam|camera_crew|cameraman|marshall|marshal|marshut|paddock_tent)",
    re.IGNORECASE,
)
_SCENERY_DENSE_POST_RE = re.compile(r"(?:pwallmetal|armcopost|fencepole|fence_post|guard_post)", re.IGNORECASE)
_SCENERY_DISTANT_TENT_RE = re.compile(r"(?:^tent|tents|gazebo|awning)", re.IGNORECASE)
_SCENERY_KEEP_DISTANT_RE = re.compile(
    r"(?:^sky_|grandstand|tribune|terrain|ground|landscape|hill|mountain|horizon|backdrop|"
    r"tower|gantry|bridge|road|asph|track|curb|kerb|wall|barrier|guard|fence|pitbuild)",
    re.IGNORECASE,
)


def parse_ext_config_hide_patterns(text: str) -> List[str]:
    """Parse CSP ext_config*.ini HIDE / [MESH_ADJUSTMENT_*] IS_ACTIVE=0 mesh patterns."""
    patterns: List[str] = []
    cur_sec = ""
    sec_entries: Dict[str, Dict[str, str]] = {}
    for raw_line in text.splitlines():
        line = raw_line.split(";", 1)[0].split("//", 1)[0].strip()
        if not line:
            continue
        if line.startswith("[") and "]" in line:
            cur_sec = line[1 : line.index("]")].strip().upper()
            sec_entries.setdefault(cur_sec, {})
            continue
        if "=" not in line:
            continue
        k, v = line.split("=", 1)
        ku = k.strip().upper()
        vu = v.strip()
        sec_entries.setdefault(cur_sec, {})[ku] = vu
        if ku == "HIDE" and vu:
            for item in vu.split(","):
                pat = item.strip().strip('"').strip("'").lower()
                if pat and pat not in patterns:
                    patterns.append(pat)

    for sec_name, kv in sec_entries.items():
        if not sec_name.startswith("MESH_ADJUSTMENT"):
            continue
        is_active = kv.get("IS_ACTIVE", "1").strip().lower()
        is_render = kv.get("IS_RENDERABLE", "1").strip().lower()
        if is_active in ("0", "false", "no") or is_render in ("0", "false", "no"):
            meshes_val = kv.get("MESHES", "")
            for item in meshes_val.split(","):
                pat = item.strip().strip('"').strip("'").lower()
                if pat and pat not in patterns:
                    patterns.append(pat)
    return patterns


def _matches_any_pattern(name: str, patterns: Sequence[str]) -> bool:
    if not patterns:
        return False
    nl = name.lower()
    for pat in patterns:
        if "*" in pat or "?" in pat:
            if fnmatch.fnmatchcase(nl, pat):
                return True
        elif nl == pat:
            return True
    return False


def _decimate_dense_scenery_mesh(
    pos: np.ndarray,
    nrm: np.ndarray,
    uv: np.ndarray,
    idx: np.ndarray,
    max_tris: int = 8000,
) -> Tuple[np.ndarray, np.ndarray, np.ndarray, np.ndarray]:
    """Decimate hyper-dense fence post / railing batches (e.g. PWALLMETAL/ARMCOPOST) via spatial clustering."""
    tris = idx.reshape(-1, 3)
    if len(tris) <= max_tris:
        return (pos, nrm, uv, idx)

    def run_cluster(cell: float) -> Tuple[np.ndarray, np.ndarray, np.ndarray, np.ndarray]:
        q = np.floor(pos.astype(np.float64) / cell).astype(np.int64)
        q -= q.min(axis=0)
        q_c = np.ascontiguousarray(q)
        view = q_c.view([("x", np.int64), ("y", np.int64), ("z", np.int64)]).ravel()
        _, first_idx, inv = np.unique(view, return_index=True, return_inverse=True)
        k = len(first_idx)
        nf = inv[tris]
        non_deg = (nf[:, 0] != nf[:, 1]) & (nf[:, 1] != nf[:, 2]) & (nf[:, 2] != nf[:, 0])
        nf = nf[non_deg]
        if len(nf) == 0:
            return (
                np.zeros((0, 3), dtype=np.float32),
                np.zeros((0, 3), dtype=np.float32),
                np.zeros((0, 2), dtype=np.float32),
                np.zeros(0, dtype=np.int64),
            )
        counts = np.bincount(inv, minlength=k).astype(np.float64)
        new_p = np.empty((k, 3), dtype=np.float32)
        for c in range(3):
            new_p[:, c] = (np.bincount(inv, weights=pos[:, c], minlength=k) / counts).astype(np.float32)
        new_n = nrm[first_idx]
        new_u = uv[first_idx]
        uniq, remap = np.unique(nf.ravel(), return_inverse=True)
        return (new_p[uniq], new_n[uniq], new_u[uniq], remap.astype(np.int64))

    cell = 0.15
    best = run_cluster(cell)
    while (len(best[3]) // 3) > max_tris and cell < 16.0:
        cell *= 1.6
        best = run_cluster(cell)
    return best


def _transform_mesh_world(
    positions: Sequence[Tuple[float, float, float]],
    normals: Sequence[Tuple[float, float, float]],
    uvs: Sequence[Tuple[float, float]],
    indices: Sequence[int],
    world: Sequence[float],
) -> Tuple[np.ndarray, np.ndarray, np.ndarray, np.ndarray]:
    """Transform mesh vertices/normals into world space, flipping winding when det(world) < 0."""
    pos_arr = np.asarray(positions, dtype=np.float64)
    idx_raw = np.asarray(indices, dtype=np.int64).ravel()
    tri_count = len(idx_raw) // 3
    tris = idx_raw[: tri_count * 3].reshape(-1, 3)
    vcount = len(pos_arr)
    valid = (
        (tris[:, 0] >= 0) & (tris[:, 0] < vcount)
        & (tris[:, 1] >= 0) & (tris[:, 1] < vcount)
        & (tris[:, 2] >= 0) & (tris[:, 2] < vcount)
        & (tris[:, 0] != tris[:, 1])
        & (tris[:, 1] != tris[:, 2])
        & (tris[:, 2] != tris[:, 0])
    )
    tris = tris[valid]
    if len(tris) == 0:
        return (
            np.zeros((0, 3), dtype=np.float32),
            np.zeros((0, 3), dtype=np.float32),
            np.zeros((0, 2), dtype=np.float32),
            np.zeros(0, dtype=np.int64),
        )

    # Compact to referenced vertices BEFORE transforming (avoids transforming 500k dead vertices)
    uniq_v, remap = np.unique(tris.ravel(), return_inverse=True)
    pos_c = pos_arr[uniq_v]
    nrm_c = (
        np.asarray(normals, dtype=np.float64)[uniq_v]
        if len(normals) == vcount
        else np.tile(np.array([[0.0, 1.0, 0.0]], dtype=np.float64), (len(uniq_v), 1))
    )
    uv_c = (
        np.asarray(uvs, dtype=np.float32)[uniq_v]
        if len(uvs) == vcount
        else np.zeros((len(uniq_v), 2), dtype=np.float32)
    )
    tris_c = remap.reshape(-1, 3)

    if not _mat4_is_identity(world):
        m = np.asarray(world, dtype=np.float64).reshape(4, 4)
        lin = m[:3, :3]  # row k = column k of mathematical matrix M, so p_world = p @ lin + t
        pos_c = pos_c @ lin + m[3, :3]
        det = float(np.linalg.det(lin))
        if abs(det) > 1e-12:
            # Column-vector inverse-transpose (M^-T) applied to row vectors: n_world = n @ inv(M).T
            inv_m = np.linalg.inv(lin)
            nrm_c = nrm_c @ inv_m.T
        else:
            nrm_c = nrm_c @ lin
        if det < 0.0:
            tris_c = tris_c[:, [0, 2, 1]]

    nrm_c = np.nan_to_num(nrm_c, nan=0.0, posinf=0.0, neginf=0.0)
    nl = np.linalg.norm(nrm_c, axis=1, keepdims=True)
    zero_n = nl[:, 0] < 1e-6
    if np.any(zero_n):
        nrm_c[zero_n] = (0.0, 1.0, 0.0)
        nl = np.linalg.norm(nrm_c, axis=1, keepdims=True)
    nrm_c = nrm_c / np.maximum(nl, 1e-6)

    return (
        pos_c.astype(np.float32),
        nrm_c.astype(np.float32),
        uv_c.astype(np.float32),
        tris_c.ravel().astype(np.int64),
    )


def convert_track_kn5_to_glb(
    kn5: Kn5File,
    out_path: Path | str,
    max_tex_dim: int = 2048,
    synthetic_checkpoints: Optional[Sequence[SyntheticCheckpoint]] = None,
    extra_col_rules: Sequence[Tuple[re.Pattern, str, int]] = (),
    batch_blend_cell_size: float = 160.0,
    prune_scenery: bool = True,
    ai_points: Optional[Sequence[AiPoint]] = None,
    hidden_mesh_patterns: Sequence[str] = (),
) -> ConversionReport:
    """Convert an Assetto Corsa track .kn5 to a GT4 Revisited .glb.

    Features:
      - Lazy texture resolution, ksMultilayer_fresnel_nm baking, & material deduplication.
      - World-space scenery batching + optional Quest 3 scenery pruning (--prune-scenery).
      - Compacted vertices (eliminates AC's 500k-vertex unreferenced shared buffers).
      - Dedicated WALL_* collider preference (avoids merging 26k tris of visual tire walls).
      - Smooth manifold edge-collapse collision simplification + tier1-over-tier0 bridge removal.
    """
    report = ConversionReport()
    builder = _GlbBuilder()
    resolver = _MaterialTexResolver(
        builder, max_tex_dim=max_tex_dim, report=report, is_car=False, dedup_materials=True
    )
    resolver.register_kn5_textures(kn5)
    mat_cache: Dict[int, int] = {}

    col_entries: List[_ColEntry] = []
    # (raw_name, world, positions, indices, is_dedicated_collider)
    wall_entries: List[Tuple[str, Tuple[float, ...], List[Tuple[float, float, float]], List[int], bool]] = []
    time_pairs: Dict[int, Dict[str, Tuple[float, float, float]]] = {}
    time_singles: Dict[int, Tuple[float, ...]] = {}

    # Collect scenery candidates first so distance-corridor pruning can align against track road AABB
    # (raw_name, vis_name, gl_mat_key, is_blend, is_sky, is_col_or_wall, pos_w, nrm_w, uv_w, idx_w)
    scenery_candidates: List[Tuple[str, str, int, bool, bool, bool, np.ndarray, np.ndarray, np.ndarray, np.ndarray]] = []
    t0_xz_samples: List[np.ndarray] = []

    def walk_track(
        node: Kn5Node,
        parent_world: Tuple[float, ...],
        in_kslayer45: bool = False,
        in_collider_model: bool = False,
    ) -> None:
        world = _mat4_mul(parent_world, node.matrix) if node.node_class == 1 else parent_world
        raw_name = node.name.strip()

        # Check AC_START_N (AC track dummy markers often have active=False)
        m_start = _AC_START_RE.match(raw_name)
        if m_start:
            idx = int(m_start.group(1))
            # Rotate local +Z -> -Z so gltf_course.cpp's local_fwd (0,0,-1) faces AC's forward direction
            start_mat = _mat4_rotate_y180_local(world)
            builder.add_node(name=f"START_{idx}", matrix=start_mat, is_root=True)
            report.start_markers += 1
            return

        # Check AC_TIME_N_L / AC_TIME_N_R
        m_tlr = _AC_TIME_LR_RE.match(raw_name)
        if m_tlr:
            idx = int(m_tlr.group(1))
            side = m_tlr.group(2).upper()
            time_pairs.setdefault(idx, {})[side] = _mat4_translation(world)
            return

        # Check AC_TIME_N
        m_ts = _AC_TIME_SINGLE_RE.match(raw_name)
        if m_ts:
            idx = int(m_ts.group(1))
            time_singles[idx] = world
            return

        if not node.active:
            return

        next_kslayer45 = in_kslayer45 or bool(_KSLAYER_ULTRA_RE.match(raw_name))
        next_collider = in_collider_model or ("collider" in raw_name.lower())

        if node.node_class in (2, 3) and node.positions and len(node.indices) >= 3:
            is_wall = bool(_TRACK_WALL_RE.match(raw_name))
            col_info = None if is_wall else _classify_track_col(raw_name, extra_col_rules)

            if col_info is not None:
                prefix, prio = col_info
                col_entries.append(
                    _ColEntry(
                        gt4_name=f"{prefix}{raw_name}",
                        prefix=prefix,
                        priority=prio,
                        world=world,
                        positions=node.positions,
                        indices=list(node.indices),
                    )
                )
                if prio <= 1:
                    wv_s = _transform_points_world(node.positions, world)
                    t0_xz_samples.append(wv_s[:, [0, 2]])
            elif is_wall:
                is_ded = ("collider" in raw_name.lower()) or next_collider or (not node.is_visible)
                wall_entries.append((raw_name, world, node.positions, list(node.indices), is_ded))

            # Visual mesh: skip distant-LOD substitute meshes (lod_in >= 1.0) and pruned scenery clutter
            if node.is_visible and node.is_renderable and node.lod_in < 1.0:
                km = kn5.materials[node.material_id] if (0 <= node.material_id < len(kn5.materials)) else None
                mat_name_raw = km.name if km is not None else ""
                shader_raw = km.shader.lower() if km is not None else ""
                is_col_or_wall = (col_info is not None) or is_wall

                pruned = False
                if _matches_any_pattern(raw_name, hidden_mesh_patterns):
                    pruned = True
                elif prune_scenery and not is_col_or_wall:
                    if next_kslayer45 or node.layer >= 4:
                        pruned = True
                    elif (
                        _BB_GRASS_RE.search(raw_name)
                        or _BB_GRASS_RE.search(mat_name_raw)
                        or ("ksgrass" in shader_raw and km is not None and (km.alpha_tested or km.blend_mode == 2))
                    ):
                        pruned = True
                    elif _SCENERY_CLUTTER_RE.search(raw_name) or _SCENERY_CLUTTER_RE.search(mat_name_raw):
                        pruned = True

                if pruned:
                    report.scenery_nodes_pruned += 1
                    report.scenery_tris_pruned += len(node.indices) // 3
                else:
                    gl_mat = resolver.resolve_material(kn5, node.material_id, mat_cache)
                    pos_w, nrm_w, uv_w, idx_w = _transform_mesh_world(
                        node.positions, node.normals, node.uvs, node.indices, world
                    )
                    if len(idx_w) >= 3:
                        if len(pos_w) < len(node.positions):
                            report.vertices_compacted += len(node.positions) - len(pos_w)
                        vis_name = f"VIS_{raw_name}" if is_col_or_wall else (raw_name or "scenery")
                        mat_key = gl_mat if gl_mat is not None else -1
                        is_blend = (
                            gl_mat is not None
                            and builder._materials[gl_mat].get("alphaMode") == "BLEND"
                        )
                        is_sky = raw_name.upper().startswith("SKY_")
                        scenery_candidates.append(
                            (raw_name, vis_name, mat_key, is_blend, is_sky, is_col_or_wall, pos_w, nrm_w, uv_w, idx_w)
                        )

        for ch in node.children:
            walk_track(ch, world, in_kslayer45=next_kslayer45, in_collider_model=next_collider)

    walk_track(kn5.root, IDENTITY_MAT4)

    # Corridor distance pruning (only when prune_scenery=True and fast_lane.ai aligns with the road)
    corridor_xz = _ai_corridor_points_xz(ai_points) if prune_scenery else None
    use_corridor_pruning = False
    if corridor_xz is not None and t0_xz_samples:
        if _min_dist_xz_to_corridor(np.vstack(t0_xz_samples), corridor_xz) <= 30.0:
            use_corridor_pruning = True

    scenery_buckets: Dict[
        Tuple[int, Optional[int], Optional[int]],
        List[Tuple[str, np.ndarray, np.ndarray, np.ndarray, np.ndarray]],
    ] = {}
    sky_nodes_out: List[Tuple[str, Optional[int], np.ndarray, np.ndarray, np.ndarray, np.ndarray]] = []

    for raw_name, vis_name, mat_key, is_blend, is_sky, is_col_or_wall, pos_w, nrm_w, uv_w, idx_w in scenery_candidates:
        if is_sky:
            sky_nodes_out.append((raw_name, None if mat_key < 0 else mat_key, pos_w, nrm_w, uv_w, idx_w))
            continue

        if use_corridor_pruning and not is_col_or_wall and not _SCENERY_KEEP_DISTANT_RE.search(raw_name):
            assert corridor_xz is not None
            xz = pos_w[:, [0, 2]].astype(np.float64)
            diag_xz = math.hypot(float(xz[:, 0].max() - xz[:, 0].min()), float(xz[:, 1].max() - xz[:, 1].min()))
            if diag_xz < 200.0:
                min_d = _min_dist_xz_to_corridor(xz, corridor_xz)
                dist_limit = 60.0 if _SCENERY_DISTANT_TENT_RE.search(raw_name) else 150.0
                if min_d > dist_limit:
                    report.scenery_nodes_pruned += 1
                    report.scenery_tris_pruned += len(idx_w) // 3
                    continue

        report.batched_nodes_before += 1
        if is_blend and batch_blend_cell_size > 0.0:
            mid_x = 0.5 * (float(pos_w[:, 0].min()) + float(pos_w[:, 0].max()))
            mid_z = 0.5 * (float(pos_w[:, 2].min()) + float(pos_w[:, 2].max()))
            cx = int(math.floor(mid_x / batch_blend_cell_size))
            cz = int(math.floor(mid_z / batch_blend_cell_size))
            bkey: Tuple[int, Optional[int], Optional[int]] = (mat_key, cx, cz)
        else:
            bkey = (mat_key, None, None)
        scenery_buckets.setdefault(bkey, []).append((vis_name, pos_w, nrm_w, uv_w, idx_w))

    # Emit SKY_* nodes untouched
    for sky_name, gl_mat, pos_w, nrm_w, uv_w, idx_w in sky_nodes_out:
        s_mesh = builder.add_mesh(
            name=sky_name, positions=pos_w, normals=nrm_w, uvs=uv_w, indices=idx_w, material_idx=gl_mat
        )
        if s_mesh is not None:
            report.meshes_written += 1
            builder.add_node(name=sky_name, mesh_idx=s_mesh, is_root=True)

    # Emit batched scenery meshes (world space -> IDENTITY_MAT4)
    for (mat_key, cx, cz), chunks in scenery_buckets.items():
        gl_mat = None if mat_key < 0 else mat_key
        if len(chunks) == 1:
            node_name, pos_m, nrm_m, uv_m, idx_m = chunks[0]
        else:
            mat_label = (
                builder._materials[gl_mat]["name"]
                if gl_mat is not None and builder._materials[gl_mat].get("name")
                else f"mat{mat_key}"
            )
            safe_mat = re.sub(r"[^A-Za-z0-9_]+", "_", mat_label).strip("_") or "scenery"
            node_name = f"BATCH_{safe_mat}" if cx is None else f"BATCH_{safe_mat}_{cx}_{cz}"
            pos_list = []
            nrm_list = []
            uv_list = []
            idx_list = []
            v_off = 0
            for _src_name, p_arr, n_arr, u_arr, i_arr in chunks:
                pos_list.append(p_arr)
                nrm_list.append(n_arr)
                uv_list.append(u_arr)
                idx_list.append(i_arr + v_off)
                v_off += len(p_arr)
            pos_m = np.vstack(pos_list)
            nrm_m = np.vstack(nrm_list)
            uv_m = np.vstack(uv_list)
            idx_m = np.concatenate(idx_list)

        # Decimate hyper-dense fence posts/metal lattices (e.g. PWALLMETAL/ARMCOPOST/FENCEPOLE)
        if prune_scenery and _SCENERY_DENSE_POST_RE.search(node_name) and (len(idx_m) // 3) > 8000:
            before_t = len(idx_m) // 3
            pos_m, nrm_m, uv_m, idx_m = _decimate_dense_scenery_mesh(pos_m, nrm_m, uv_m, idx_m, max_tris=8000)
            report.scenery_tris_pruned += max(0, before_t - (len(idx_m) // 3))

        if len(idx_m) < 3:
            continue
        v_mesh = builder.add_mesh(
            name=node_name,
            positions=pos_m,
            normals=nrm_m,
            uvs=uv_m,
            indices=idx_m,
            material_idx=gl_mat,
        )
        if v_mesh is not None:
            report.meshes_written += 1
            report.batched_nodes_after += 1
            builder.add_node(name=node_name, mesh_idx=v_mesh, is_root=True)

    # Emit merged WALL_* collision mesh (prefer dedicated collider meshes over visual barrier walls)
    if wall_entries:
        dedicated_walls = [w for w in wall_entries if w[4]]
        ded_tris = sum(len(w[3]) // 3 for w in dedicated_walls)
        chosen_walls = dedicated_walls if ded_tris >= 6 else wall_entries

        w_pos_list = []
        w_idx_list = []
        w_voff = 0
        for _wname, w_world, w_pos, w_idx, _is_ded in chosen_walls:
            pw, _nw, _uw, iw = _transform_mesh_world(w_pos, [], [], w_idx, w_world)
            if len(iw) < 3:
                continue
            if len(pw) < len(w_pos):
                report.vertices_compacted += len(w_pos) - len(pw)
            w_pos_list.append(pw)
            w_idx_list.append(iw + w_voff)
            w_voff += len(pw)
        if w_pos_list:
            wall_node_name = f"WALL_{chosen_walls[0][0]}" if len(chosen_walls) == 1 else "WALL_TRACK"
            w_mesh = builder.add_mesh(
                name=wall_node_name,
                positions=np.vstack(w_pos_list),
                normals=[],
                uvs=[],
                indices=np.concatenate(w_idx_list),
            )
            if w_mesh is not None:
                report.meshes_written += 1
                builder.add_node(name=wall_node_name, mesh_idx=w_mesh, is_root=True)

    # Enforce GT4 Runway 65,535 shared-vertex & 65,535-triangle ceiling while keeping tier0 smooth
    # and eliminating tier1 (grass/gravel) bridges above the racing surface.
    col_entries, total_before, total_after, verts_after, was_simplified = _simplify_col_entries_topological(
        col_entries,
        max_triangles=MAX_COL_TRIANGLES,
        max_vertices=MAX_COL_VERTICES,
        ai_points=ai_points,
    )
    report.col_triangles_before = total_before
    report.col_triangles_after = total_after
    report.col_vertices_after = verts_after
    report.col_decimated = was_simplified
    if was_simplified:
        report.warnings.append(
            f"COL_* collision meshes simplified/cleaned from {total_before} triangles to "
            f"{total_after} triangles ({verts_after} shared verts, <= 65535 Runway limit)."
        )

    for entry in col_entries:
        if len(entry.indices) < 3:
            continue
        c_mesh = builder.add_mesh(
            name=entry.gt4_name,
            positions=entry.positions,
            normals=[],
            uvs=[],
            indices=entry.indices,
            report=report,
        )
        if c_mesh is not None:
            report.meshes_written += 1
            builder.add_node(name=entry.gt4_name, matrix=entry.world, mesh_idx=c_mesh, is_root=True)

    # Emit CP_* checkpoints from AC_TIME_* pairs/singles, or fallback to synthetic checkpoints from fast_lane.ai
    valid_ac_cps = sorted(
        idx for idx, sides in time_pairs.items() if "L" in sides and "R" in sides
    )
    all_ac_cp_count = len(set(valid_ac_cps) | set(time_singles.keys()))

    if all_ac_cp_count >= 3:
        for idx in sorted(set(valid_ac_cps) | set(time_singles.keys())):
            if idx in time_pairs and "L" in time_pairs[idx] and "R" in time_pairs[idx]:
                lpt = time_pairs[idx]["L"]
                rpt = time_pairs[idx]["R"]
                mid = ((lpt[0] + rpt[0]) * 0.5, (lpt[1] + rpt[1]) * 0.5, (lpt[2] + rpt[2]) * 0.5)
                dx, dz = rpt[0] - lpt[0], rpt[2] - lpt[2]
                half_w = max(25.0, math.hypot(dx, dz) * 0.5)
                norm = math.hypot(dx, dz)
                rx, rz = (dx / norm, dz / norm) if norm > 1e-4 else (1.0, 0.0)
                cp_mat = (
                    rx * half_w, 0.0, rz * half_w, 0.0,
                    0.0, 1.0, 0.0, 0.0,
                    -rz, 0.0, rx, 0.0,
                    mid[0], mid[1], mid[2], 1.0,
                )
                builder.add_node(name=f"CP_{idx}", matrix=cp_mat, is_root=True)
                report.checkpoints += 1
            elif idx in time_singles:
                builder.add_node(name=f"CP_{idx}", matrix=time_singles[idx], is_root=True)
                report.checkpoints += 1
    elif synthetic_checkpoints:
        report.warnings.append(
            f"Track has only {all_ac_cp_count} AC_TIME_* gate(s) (< 3); "
            f"generated {len(synthetic_checkpoints)} CP_* checkpoints from fast_lane.ai."
        )
        for cp in synthetic_checkpoints:
            rx, _ry, rz = cp.right_axis
            hw = cp.half_width
            mx, my, mz = cp.middle
            cp_mat = (
                rx * hw, 0.0, rz * hw, 0.0,
                0.0, 1.0, 0.0, 0.0,
                -rz, 0.0, rx, 0.0,
                mx, my, mz, 1.0,
            )
            builder.add_node(name=f"CP_{cp.index}", matrix=cp_mat, is_root=True)
            report.checkpoints += 1
    else:
        report.warnings.append(
            f"Track has only {all_ac_cp_count} AC_TIME_* gate(s) and no fast_lane.ai; "
            "GT4 requires at least 3 CP_* checkpoints."
        )

    Path(out_path).write_bytes(builder.to_glb_bytes())
    return report
