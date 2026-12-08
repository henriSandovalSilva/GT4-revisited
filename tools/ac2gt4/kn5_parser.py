"""Binary parser for Assetto Corsa .kn5 files (versions 5 and 6)."""

from __future__ import annotations

import io
import struct
from dataclasses import dataclass, field
from pathlib import Path
from typing import BinaryIO, List, Optional, Tuple


KN5_MAGIC = b"sc6969"
KN5_ENC_MARKER = b"__AC_SHADERS_PATCH_KN5ENC"


class Kn5Error(Exception):
    """Base error for invalid or unsupported KN5 files."""


class EncryptedKn5Error(Kn5Error):
    """Raised when a KN5 file is encrypted by CSP/AC shaders patch."""


@dataclass
class Kn5Texture:
    name: str
    active: int
    data: bytes


@dataclass
class Kn5MaterialProperty:
    name: str
    value_a: float
    value_b: Tuple[float, float]
    value_c: Tuple[float, float, float]
    value_d: Tuple[float, float, float, float]


@dataclass
class Kn5TextureMapping:
    name: str
    slot: int
    texture: str


@dataclass
class Kn5Material:
    name: str
    shader: str
    blend_mode: int  # 0=Opaque, 1=AlphaBlend, 2=AlphaToCoverage
    alpha_tested: bool
    depth_mode: int
    properties: List[Kn5MaterialProperty] = field(default_factory=list)
    textures: List[Kn5TextureMapping] = field(default_factory=list)

    def get_texture(self, *slot_names: str) -> Optional[str]:
        for slot_name in slot_names:
            target = slot_name.lower()
            for mapping in self.textures:
                if mapping.name.lower() == target and mapping.texture:
                    return mapping.texture
        return None

    def get_property(self, name: str) -> Optional[Kn5MaterialProperty]:
        target = name.lower()
        for prop in self.properties:
            if prop.name.lower() == target:
                return prop
        return None


@dataclass
class Kn5Node:
    node_class: int  # 1=Dummy, 2=Mesh, 3=SkinnedMesh
    name: str
    active: bool = True
    # 4x4 matrix stored as 16 floats.
    # DirectX row-major (for row vectors) has identical memory layout to glTF column-major (for column vectors):
    # translation lives at indices 12, 13, 14.
    matrix: Tuple[float, ...] = (
        1.0, 0.0, 0.0, 0.0,
        0.0, 1.0, 0.0, 0.0,
        0.0, 0.0, 1.0, 0.0,
        0.0, 0.0, 0.0, 1.0,
    )
    # Mesh / SkinnedMesh fields
    cast_shadows: bool = True
    is_visible: bool = True
    is_transparent: bool = False
    is_renderable: bool = True
    material_id: int = -1
    layer: int = 0
    lod_in: float = 0.0
    lod_out: float = 0.0
    # Flat arrays of floats/ints for fast packing into glTF buffers
    positions: List[Tuple[float, float, float]] = field(default_factory=list)
    normals: List[Tuple[float, float, float]] = field(default_factory=list)
    uvs: List[Tuple[float, float]] = field(default_factory=list)
    indices: List[int] = field(default_factory=list)
    children: List["Kn5Node"] = field(default_factory=list)


@dataclass
class Kn5File:
    version: int
    textures: List[Kn5Texture]
    materials: List[Kn5Material]
    root: Kn5Node


class _Reader:
    def __init__(self, stream: BinaryIO) -> None:
        self._s = stream

    def read_exact(self, n: int) -> bytes:
        data = self._s.read(n)
        if len(data) != n:
            raise Kn5Error(f"Unexpected EOF while reading {n} bytes (got {len(data)})")
        return data

    def u8(self) -> int:
        return struct.unpack("<B", self.read_exact(1))[0]

    def i32(self) -> int:
        return struct.unpack("<i", self.read_exact(4))[0]

    def u32(self) -> int:
        return struct.unpack("<I", self.read_exact(4))[0]

    def f32(self) -> float:
        return struct.unpack("<f", self.read_exact(4))[0]

    def floats(self, count: int) -> Tuple[float, ...]:
        return struct.unpack(f"<{count}f", self.read_exact(4 * count))

    def string(self) -> str:
        length = self.u32()
        if length > 10 * 1024 * 1024:
            raise Kn5Error(f"Absurd string length in KN5: {length}")
        raw = self.read_exact(length)
        try:
            text = raw.decode("utf-8")
        except UnicodeDecodeError:
            text = raw.decode("latin-1", errors="replace")
        # Strip embedded C-string NUL terminators present in some community KN5 exports
        if "\x00" in text:
            text = text.split("\x00", 1)[0]
        return text


