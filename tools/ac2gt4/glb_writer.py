"""glTF 2.0 Binary (.glb) writer with Assetto Corsa -> GT4 Revisited node mapping."""

from __future__ import annotations

import configparser
import json
import math
import re
import struct
from dataclasses import dataclass, field
from pathlib import Path
from typing import Dict, List, Optional, Sequence, Tuple

import numpy as np

from .ai_parser import SyntheticCheckpoint
from .kn5_parser import Kn5File, Kn5Material, Kn5Node
from .tex_opt import optimize_texture_to_png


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
        positions: Sequence[Tuple[float, float, float]],
        normals: Sequence[Tuple[float, float, float]],
        uvs: Sequence[Tuple[float, float]],
        indices: Sequence[int],
        material_idx: Optional[int] = None,
    ) -> int:
        vcount = len(positions)
        if vcount == 0 or len(indices) < 3:
            raise ValueError(f"Empty mesh '{name}'")

        # POSITION
        pos_buf = bytearray(vcount * 12)
        min_p = [float("inf"), float("inf"), float("inf")]
        max_p = [float("-inf"), float("-inf"), float("-inf")]
        for i, (x, y, z) in enumerate(positions):
            struct.pack_into("<3f", pos_buf, i * 12, x, y, z)
            if x < min_p[0]: min_p[0] = x
            if y < min_p[1]: min_p[1] = y
            if z < min_p[2]: min_p[2] = z
            if x > max_p[0]: max_p[0] = x
            if y > max_p[1]: max_p[1] = y
            if z > max_p[2]: max_p[2] = z

        pos_bv = self.add_buffer_view(bytes(pos_buf), target=34962)
        pos_acc = len(self._accessors)
        self._accessors.append({
            "bufferView": pos_bv,
            "componentType": 5126,
            "count": vcount,
            "type": "VEC3",
            "min": min_p,
            "max": max_p,
        })

        attrs: dict = {"POSITION": pos_acc}

        # NORMAL
        if len(normals) == vcount:
            nrm_buf = bytearray(vcount * 12)
            for i, (nx, ny, nz) in enumerate(normals):
                struct.pack_into("<3f", nrm_buf, i * 12, nx, ny, nz)
            nrm_bv = self.add_buffer_view(bytes(nrm_buf), target=34962)
            nrm_acc = len(self._accessors)
            self._accessors.append({
                "bufferView": nrm_bv,
                "componentType": 5126,
                "count": vcount,
                "type": "VEC3",
            })
            attrs["NORMAL"] = nrm_acc

        # TEXCOORD_0
        if len(uvs) == vcount:
            uv_buf = bytearray(vcount * 8)
            for i, (u, v) in enumerate(uvs):
                struct.pack_into("<2f", uv_buf, i * 8, u, v)
            uv_bv = self.add_buffer_view(bytes(uv_buf), target=34962)
            uv_acc = len(self._accessors)
            self._accessors.append({
                "bufferView": uv_bv,
                "componentType": 5126,
                "count": vcount,
                "type": "VEC2",
            })
            attrs["TEXCOORD_0"] = uv_acc

        # INDICES
        max_idx = max(indices)
        if max_idx <= 65535:
            idx_bytes = struct.pack(f"<{len(indices)}H", *indices)
            comp_type = 5123
        else:
            idx_bytes = struct.pack(f"<{len(indices)}I", *indices)
            comp_type = 5125
        idx_bv = self.add_buffer_view(idx_bytes, target=34963)
        idx_acc = len(self._accessors)
        self._accessors.append({
            "bufferView": idx_bv,
            "componentType": comp_type,
            "count": len(indices),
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


def _build_materials_and_textures(
    kn5: Kn5File,
    builder: _GlbBuilder,
    max_tex_dim: int,
    report: ConversionReport,
    tex_by_name: Optional[Dict[str, int]] = None,
) -> Dict[int, int]:
    """Convert KN5 textures & materials into glTF embedded PNGs & PBR materials."""
    if tex_by_name is None:
        tex_by_name = {}
    for kn5_tex in kn5.textures:
        if not kn5_tex.data:
            continue
        key = kn5_tex.name.lower()
        if key in tex_by_name:
            continue
        png_bytes, _w, _h = optimize_texture_to_png(kn5_tex.data, max_dim=max_tex_dim, name=kn5_tex.name)
        tex_idx = builder.add_image_png(png_bytes, kn5_tex.name)
        tex_by_name[key] = tex_idx
    report.textures_written = len(tex_by_name)

    mat_map: Dict[int, int] = {}
    for idx, km in enumerate(kn5.materials):
        mat_name = km.name or f"mat_{idx}"
        shader_l = km.shader.lower()
        # Preserve role hints for GT4's gltf.cpp role_of()
        if "windscreen" in shader_l and "glass" not in mat_name.lower():
            mat_name = f"{mat_name}_glass"

        pbr: dict = {
            "baseColorFactor": [1.0, 1.0, 1.0, 1.0],
            "metallicFactor": 0.1,
            "roughnessFactor": 0.7,
        }
        for slot_name in ("txDiffuse", "txDetail", "txMaps"):
            diff_tex = km.get_texture(slot_name)
            if diff_tex and diff_tex.lower() in tex_by_name:
                pbr["baseColorTexture"] = {"index": tex_by_name[diff_tex.lower()]}
                break

        ks_diff = km.get_property("ksDiffuse")
        # In AC shaders, ksDiffuse scales HDR sun response (often 0.10..0.45); applying it raw to
        # textured glTF materials crushes albedo in GT4's normalized lighting. Keep [1,1,1,1] when
        # a baseColorTexture is present and only use ksDiffuse for untextured materials.
        if "baseColorTexture" not in pbr and ks_diff is not None and 0.05 <= ks_diff.value_a <= 1.0:
            v = ks_diff.value_a
            pbr["baseColorFactor"] = [v, v, v, 1.0]

        mat_dict: dict = {
            "name": mat_name,
            "pbrMetallicRoughness": pbr,
        }
        if km.blend_mode == 1:
            mat_dict["alphaMode"] = "BLEND"
        elif km.alpha_tested or km.blend_mode == 2:
            mat_dict["alphaMode"] = "MASK"
            mat_dict["alphaCutoff"] = 0.5

        mat_map[idx] = builder.add_material(mat_dict)

    report.materials_written += len(mat_map)
    return mat_map


# ---- Car conversion ----------------------------------------------------------------

_CAR_STRIP_RE = re.compile(r"^(WHEEL_|DRIVER|COLLIDER)", re.IGNORECASE)
_CAR_STEER_RE = re.compile(r"^(STEER_HR|STEER_LR|STEERING_WHEEL)$", re.IGNORECASE)
_CAR_INTERIOR_RE = re.compile(r"^(COCKPIT_HR|COCKPIT_LR|INTERIOR)$", re.IGNORECASE)


def _should_strip_car_node(name: str) -> bool:
    return bool(_CAR_STRIP_RE.match(name.strip()))


def _emit_kn5_subtree_local(
    node: Kn5Node,
    parent_local: Tuple[float, ...],
    builder: _GlbBuilder,
    mat_map: Dict[int, int],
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
        mesh_idx = builder.add_mesh(
            name=node.name or "mesh",
            positions=node.positions,
            normals=node.normals,
            uvs=node.uvs,
            indices=node.indices,
            material_idx=mat_map.get(node.material_id),
        )
        report.meshes_written += 1
        n_idx = builder.add_node(name=node.name or "mesh", matrix=local_m, mesh_idx=mesh_idx, is_root=False)
        out_children.append(n_idx)

    for ch in node.children:
        _emit_kn5_subtree_local(ch, local_m, builder, mat_map, report, out_children, skip_names=skip_names)


def convert_car_kn5_to_glb(
    kn5: Kn5File,
    out_path: Path | str,
    max_tex_dim: int = 1024,
    lod_kn5s: Optional[Dict[str, Kn5File]] = None,
) -> ConversionReport:
    """Convert an Assetto Corsa car .kn5 (and optional lod1/lod2 .kn5s) to a GT4 Revisited .glb."""
    report = ConversionReport()
    builder = _GlbBuilder()
    tex_by_name: Dict[str, int] = {}
    mat_map = _build_materials_and_textures(
        kn5, builder, max_tex_dim=max_tex_dim, report=report, tex_by_name=tex_by_name
    )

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
            mesh_idx = builder.add_mesh(
                name=node.name or "body_part",
                positions=node.positions,
                normals=node.normals,
                uvs=node.uvs,
                indices=node.indices,
                material_idx=mat_map.get(node.material_id),
            )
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
            ch_world = _mat4_mul(node_world, ch.matrix) if ch.node_class == 1 else node_world
            if _CAR_STEER_RE.match(ch.name.strip()):
                found.append((ch, ch_world))
            elif ch.active:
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
            m_idx = builder.add_mesh(
                name="steering_wheel_mesh",
                positions=steer_node.positions,
                normals=steer_node.normals,
                uvs=steer_node.uvs,
                indices=steer_node.indices,
                material_idx=mat_map.get(steer_node.material_id),
            )
            report.meshes_written += 1
            builder.add_node(name="steering_wheel", matrix=steer_world, mesh_idx=m_idx, is_root=True)
            report.has_steering_wheel = True
        else:
            for ch in steer_node.children:
                _emit_kn5_subtree_local(ch, IDENTITY_MAT4, builder, mat_map, report, children)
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
                m_idx = builder.add_mesh(
                    name=int_node.name or "interior_mesh",
                    positions=int_node.positions,
                    normals=int_node.normals,
                    uvs=int_node.uvs,
                    indices=int_node.indices,
                    material_idx=mat_map.get(int_node.material_id),
                )
                report.meshes_written += 1
                int_children.append(builder.add_node(name=int_node.name or "interior_mesh", matrix=int_world, mesh_idx=m_idx, is_root=False))
            else:
                for ch in int_node.children:
                    _emit_kn5_subtree_local(ch, int_world, builder, mat_map, report, int_children, skip_names=(_CAR_STEER_RE,))
            if uname_upper.endswith("_HR") and len(int_children) > before:
                hr_emitted = True
        if int_children:
            builder.add_node(name="interior", children=int_children, is_root=True)
            report.has_interior = True

    # Emit native AC car LODs (_lod_b -> lod1, _lod_c -> lod2) matching gltf.cpp separate_lods
    if lod_kn5s:
        for lod_name in ("lod1", "lod2"):
            lod_kn5 = lod_kn5s.get(lod_name)
            if lod_kn5 is None:
                continue
            lod_mat_map = _build_materials_and_textures(
                lod_kn5, builder, max_tex_dim=max_tex_dim, report=report, tex_by_name=tex_by_name
            )
            lod_children: List[int] = []
            _emit_kn5_subtree_local(
                lod_kn5.root, IDENTITY_MAT4, builder, lod_mat_map, report, lod_children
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


def convert_track_kn5_to_glb(
    kn5: Kn5File,
    out_path: Path | str,
    max_tex_dim: int = 2048,
    synthetic_checkpoints: Optional[Sequence[SyntheticCheckpoint]] = None,
    extra_col_rules: Sequence[Tuple[re.Pattern, str, int]] = (),
) -> ConversionReport:
    """Convert an Assetto Corsa track .kn5 to a GT4 Revisited .glb."""
    report = ConversionReport()
    builder = _GlbBuilder()
    mat_map = _build_materials_and_textures(kn5, builder, max_tex_dim=max_tex_dim, report=report)

    col_entries: List[_ColEntry] = []
    time_pairs: Dict[int, Dict[str, Tuple[float, float, float]]] = {}
    time_singles: Dict[int, Tuple[float, ...]] = {}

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
                w_mesh = builder.add_mesh(
                    name=f"WALL_{raw_name}",
                    positions=node.positions,
                    normals=node.normals,
                    uvs=node.uvs,
                    indices=node.indices,
                )
                report.meshes_written += 1
                builder.add_node(name=f"WALL_{raw_name}", matrix=world, mesh_idx=w_mesh, is_root=True)

            # Visual mesh: keep separate per node for Quest 3 frustum culling!
            # In AC, 1ROAD/1KERB/1GRASS/1WALL are usually both physics and visual;
            # emit VIS_<name> whenever the mesh is visible and renderable.
            if node.is_visible and node.is_renderable:
                vis_name = f"VIS_{raw_name}" if (col_info is not None or is_wall) else (raw_name or "scenery")
                v_mesh = builder.add_mesh(
                    name=vis_name,
                    positions=node.positions,
                    normals=node.normals,
                    uvs=node.uvs,
                    indices=node.indices,
                    material_idx=mat_map.get(node.material_id),
                )
                report.meshes_written += 1
                builder.add_node(name=vis_name, matrix=world, mesh_idx=v_mesh, is_root=True)

        for ch in node.children:
            walk_track(ch, world)

    walk_track(kn5.root, IDENTITY_MAT4)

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
        )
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
