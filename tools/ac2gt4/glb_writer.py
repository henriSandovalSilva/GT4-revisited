"""glTF 2.0 Binary (.glb) writer with Assetto Corsa -> GT4 Revisited node mapping."""

from __future__ import annotations

import configparser
import json
import math
import re
import struct
from dataclasses import dataclass, field
from pathlib import Path
from typing import Any, Dict, List, Optional, Sequence, Set, Tuple

import numpy as np
from PIL import Image

from .ai_parser import SyntheticCheckpoint
from .kn5_parser import Kn5File, Kn5Material, Kn5Node
from .tex_opt import decode_texture_image, encode_image_to_png, _make_fallback_png


# GT4 Runway uses u16 vertex indices and pushes 3 unshared vertices per collision triangle
# in src/gt4r/formats/course/gltf_course.cpp -> hard ceiling is 65535 / 3 = 21845 triangles.
MAX_COL_VERTICES = 65535
MAX_COL_TRIANGLES = MAX_COL_VERTICES // 3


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
class ConversionReport:
    meshes_written: int = 0
    textures_written: int = 0
    materials_written: int = 0
    col_triangles_before: int = 0
    col_triangles_after: int = 0
    col_decimated: bool = False
    has_steering_wheel: bool = False
    has_interior: bool = False
    lods_written: List[str] = field(default_factory=list)
    start_markers: int = 0
    checkpoints: int = 0
    skin_used: Optional[str] = None
    skin_textures_applied: int = 0
    failed_textures: int = 0
    batched_nodes_before: int = 0
    batched_nodes_after: int = 0
    vertices_compacted: int = 0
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
    "glass", "window", "vetro", "vidro", "vitre", "windscreen", "windshield",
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
    "glass", "window", "vetro", "windscreen", "windshield", "rotor", "decal",
)


def _apply_car_role_hint(mat_name: str, km: Kn5Material) -> str:
    """Preserve or append gt3r gltf.cpp role_of() suffixes for AC car materials."""
    ml = mat_name.lower()
    shader_l = km.shader.lower()
    if any(tok in ml for tok in ("paint", "body", "glass", "window", "chrome", "metal", "brake", "tail", "head", "lamp", "light")):
        if "rear_light" in ml or "taillight" in ml:
            return f"{mat_name}_brake"
        return mat_name

    if "windscreen" in shader_l or any(tok in ml for tok in ("vetro", "vidro", "vitre", "windshield")):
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
            is_glass_hint = any(tok in ml_probe for tok in ("glass", "window", "vetro", "windscreen", "windshield"))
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
    r"^(WHEEL_|DRIVER|COLLIDER|DAMAGE_GLASS|GEO_DAMAGE|RIM_BLUR|TYRE_BLUR|TIRE_BLUR|DISC_BLUR|BODY_SHADOW|AC_CREW|PIT_CREW)",
    re.IGNORECASE,
)
_CAR_STEER_RE = re.compile(r"^(STEER_HR|STEER_LR|STEERING_WHEEL)$", re.IGNORECASE)
_CAR_INTERIOR_RE = re.compile(r"^(COCKPIT_HR|COCKPIT_LR|INTERIOR)$", re.IGNORECASE)


def _should_strip_car_node(name: str) -> bool:
    return bool(_CAR_STRIP_RE.match(name.strip()))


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
) -> None:
    """Emit meshes in a subtree relative to a local pivot (e.g. steering_wheel or interior)."""
    if not node.active or _should_strip_car_node(node.name):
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

    for ch in node.children:
        _emit_kn5_subtree_local(ch, local_m, builder, kn5, resolver, mat_cache, report, out_children, skip_names=skip_names)