def _read_node(r: _Reader, depth: int = 0) -> Kn5Node:
    if depth > 128:
        raise Kn5Error("KN5 node hierarchy exceeds maximum depth (128)")
    node_class = r.i32()
    name = r.string()
    child_count = r.i32()
    active = bool(r.u8())

    if node_class == 1:  # Dummy
        matrix = r.floats(16)
        node = Kn5Node(node_class=1, name=name, active=active, matrix=matrix)
    elif node_class in (2, 3):  # Mesh or SkinnedMesh
        cast_shadows = bool(r.u8())
        is_visible = bool(r.u8())
        is_transparent = bool(r.u8())

        if node_class == 3:
            bone_count = r.i32()
            for _ in range(bone_count):
                _bone_name = r.string()
                _bone_mat = r.floats(16)

        vert_count = r.i32()
        if vert_count < 0 or vert_count > 20_000_000:
            raise Kn5Error(f"Invalid vertex count {vert_count} in node '{name}'")

        positions: List[Tuple[float, float, float]] = []
        normals: List[Tuple[float, float, float]] = []
        uvs: List[Tuple[float, float]] = []

        if node_class == 2:
            raw_v = r.read_exact(vert_count * 44)
            for px, py, pz, nx, ny, nz, u, v, _tx, _ty, _tz in struct.iter_unpack("<11f", raw_v):
                positions.append((px, py, pz))
                normals.append((nx, ny, nz))
                uvs.append((u, v))
        else:
            raw_v = r.read_exact(vert_count * 76)
            for vals in struct.iter_unpack("<19f", raw_v):
                positions.append((vals[0], vals[1], vals[2]))
                normals.append((vals[3], vals[4], vals[5]))
                uvs.append((vals[6], vals[7]))

        idx_count = r.i32()
        if idx_count < 0 or idx_count > 60_000_000:
            raise Kn5Error(f"Invalid index count {idx_count} in node '{name}'")
        raw_i = r.read_exact(idx_count * 2)
        indices = list(struct.unpack(f"<{idx_count}H", raw_i))

        material_id = r.i32()
        layer = r.i32()
        lod_in = r.f32()
        lod_out = r.f32()

        is_renderable = True
        if node_class == 2:
            _bsphere = r.floats(4)
            is_renderable = bool(r.u8())

        node = Kn5Node(
            node_class=node_class,
            name=name,
            active=active,
            cast_shadows=cast_shadows,
            is_visible=is_visible,
            is_transparent=is_transparent,
            is_renderable=is_renderable,
            material_id=material_id,
            layer=layer,
            lod_in=lod_in,
            lod_out=lod_out,
            positions=positions,
            normals=normals,
            uvs=uvs,
            indices=indices,
        )
    else:
        raise Kn5Error(f"Unknown KN5 node class {node_class} for node '{name}'")

    if child_count < 0 or child_count > 100_000:
        raise Kn5Error(f"Invalid child count {child_count} in node '{name}'")
    for _ in range(child_count):
        node.children.append(_read_node(r, depth + 1))
    return node


def parse_kn5_bytes(data: bytes) -> Kn5File:
    """Parse a .kn5 file from raw bytes."""
    if len(data) < 10:
        raise Kn5Error("File too small to be a valid KN5")

    head_probe = data[:128]
    tail_probe = data[-256:] if len(data) > 128 else b""
    if KN5_ENC_MARKER in head_probe or KN5_ENC_MARKER in tail_probe:
        raise EncryptedKn5Error(
            "Encrypted KN5 detected (__AC_SHADERS_PATCH_KN5ENC_v1__). "
            "ac2gt4 only converts open/unencrypted Assetto Corsa mods."
        )

    if data[:6] != KN5_MAGIC:
        raise Kn5Error(f"Invalid KN5 magic {data[:6]!r} (expected {KN5_MAGIC!r})")

    r = _Reader(io.BytesIO(data[6:]))
    version = r.i32()
    if version not in (5, 6):
        raise Kn5Error(f"Unsupported KN5 version {version} (expected 5 or 6)")
    if version >= 6:
        _unknown = r.i32()

    # Textures
    tex_count = r.i32()
    if tex_count < 0 or tex_count > 100_000:
        raise Kn5Error(f"Invalid texture count: {tex_count}")
    textures: List[Kn5Texture] = []
    for _ in range(tex_count):
        active = r.i32()
        name = r.string()
        length = r.i32()
        if length < 0:
            raise Kn5Error(f"Invalid texture length {length} for '{name}'")
        tex_bytes = r.read_exact(length)
        textures.append(Kn5Texture(name=name, active=active, data=tex_bytes))

    # Materials
    mat_count = r.i32()
    if mat_count < 0 or mat_count > 100_000:
        raise Kn5Error(f"Invalid material count: {mat_count}")
    materials: List[Kn5Material] = []
    for _ in range(mat_count):
        name = r.string()
        shader = r.string()
        blend_mode = r.u8()
        alpha_tested = bool(r.u8())
        depth_mode = r.i32()

        prop_count = r.i32()
        props: List[Kn5MaterialProperty] = []
        for _ in range(prop_count):
            pname = r.string()
            va = r.f32()
            vb = r.floats(2)
            vc = r.floats(3)
            vd = r.floats(4)
            props.append(Kn5MaterialProperty(pname, va, (vb[0], vb[1]), (vc[0], vc[1], vc[2]), (vd[0], vd[1], vd[2], vd[3])))

        res_count = r.i32()
        tex_maps: List[Kn5TextureMapping] = []
        for _ in range(res_count):
            rname = r.string()
            slot = r.i32()
            tname = r.string()
            tex_maps.append(Kn5TextureMapping(rname, slot, tname))

        materials.append(
            Kn5Material(
                name=name,
                shader=shader,
                blend_mode=blend_mode,
                alpha_tested=alpha_tested,
                depth_mode=depth_mode,
                properties=props,
                textures=tex_maps,
            )
        )

    root = _read_node(r, 0)
    return Kn5File(version=version, textures=textures, materials=materials, root=root)


