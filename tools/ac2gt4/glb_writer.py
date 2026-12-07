"""glTF 2.0 Binary (.glb) writer with Assetto Corsa -> GT4 Revisited node mapping."""

from __future__ import annotations

import json
import math
import re
import struct
from dataclasses import dataclass, field
from pathlib import Path
from typing import Dict, List, Optional, Sequence, Tuple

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
) -> Dict[int, int]:
    """Convert KN5 textures & materials into glTF embedded PNGs & PBR materials."""
    tex_by_name: Dict[str, int] = {}
    for kn5_tex in kn5.textures:
        if not kn5_tex.data:
            continue
        png_bytes, _w, _h = optimize_texture_to_png(kn5_tex.data, max_dim=max_tex_dim, name=kn5_tex.name)
        tex_idx = builder.add_image_png(png_bytes, kn5_tex.name)
        tex_by_name[kn5_tex.name.lower()] = tex_idx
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
        diff_tex = km.get_texture("txDiffuse", "txMaps", "txDetail")
        if diff_tex and diff_tex.lower() in tex_by_name:
            pbr["baseColorTexture"] = {"index": tex_by_name[diff_tex.lower()]}

        ks_diff = km.get_property("ksDiffuse")
        if ks_diff is not None and 0.05 <= ks_diff.value_a <= 1.0:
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

    report.materials_written = len(mat_map)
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
) -> ConversionReport:
    """Convert an Assetto Corsa car .kn5 to a GT4 Revisited .glb."""
    report = ConversionReport()
    builder = _GlbBuilder()
    mat_map = _build_materials_and_textures(kn5, builder, max_tex_dim=max_tex_dim, report=report)

    steer_nodes: List[Tuple[Kn5Node, Tuple[float, ...]]] = []
    interior_nodes: List[Tuple[Kn5Node, Tuple[float, ...]]] = []

    def walk_body(node: Kn5Node, parent_world: Tuple[float, ...]) -> None:
        if not node.active or _should_strip_car_node(node.name):
            return
        world = _mat4_mul(parent_world, node.matrix) if node.node_class == 1 else parent_world

        uname = node.name.strip()
        if _CAR_STEER_RE.match(uname):
            steer_nodes.append((node, world))
            return
        if _CAR_INTERIOR_RE.match(uname):
            interior_nodes.append((node, world))
            # Also scan inside COCKPIT_HR for a nested STEER_HR so the steering wheel stays separate!
            _find_nested_steer(node, world, steer_nodes)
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
            if not ch.active:
                continue
            ch_world = _mat4_mul(node_world, ch.matrix) if ch.node_class == 1 else node_world
            if _CAR_STEER_RE.match(ch.name.strip()):
                found.append((ch, ch_world))
            else:
                _find_nested_steer(ch, ch_world, found)

    walk_body(kn5.root, IDENTITY_MAT4)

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

    # Emit interior (from COCKPIT_HR), skipping any nested STEER_HR already extracted above
    if interior_nodes:
        int_children: List[int] = []
        for int_node, int_world in interior_nodes:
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
        if int_children:
            builder.add_node(name="interior", children=int_children, is_root=True)
            report.has_interior = True

    Path(out_path).write_bytes(builder.to_glb_bytes())
    return report


# ---- Track conversion --------------------------------------------------------------

_TRACK_COL_RULES: List[Tuple[re.Pattern, str, int]] = [
    # (pattern, gt4_prefix, priority: lower = higher priority kept during decimation)
    (re.compile(r"^[0-9]*ROAD", re.IGNORECASE), "COL_ASPHALT_", 0),
    (re.compile(r"^[0-9]*PIT", re.IGNORECASE), "COL_PIT_", 0),
    (re.compile(r"^[0-9]*(KERB|CURB)", re.IGNORECASE), "COL_CURB_", 1),
    (re.compile(r"^[0-9]*CONC", re.IGNORECASE), "COL_CONCRETE_", 1),
    (re.compile(r"^[0-9]*(SAND|GRAVEL)", re.IGNORECASE), "COL_GRAVEL_", 2),
    (re.compile(r"^[0-9]*DIRT", re.IGNORECASE), "COL_DIRT_", 2),
    (re.compile(r"^[0-9]*GRASS", re.IGNORECASE), "COL_GRASS_", 3),
    (re.compile(r"^[0-9]*SNOW", re.IGNORECASE), "COL_SNOW_", 2),
]