def convert_car_kn5_to_glb(
    kn5: Kn5File,
    out_path: Path | str,
    max_tex_dim: int = 1024,
    lod_kn5s: Optional[Dict[str, Kn5File]] = None,
) -> ConversionReport:
    """Convert an Assetto Corsa car .kn5 (and optional lod1/lod2 .kn5s) to a GT4 Revisited .glb."""
    report = ConversionReport()
    builder = _GlbBuilder()
    resolver = _MaterialTexResolver(
        builder, max_tex_dim=max_tex_dim, report=report, is_car=True, dedup_materials=False
    )
    resolver.register_kn5_textures(kn5)
    mat_cache: Dict[int, int] = {}

    steer_nodes: List[Tuple[Kn5Node, Tuple[float, ...]]] = []
    interior_nodes: List[Tuple[Kn5Node, Tuple[float, ...]]] = []

    def walk_body(node: Kn5Node, parent_world: Tuple[float, ...]) -> None:
        if _should_strip_car_node(node.name):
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

        for ch in node.children:
            walk_body(ch, world)

    def _find_nested_steer(
        node: Kn5Node,
        node_world: Tuple[float, ...],
        found: List[Tuple[Kn5Node, Tuple[float, ...]]],
    ) -> None:
        for ch in node.children:
            if _should_strip_car_node(ch.name):
                continue
            ch_world = _mat4_mul(node_world, ch.matrix) if ch.node_class == 1 else node_world
            if _CAR_STEER_RE.match(ch.name.strip()):
                found.append((ch, ch_world))
            else:
                _find_nested_steer(ch, ch_world, found)

    walk_body(kn5.root, IDENTITY_MAT4)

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
                _emit_kn5_subtree_local(ch, IDENTITY_MAT4, builder, kn5, resolver, mat_cache, report, children)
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
            else:
                for ch in int_node.children:
                    _emit_kn5_subtree_local(ch, int_world, builder, kn5, resolver, mat_cache, report, int_children, skip_names=(_CAR_STEER_RE,))
            if uname_upper.endswith("_HR") and len(int_children) > before:
                hr_emitted = True
        if int_children:
            builder.add_node(name="interior", children=int_children, is_root=True)
            report.has_interior = True

    # Emit native AC car LODs (_lod_b/_lod_1 -> lod1, _lod_c/_lod_2 -> lod2) matching gltf.cpp separate_lods
    if lod_kn5s:
        for lod_name in ("lod1", "lod2"):
            lod_kn5 = lod_kn5s.get(lod_name)
            if lod_kn5 is None:
                continue
            resolver.register_kn5_textures(lod_kn5)
            lod_mat_cache: Dict[int, int] = {}
            lod_children: List[int] = []
            _emit_kn5_subtree_local(
                lod_kn5.root, IDENTITY_MAT4, builder, lod_kn5, resolver, lod_mat_cache, report, lod_children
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


def _cluster_tier_meshes(
    entries: List[_ColEntry],
    budget_tris: int,
) -> Tuple[List[_ColEntry], int]:
    """Topologically simplify a tier of collision meshes via 3D vertex clustering without holes."""
    if not entries or budget_tris <= 0:
        return ([], 0)

    # Order surface types by priority so higher-priority surfaces win duplicate-face ties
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
        return ([], 0)

    verts = np.vstack(v_chunks)
    faces = np.vstack(f_chunks)
    surfs = np.concatenate(s_chunks)
    total_valid = len(faces)

    def run_cluster(cell_size: float) -> Tuple[np.ndarray, np.ndarray, np.ndarray]:
        q = np.floor(verts / cell_size).astype(np.int64)
        q -= q.min(axis=0)
        # Pack (qx, qy, qz) into a single int64 key if ranges fit, else structured view
        max_q = q.max(axis=0)
        use_pack = int(max_q[0]) < (1 << 20) and int(max_q[1]) < (1 << 20) and int(max_q[2]) < (1 << 20)
        if use_pack:
            keys = (q[:, 0] << 40) | (q[:, 1] << 20) | q[:, 2]
            uniq_keys, first_idx, inv = np.unique(keys, return_index=True, return_inverse=True)
        else:
            q_contig = np.ascontiguousarray(q)
            view = q_contig.view([("x", np.int64), ("y", np.int64), ("z", np.int64)]).ravel()
            _, first_idx, inv = np.unique(view, return_index=True, return_inverse=True)

        k = len(first_idx)
        cell_q = q[first_idx]  # (k, 3) integer grid coords per cluster
        counts = np.bincount(inv, minlength=k).astype(np.float64)
        new_v = np.empty((k, 3), dtype=np.float64)
        new_v[:, 0] = np.bincount(inv, weights=verts[:, 0], minlength=k) / counts
        new_v[:, 1] = np.bincount(inv, weights=verts[:, 1], minlength=k) / counts
        new_v[:, 2] = np.bincount(inv, weights=verts[:, 2], minlength=k) / counts

        # Track highest-priority surface (lowest surf_id) per cluster cell
        cell_surf = np.full(k, len(ordered_prefixes), dtype=np.int32)
        np.minimum.at(cell_surf, inv[faces[:, 0]], surfs)
        np.minimum.at(cell_surf, inv[faces[:, 1]], surfs)
        np.minimum.at(cell_surf, inv[faces[:, 2]], surfs)

        nf = inv[faces]
        non_deg = (nf[:, 0] != nf[:, 1]) & (nf[:, 1] != nf[:, 2]) & (nf[:, 2] != nf[:, 0])
        nf = nf[non_deg]
        ns = surfs[non_deg]

        # Fill 4-cell grid-corner quads so vertex clustering never leaves diamond/corner holes
        # where 4 adjacent grid cells meet (a single small triangle can touch at most 3 of 4 cells).
        # Build (qx, qz) -> list/lookup of cell indices; for 2.5D tracks most (qx, qz) have 1 cell,
        # while overpasses/bridges have distinct qy separated by > max_step_y.
        max_step_y = max(2.5, cell_size * 1.25)
        if use_pack:
            # Map (qx, qy, qz) -> cluster id via binary search on sorted uniq_keys
            def lookup_cells(qx_arr: np.ndarray, qy_arr: np.ndarray, qz_arr: np.ndarray) -> np.ndarray:
                out = np.full(len(qx_arr), -1, dtype=np.int64)
                in_bounds = (qx_arr >= 0) & (qy_arr >= 0) & (qz_arr >= 0) & (qx_arr <= max_q[0]) & (qy_arr <= max_q[1]) & (qz_arr <= max_q[2])
                if not np.any(in_bounds):
                    return out
                probe = (qx_arr[in_bounds] << 40) | (qy_arr[in_bounds] << 20) | qz_arr[in_bounds]
                pos = np.searchsorted(uniq_keys, probe)
                valid = (pos < k) & (uniq_keys[np.minimum(pos, k - 1)] == probe)
                idx_in = np.nonzero(in_bounds)[0]
                out[idx_in[valid]] = pos[valid]
                return out

            def find_neighbor(dx: int, dz: int) -> np.ndarray:
                qx_t = cell_q[:, 0] + dx
                qz_t = cell_q[:, 2] + dz
                best_id = np.full(k, -1, dtype=np.int64)
                best_dy = np.full(k, max_step_y + 1.0, dtype=np.float64)
                for dy_q in (0, -1, 1):
                    cand = lookup_cells(qx_t, cell_q[:, 1] + dy_q, qz_t)
                    found = cand >= 0
                    if not np.any(found):
                        continue
                    dy_abs = np.abs(new_v[cand[found], 1] - new_v[found, 1])
                    better = dy_abs < best_dy[found]
                    f_idx = np.nonzero(found)[0]
                    upd = f_idx[better]
                    best_id[upd] = cand[upd]
                    best_dy[upd] = dy_abs[better]
                return best_id

            c00 = np.arange(k, dtype=np.int64)
            c10 = find_neighbor(1, 0)
            c01 = find_neighbor(0, 1)
            c11 = find_neighbor(1, 1)
            cm10 = find_neighbor(-1, 0)
            c0m1 = find_neighbor(0, -1)

            # Prevent boundary shrinkage: on outer perimeter cells (missing a neighbor on one side),
            # snap X/Z toward the true outer extent of the original vertices in that cell instead of
            # pulling the road edge inward by up to cell_size/2.
            min_x = np.full(k, np.inf, dtype=np.float64)
            max_x = np.full(k, -np.inf, dtype=np.float64)
            min_z = np.full(k, np.inf, dtype=np.float64)
            max_z = np.full(k, -np.inf, dtype=np.float64)
            np.minimum.at(min_x, inv, verts[:, 0])
            np.maximum.at(max_x, inv, verts[:, 0])
            np.minimum.at(min_z, inv, verts[:, 2])
            np.maximum.at(max_z, inv, verts[:, 2])

            snap_pos_x = (c10 < 0) & (cm10 >= 0)
            snap_neg_x = (cm10 < 0) & (c10 >= 0)
            snap_pos_z = (c01 < 0) & (c0m1 >= 0)
            snap_neg_z = (c0m1 < 0) & (c01 >= 0)
            new_v[snap_pos_x, 0] = max_x[snap_pos_x]
            new_v[snap_neg_x, 0] = min_x[snap_neg_x]
            new_v[snap_pos_z, 2] = max_z[snap_pos_z]
            new_v[snap_neg_z, 2] = min_z[snap_neg_z]

            q4 = (c10 >= 0) & (c01 >= 0) & (c11 >= 0)
            fill_f_list: List[np.ndarray] = []
            fill_s_list: List[np.ndarray] = []
            if np.any(q4):
                a, b, c, d = c00[q4], c10[q4], c01[q4], c11[q4]
                s_quad = np.minimum(np.minimum(cell_surf[a], cell_surf[b]), np.minimum(cell_surf[c], cell_surf[d]))
                fill_f_list.append(np.column_stack((a, c, d)))
                fill_s_list.append(s_quad)
                fill_f_list.append(np.column_stack((a, d, b)))
                fill_s_list.append(s_quad)

            # Keep original clustered triangles that span >1 cell (coarse meshes) or sit on partial boundaries
            if len(nf) > 0:
                tri_q = cell_q[nf]  # (T, 3, 3)
                span_x = tri_q[:, :, 0].max(axis=1) - tri_q[:, :, 0].min(axis=1)
                span_z = tri_q[:, :, 2].max(axis=1) - tri_q[:, :, 2].min(axis=1)
                # Keep coarse triangles (>1 cell) plus any triangle whose min-(qx,qz) anchor is NOT a filled q4 quad
                min_qx = tri_q[:, :, 0].min(axis=1)
                min_qz = tri_q[:, :, 2].min(axis=1)
                min_qy = tri_q[:, :, 1].min(axis=1)
                anchor = lookup_cells(min_qx, min_qy, min_qz)
                in_q4 = (anchor >= 0) & q4[np.maximum(anchor, 0)]
                keep_orig = (span_x > 1) | (span_z > 1) | (~in_q4)
                if np.any(keep_orig):
                    fill_f_list.append(nf[keep_orig])
                    fill_s_list.append(ns[keep_orig])

            if fill_f_list:
                nf = np.vstack(fill_f_list)
                ns = np.concatenate(fill_s_list)
            else:
                nf = np.zeros((0, 3), dtype=np.int64)
                ns = np.zeros(0, dtype=np.int32)

        if len(nf) == 0:
            return (new_v, nf, ns)

        # Deduplicate unordered vertex triples, keeping highest-priority surface (lowest ns)
        sf = np.sort(nf, axis=1)
        if k < (1 << 20):
            tkeys = (sf[:, 0].astype(np.int64) << 40) | (sf[:, 1].astype(np.int64) << 20) | sf[:, 2].astype(np.int64)
            order = np.lexsort((ns, tkeys))
            tkeys_s = tkeys[order]
            keep_first = np.empty(len(tkeys_s), dtype=bool)
            keep_first[0] = True
            keep_first[1:] = tkeys_s[1:] != tkeys_s[:-1]
            sel = order[keep_first]
        else:
            order = np.lexsort((ns, sf[:, 2], sf[:, 1], sf[:, 0]))
            sf_s = sf[order]
            keep_first = np.empty(len(sf_s), dtype=bool)
            keep_first[0] = True
            keep_first[1:] = np.any(sf_s[1:] != sf_s[:-1], axis=1)
            sel = order[keep_first]

        nf = nf[sel]
        ns = ns[sel]
        walk_mask = _filter_walkable_faces(new_v, nf)
        return (new_v, nf[walk_mask], ns[walk_mask])

    if total_valid <= budget_tris:
        out_v, out_f, out_s = verts, faces, surfs
    else:
        lo = 0.05
        hi = 0.5
        best = run_cluster(hi)
        while len(best[1]) > budget_tris and hi < 256.0:
            lo = hi
            hi *= 2.0
            best = run_cluster(hi)

        if len(best[1]) <= budget_tris:
            for _ in range(14):
                mid = 0.5 * (lo + hi)
                cand = run_cluster(mid)
                if len(cand[1]) <= budget_tris:
                    hi = mid
                    best = cand
                else:
                    lo = mid
        out_v, out_f, out_s = best

    # Emit one compact mesh per surface prefix (world space -> IDENTITY_MAT4)
    result: List[_ColEntry] = []
    for sid, prefix in enumerate(ordered_prefixes):
        f_sub = out_f[out_s == sid]
        if len(f_sub) == 0:
            continue
        uniq_v, remap = np.unique(f_sub.ravel(), return_inverse=True)
        sub_v = out_v[uniq_v]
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
    return (result, len(out_f))


def _simplify_col_entries_topological(
    col_entries: List[_ColEntry],
    max_triangles: int = MAX_COL_TRIANGLES,
) -> Tuple[List[_ColEntry], int, int, bool]:
    """Simplify COL_* meshes topologically without holes to fit GT4 Runway's 21,845-tri ceiling."""
    if not col_entries:
        return ([], 0, 0, False)

    # Count valid walkable triangles before simplification
    tier0: List[_ColEntry] = []
    tier1: List[_ColEntry] = []
    t0_valid = 0
    t1_valid = 0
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
        else:
            tier1.append(e)
            t1_valid += n_valid

    total_before = t0_valid + t1_valid
    if total_before <= max_triangles:
        return (col_entries, total_before, total_before, False)

    target_total = max(1, max_triangles - 64)
    if tier0 and tier1:
        budget_t0 = min(t0_valid, max(int(target_total * 0.80), target_total - t1_valid))
    elif tier0:
        budget_t0 = target_total
    else:
        budget_t0 = 0

    out_entries: List[_ColEntry] = []
    res_t0, used_t0 = _cluster_tier_meshes(tier0, budget_t0)
    out_entries.extend(res_t0)

    budget_t1 = max(0, target_total - used_t0)
    res_t1, used_t1 = _cluster_tier_meshes(tier1, budget_t1)
    out_entries.extend(res_t1)

    total_after = used_t0 + used_t1
    return (out_entries, total_before, total_after, True)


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
) -> ConversionReport:
    """Convert an Assetto Corsa track .kn5 to a GT4 Revisited .glb.

    Features:
      - Lazy texture resolution & material deduplication (prunes unused normal/detail/map textures).
      - World-space scenery batching by material (opaque/MASK: 1 mesh per unique material since
        gt4r's gltf_course.cpp performs per-triangle 40m sectoring; BLEND: spatially batched per
        material in ~160m cells so Quest 3 frustum-culls distant blended fences/decals).
      - Compacted vertices (eliminates AC's 500k-vertex unreferenced shared buffers).
      - Merged world-space WALL_* collision mesh without unused normals/UVs.
      - Distant-LOD duplicate filtering (skips nodes with lod_in >= 1.0).
    """
    report = ConversionReport()
    builder = _GlbBuilder()
    resolver = _MaterialTexResolver(
        builder, max_tex_dim=max_tex_dim, report=report, is_car=False, dedup_materials=True
    )
    resolver.register_kn5_textures(kn5)
    mat_cache: Dict[int, int] = {}

    col_entries: List[_ColEntry] = []
    wall_entries: List[Tuple[str, Tuple[float, ...], List[Tuple[float, float, float]], List[int]]] = []
    time_pairs: Dict[int, Dict[str, Tuple[float, float, float]]] = {}
    time_singles: Dict[int, Tuple[float, ...]] = {}

    # Scenery batch buckets: key = (gl_mat_idx_or_-1, cell_x_or_None, cell_z_or_None)
    # value = list of (source_name, pos_f32, nrm_f32, uv_f32, idx_i64)
    scenery_buckets: Dict[
        Tuple[int, Optional[int], Optional[int]],
        List[Tuple[str, np.ndarray, np.ndarray, np.ndarray, np.ndarray]],
    ] = {}
    sky_nodes_out: List[Tuple[str, Optional[int], np.ndarray, np.ndarray, np.ndarray, np.ndarray]] = []

    def walk_track(node: Kn5Node, parent_world: Tuple[float, ...]) -> None:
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
            elif is_wall:
                wall_entries.append((raw_name, world, node.positions, list(node.indices)))

            # Visual mesh: skip distant-LOD substitute meshes (lod_in >= 1.0) that would duplicate
            # close-up geometry and cause Z-fighting in GT4.
            if node.is_visible and node.is_renderable and node.lod_in < 1.0:
                gl_mat = resolver.resolve_material(kn5, node.material_id, mat_cache)
                pos_w, nrm_w, uv_w, idx_w = _transform_mesh_world(
                    node.positions, node.normals, node.uvs, node.indices, world
                )
                if len(idx_w) >= 3:
                    if len(pos_w) < len(node.positions):
                        report.vertices_compacted += len(node.positions) - len(pos_w)
                    vis_name = f"VIS_{raw_name}" if (col_info is not None or is_wall) else (raw_name or "scenery")
                    if raw_name.upper().startswith("SKY_"):
                        sky_nodes_out.append((raw_name, gl_mat, pos_w, nrm_w, uv_w, idx_w))
                    else:
                        report.batched_nodes_before += 1
                        mat_key = gl_mat if gl_mat is not None else -1
                        is_blend = (
                            gl_mat is not None
                            and builder._materials[gl_mat].get("alphaMode") == "BLEND"
                        )
                        if is_blend and batch_blend_cell_size > 0.0:
                            mid_x = 0.5 * (float(pos_w[:, 0].min()) + float(pos_w[:, 0].max()))
                            mid_z = 0.5 * (float(pos_w[:, 2].min()) + float(pos_w[:, 2].max()))
                            cx = int(math.floor(mid_x / batch_blend_cell_size))
                            cz = int(math.floor(mid_z / batch_blend_cell_size))
                            bkey: Tuple[int, Optional[int], Optional[int]] = (mat_key, cx, cz)
                        else:
                            bkey = (mat_key, None, None)
                        scenery_buckets.setdefault(bkey, []).append((vis_name, pos_w, nrm_w, uv_w, idx_w))

        for ch in node.children:
            walk_track(ch, world)

    walk_track(kn5.root, IDENTITY_MAT4)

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

    # Emit merged WALL_* collision mesh (positions + indices only; gltf_course.cpp ignores normals/UVs)
    if wall_entries:
        w_pos_list = []
        w_idx_list = []
        w_voff = 0
        for _wname, w_world, w_pos, w_idx in wall_entries:
            pw, _nw, _uw, iw = _transform_mesh_world(w_pos, [], [], w_idx, w_world)
            if len(iw) < 3:
                continue
            if len(pw) < len(w_pos):
                report.vertices_compacted += len(w_pos) - len(pw)
            w_pos_list.append(pw)
            w_idx_list.append(iw + w_voff)
            w_voff += len(pw)
        if w_pos_list:
            wall_node_name = f"WALL_{wall_entries[0][0]}" if len(wall_entries) == 1 else "WALL_TRACK"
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

    # Enforce GT4 Runway 65,535-vertex (21,845-triangle) limit on COL_* meshes via
    # watertight 3D spatial vertex clustering (preserves surface continuity without holes).
    col_entries, total_before, total_after, was_simplified = _simplify_col_entries_topological(
        col_entries, max_triangles=MAX_COL_TRIANGLES
    )
    report.col_triangles_before = total_before
    report.col_triangles_after = total_after
    report.col_decimated = was_simplified
    if was_simplified:
        report.warnings.append(
            f"COL_* collision meshes total {total_before} triangles ({total_before * 3} unshared verts), "
            f"exceeding GT4 Runway 65535-vertex limit; topologically simplified to {total_after} triangles."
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