def parse_kn5(path: Path | str) -> Kn5File:
    """Parse a .kn5 file from disk."""
    p = Path(path)
    return parse_kn5_bytes(p.read_bytes())


def write_kn5_bytes(kn5: Kn5File) -> bytes:
    """Serialize a Kn5File back to binary v5/v6 KN5 (used by tests and tooling)."""
    buf = io.BytesIO()
    buf.write(KN5_MAGIC)
    buf.write(struct.pack("<i", kn5.version))
    if kn5.version >= 6:
        buf.write(struct.pack("<i", 0))

    def w_str(s: str) -> None:
        enc = s.encode("utf-8")
        buf.write(struct.pack("<I", len(enc)))
        buf.write(enc)

    buf.write(struct.pack("<i", len(kn5.textures)))
    for tex in kn5.textures:
        buf.write(struct.pack("<i", tex.active))
        w_str(tex.name)
        buf.write(struct.pack("<i", len(tex.data)))
        buf.write(tex.data)

    buf.write(struct.pack("<i", len(kn5.materials)))
    for mat in kn5.materials:
        w_str(mat.name)
        w_str(mat.shader)
        buf.write(struct.pack("<BBi", mat.blend_mode, int(mat.alpha_tested), mat.depth_mode))
        buf.write(struct.pack("<i", len(mat.properties)))
        for prop in mat.properties:
            w_str(prop.name)
            buf.write(struct.pack("<f", prop.value_a))
            buf.write(struct.pack("<2f", *prop.value_b))
            buf.write(struct.pack("<3f", *prop.value_c))
            buf.write(struct.pack("<4f", *prop.value_d))
        buf.write(struct.pack("<i", len(mat.textures)))
        for tm in mat.textures:
            w_str(tm.name)
            buf.write(struct.pack("<i", tm.slot))
            w_str(tm.texture)

    def w_node(node: Kn5Node) -> None:
        buf.write(struct.pack("<i", node.node_class))
        w_str(node.name)
        buf.write(struct.pack("<iB", len(node.children), int(node.active)))
        if node.node_class == 1:
            buf.write(struct.pack("<16f", *node.matrix))
        else:
            buf.write(struct.pack("<BBB", int(node.cast_shadows), int(node.is_visible), int(node.is_transparent)))
            if node.node_class == 3:
                buf.write(struct.pack("<i", 0))
            buf.write(struct.pack("<i", len(node.positions)))
            for i in range(len(node.positions)):
                px, py, pz = node.positions[i]
                nx, ny, nz = node.normals[i] if i < len(node.normals) else (0.0, 1.0, 0.0)
                u, v = node.uvs[i] if i < len(node.uvs) else (0.0, 0.0)
                if node.node_class == 2:
                    buf.write(struct.pack("<11f", px, py, pz, nx, ny, nz, u, v, 1.0, 0.0, 0.0))
                else:
                    buf.write(struct.pack("<19f", px, py, pz, nx, ny, nz, u, v, 1.0, 0.0, 0.0, 1.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0))
            buf.write(struct.pack("<i", len(node.indices)))
            if node.indices:
                buf.write(struct.pack(f"<{len(node.indices)}H", *node.indices))
            buf.write(struct.pack("<iiff", node.material_id, node.layer, node.lod_in, node.lod_out))
            if node.node_class == 2:
                buf.write(struct.pack("<4fB", 0.0, 0.0, 0.0, 1.0, int(node.is_renderable)))
        for ch in node.children:
            w_node(ch)

    w_node(kn5.root)
    return buf.getvalue()