_TRACK_WALL_RE = re.compile(r"^[0-9]*WALL", re.IGNORECASE)
_AC_START_RE = re.compile(r"^AC_START_(\d+)$", re.IGNORECASE)
_AC_TIME_LR_RE = re.compile(r"^AC_TIME_(\d+)_(L|R)$", re.IGNORECASE)
_AC_TIME_SINGLE_RE = re.compile(r"^AC_TIME_(\d+)$", re.IGNORECASE)


def _classify_track_col(name: str) -> Optional[Tuple[str, int]]:
    for pat, prefix, prio in _TRACK_COL_RULES:
        if pat.match(name):
            return (prefix, prio)
    return None


@dataclass
class _ColEntry:
    gt4_name: str
    priority: int
    world: Tuple[float, ...]
    positions: List[Tuple[float, float, float]]
    indices: List[int]

    @property
    def tri_count(self) -> int:
        return len(self.indices) // 3


def _decimate_triangles_stride(indices: List[int], keep_ratio: float) -> List[int]:
    """Deterministic uniform triangle decimation when COL_* exceeds GT4's 65535-vertex budget."""
    tri_count = len(indices) // 3
    if tri_count <= 2 or keep_ratio >= 0.999:
        return indices
    target = max(1, int(math.floor(tri_count * keep_ratio)))
    step = tri_count / float(target)
    out: List[int] = []
    for k in range(target):
        ti = min(tri_count - 1, int(k * step))
        base = ti * 3
        out.extend((indices[base], indices[base + 1], indices[base + 2]))
    return out


def convert_track_kn5_to_glb(
    kn5: Kn5File,
    out_path: Path | str,
    max_tex_dim: int = 2048,
    synthetic_checkpoints: Optional[Sequence[SyntheticCheckpoint]] = None,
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
            col_info = _classify_track_col(raw_name)
            is_wall = bool(_TRACK_WALL_RE.match(raw_name))

            if col_info is not None:
                prefix, prio = col_info
                col_entries.append(
                    _ColEntry(
                        gt4_name=f"{prefix}{raw_name}",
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

    # Enforce GT4 Runway 65,535-vertex (21,845-triangle) limit on COL_* meshes
    total_col_tris = sum(e.tri_count for e in col_entries)
    report.col_triangles_before = total_col_tris
    if total_col_tris > MAX_COL_TRIANGLES:
        report.col_decimated = True
        keep_ratio = (MAX_COL_TRIANGLES * 0.95) / float(total_col_tris)
        report.warnings.append(
            f"COL_* collision meshes total {total_col_tris} triangles ({total_col_tris * 3} unshared verts), "
            f"exceeding GT4 Runway 65535-vertex limit; decimating to ~{int(total_col_tris * keep_ratio)} triangles."
        )
        for entry in col_entries:
            # Give slight preference to asphalt/curbs (prio 0-1) over grass/gravel runoff (prio 2-3)
            prio_factor = min(1.0, keep_ratio * (1.15 if entry.priority <= 1 else 0.75))
            entry.indices = _decimate_triangles_stride(entry.indices, prio_factor)
        # Final safety clamp if still over budget
        after = sum(e.tri_count for e in col_entries)
        if after > MAX_COL_TRIANGLES:
            hard_ratio = (MAX_COL_TRIANGLES - len(col_entries)) / float(after)
            for entry in col_entries:
                entry.indices = _decimate_triangles_stride(entry.indices, max(0.05, hard_ratio))

    report.col_triangles_after = sum(e.tri_count for e in col_entries)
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
