"""Unit tests for Wave 12 offline Colab baking tools (`bake_ao_colab.py` and `bake_ibl_probes.py`).

Run from repository root:
    python -m unittest -v tools/remaster_colab/test_bake_wave12.py
"""

from __future__ import annotations

import sys
import tempfile
import unittest
from pathlib import Path

import numpy as np

TOOL_DIR = Path(__file__).resolve().parent
if str(TOOL_DIR) not in sys.path:
    sys.path.insert(0, str(TOOL_DIR))

import bake_ao_colab  # noqa: E402
import bake_ibl_probes  # noqa: E402
import glb_to_astc  # noqa: E402
import ktx2_writer  # noqa: E402


def _make_quad(x0: float, x1: float, z0: float, z1: float, y: float, ny: float = 1.0) -> tuple[np.ndarray, np.ndarray, np.ndarray]:
    """Return (positions, normals, indices) for a horizontal quad."""
    pos = np.array(
        [
            [x0, y, z0],
            [x1, y, z0],
            [x1, y, z1],
            [x0, y, z1],
        ],
        dtype=np.float32,
    )
    nrm = np.tile(np.array([[0.0, ny, 0.0]], dtype=np.float32), (4, 1))
    idx = np.array([0, 2, 1, 0, 3, 2], dtype=np.uint16)
    return pos, nrm, idx


def _build_synthetic_track_glb() -> bytes:
    """Build a synthetic track GLB with:
    - Mesh 0 (`TRACK_ROAD`): two quads at y=0:
        * exposed open-sky quad at x in [20, 24]
        * shadowed quad directly under a low bridge at x in [-2, 2]
    - Mesh 1 (`BRIDGE_ROOF`): opaque occluder slab at y=2.5 covering x in [-6, 6], z in [-6, 6]
    - Mesh 2 (`COL_ASPHALT`): collision road vertices under the bridge (x=0) and in open sky (x=22)
    - Mesh 3 (`SKY_DOME`): large overhead dome quad at y=50 (must NOT occlude AO or get COLOR_0)
    - Mesh 4 (`GLASS_CANOPY`): BLEND transparent canopy at y=3.0 over x in [20, 24] (must NOT cast solid AO, alpha preserved)
    """
    bin_buf = bytearray()
    buffer_views: list[dict] = []
    accessors: list[dict] = []

    def add_bv_acc(arr: np.ndarray, ctype: int, atype: str, target: int) -> int:
        pad = (-len(bin_buf)) % 4
        if pad:
            bin_buf.extend(b"\x00" * pad)
        off = len(bin_buf)
        raw = np.ascontiguousarray(arr).tobytes()
        bin_buf.extend(raw)
        bv_idx = len(buffer_views)
        buffer_views.append({"buffer": 0, "byteOffset": off, "byteLength": len(raw), "target": target})
        acc_idx = len(accessors)
        accessors.append(
            {
                "bufferView": bv_idx,
                "componentType": ctype,
                "count": int(arr.shape[0]),
                "type": atype,
            }
        )
        return acc_idx

    def make_mesh(pos: np.ndarray, nrm: np.ndarray, idx: np.ndarray, mat_idx: int) -> dict:
        p_acc = add_bv_acc(pos, 5126, "VEC3", 34962)
        n_acc = add_bv_acc(nrm, 5126, "VEC3", 34962)
        i_acc = add_bv_acc(idx, 5123, "SCALAR", 34963)
        return {
            "primitives": [
                {
                    "attributes": {"POSITION": p_acc, "NORMAL": n_acc},
                    "indices": i_acc,
                    "material": mat_idx,
                }
            ]
        }

    # Mesh 0: TRACK_ROAD (verts 0..3 under bridge, verts 4..7 open sky)
    p_under, n_under, i_under = _make_quad(-2.0, 2.0, -2.0, 2.0, 0.0, 1.0)
    p_open, n_open, i_open = _make_quad(20.0, 24.0, -2.0, 2.0, 0.0, 1.0)
    road_pos = np.concatenate([p_under, p_open], axis=0)
    road_nrm = np.concatenate([n_under, n_open], axis=0)
    road_idx = np.concatenate([i_under, i_open + 4], axis=0)

    # Mesh 1: BRIDGE_ROOF (wide slab at y=2.5 over x in [-8, 8], z in [-8, 8])
    br_pos, br_nrm, br_idx = _make_quad(-8.0, 8.0, -8.0, 8.0, 2.5, -1.0)

    # Mesh 2: COL_ASPHALT (verts 0..3 under bridge, verts 4..7 open sky)
    col_pos = road_pos.copy()
    col_nrm = road_nrm.copy()
    col_idx = road_idx.copy()

    # Mesh 3: SKY_DOME (huge slab at y=50)
    sky_pos, sky_nrm, sky_idx = _make_quad(-100.0, 100.0, -100.0, 100.0, 50.0, -1.0)

    # Mesh 4: GLASS_CANOPY (BLEND material over the open quad at y=3.0)
    gl_pos, gl_nrm, gl_idx = _make_quad(18.0, 26.0, -4.0, 4.0, 3.0, 1.0)

    meshes = [
        make_mesh(road_pos, road_nrm, road_idx, 0),
        make_mesh(br_pos, br_nrm, br_idx, 0),
        make_mesh(col_pos, col_nrm, col_idx, 0),
        make_mesh(sky_pos, sky_nrm, sky_idx, 0),
        make_mesh(gl_pos, gl_nrm, gl_idx, 1),
    ]

    doc = {
        "asset": {"version": "2.0"},
        "scene": 0,
        "scenes": [{"nodes": [0, 1, 2, 3, 4]}],
        "nodes": [
            {"name": "TRACK_ROAD", "mesh": 0},
            {"name": "BRIDGE_ROOF", "mesh": 1},
            {"name": "COL_ASPHALT", "mesh": 2},
            {"name": "SKY_DOME", "mesh": 3},
            {"name": "GLASS_CANOPY", "mesh": 4},
        ],
        "meshes": meshes,
        "materials": [
            {
                "name": "asphalt_opaque",
                "alphaMode": "OPAQUE",
                "pbrMetallicRoughness": {"baseColorFactor": [1.0, 1.0, 1.0, 1.0]},
            },
            {
                "name": "glass_blend",
                "alphaMode": "BLEND",
                "pbrMetallicRoughness": {"baseColorFactor": [0.8, 0.9, 1.0, 0.35]},
            },
        ],
        "bufferViews": buffer_views,
        "accessors": accessors,
        "buffers": [{"byteLength": len(bin_buf)}],
    }
    return glb_to_astc.build_glb(doc, bytes(bin_buf))


class TestBakeAoColab(unittest.TestCase):
    def test_bakes_vec3_color0_and_sky_vis_col_preserving_alpha(self) -> None:
        raw_glb = _build_synthetic_track_glb()
        cfg = bake_ao_colab.BakeConfig(
            num_samples=32,
            max_distance=30.0,
            sky_vis_col=True,
            backend="numpy",
        )
        baked_bytes, stats = bake_ao_colab.bake_glb_bytes(raw_glb, config=cfg)

        self.assertEqual(stats.backend_used, "numpy")
        self.assertGreater(stats.occluder_triangles, 0)
        self.assertEqual(stats.baked_visual_primitives, 3)  # TRACK_ROAD, BRIDGE_ROOF, GLASS_CANOPY
        self.assertEqual(stats.baked_col_primitives, 1)  # COL_ASPHALT

        doc, bin_data = glb_to_astc.parse_glb(baked_bytes)

        # 1. TRACK_ROAD has COLOR_0 as VEC3 FLOAT, with vertices under bridge darker than open sky.
        road_prim = doc["meshes"][0]["primitives"][0]
        self.assertIn("COLOR_0", road_prim["attributes"])
        road_col_acc_idx = road_prim["attributes"]["COLOR_0"]
        road_col_acc = doc["accessors"][road_col_acc_idx]
        self.assertEqual(road_col_acc["type"], "VEC3")
        self.assertEqual(road_col_acc["componentType"], 5126)
        self.assertEqual(road_col_acc["count"], 8)

        road_colors = bake_ao_colab._read_accessor(doc, bin_data, road_col_acc_idx)
        under_ao = float(road_colors[:4, 0].mean())
        open_ao = float(road_colors[4:, 0].mean())
        self.assertLess(under_ao, 0.55, f"Expected occluded bridge AO < 0.55, got {under_ao}")
        self.assertGreater(open_ao, 0.90, f"Expected open-sky AO > 0.90 (SKY_DOME & BLEND ignored), got {open_ao}")
        self.assertLess(under_ao + 0.35, open_ao)

        # 2. COL_ASPHALT has sky visibility baked in COLOR_0 VEC3 (dark under bridge, bright in open sky).
        col_prim = doc["meshes"][2]["primitives"][0]
        self.assertIn("COLOR_0", col_prim["attributes"])
        col_acc_idx = col_prim["attributes"]["COLOR_0"]
        self.assertEqual(doc["accessors"][col_acc_idx]["type"], "VEC3")
        col_vis = bake_ao_colab._read_accessor(doc, bin_data, col_acc_idx)
        self.assertLess(float(col_vis[:4, 0].mean()), 0.55)
        self.assertGreater(float(col_vis[4:, 0].mean()), 0.90)

        # 3. SKY_DOME must NOT receive COLOR_0.
        sky_prim = doc["meshes"][3]["primitives"][0]
        self.assertNotIn("COLOR_0", sky_prim["attributes"])

        # 4. GLASS_CANOPY keeps COLOR_0 VEC3 and preserves material baseColorFactor[3] == 0.35.
        glass_prim = doc["meshes"][4]["primitives"][0]
        self.assertIn("COLOR_0", glass_prim["attributes"])
        self.assertEqual(doc["accessors"][glass_prim["attributes"]["COLOR_0"]]["type"], "VEC3")
        self.assertAlmostEqual(doc["materials"][1]["pbrMetallicRoughness"]["baseColorFactor"][3], 0.35, places=5)

    def test_col_untouched_when_sky_vis_col_disabled(self) -> None:
        raw_glb = _build_synthetic_track_glb()
        cfg = bake_ao_colab.BakeConfig(num_samples=16, sky_vis_col=False, backend="numpy")
        baked_bytes, stats = bake_ao_colab.bake_glb_bytes(raw_glb, config=cfg)

        self.assertEqual(stats.baked_col_primitives, 0)
        doc, _ = glb_to_astc.parse_glb(baked_bytes)
        self.assertNotIn("COLOR_0", doc["meshes"][2]["primitives"][0]["attributes"])

    def test_instanced_meshes_and_vec4_vertex_alpha_preserved(self) -> None:
        bin_buf = bytearray()
        buffer_views: list[dict] = []
        accessors: list[dict] = []

        def add_bv_acc(arr: np.ndarray, ctype: int, atype: str, target: int) -> int:
            pad = (-len(bin_buf)) % 4
            if pad:
                bin_buf.extend(b"\x00" * pad)
            off = len(bin_buf)
            raw = np.ascontiguousarray(arr).tobytes()
            bin_buf.extend(raw)
            bv_idx = len(buffer_views)
            buffer_views.append({"buffer": 0, "byteOffset": off, "byteLength": len(raw), "target": target})
            acc_idx = len(accessors)
            accessors.append(
                {
                    "bufferView": bv_idx,
                    "componentType": ctype,
                    "count": int(arr.shape[0]),
                    "type": atype,
                }
            )
            return acc_idx

        # Shared instanced quad (centered at origin) with existing VEC4 COLOR_0 alpha = 0.42.
        q_pos, q_nrm, q_idx = _make_quad(-1.5, 1.5, -1.5, 1.5, 0.0, 1.0)
        q_col = np.array(
            [
                [1.0, 0.8, 0.6, 0.42],
                [1.0, 0.8, 0.6, 0.42],
                [1.0, 0.8, 0.6, 0.42],
                [1.0, 0.8, 0.6, 0.42],
            ],
            dtype=np.float32,
        )
        # Bridge roof over x in [-8, 8], z in [-8, 8] at y = 2.5.
        br_pos, br_nrm, br_idx = _make_quad(-8.0, 8.0, -8.0, 8.0, 2.5, -1.0)

        meshes = [
            {
                "primitives": [
                    {
                        "attributes": {
                            "POSITION": add_bv_acc(q_pos, 5126, "VEC3", 34962),
                            "NORMAL": add_bv_acc(q_nrm, 5126, "VEC3", 34962),
                            "COLOR_0": add_bv_acc(q_col, 5126, "VEC4", 34962),
                        },
                        "indices": add_bv_acc(q_idx, 5123, "SCALAR", 34963),
                        "material": 0,
                    }
                ]
            },
            {
                "primitives": [
                    {
                        "attributes": {
                            "POSITION": add_bv_acc(br_pos, 5126, "VEC3", 34962),
                            "NORMAL": add_bv_acc(br_nrm, 5126, "VEC3", 34962),
                        },
                        "indices": add_bv_acc(br_idx, 5123, "SCALAR", 34963),
                        "material": 0,
                    }
                ]
            },
        ]

        doc = {
            "asset": {"version": "2.0"},
            "scene": 0,
            "scenes": [{"nodes": [0, 1, 2]}],
            "nodes": [
                {"name": "PROP_UNDER_BRIDGE", "mesh": 0, "translation": [0.0, 0.0, 0.0]},
                {"name": "PROP_OPEN_SKY", "mesh": 0, "translation": [24.0, 0.0, 0.0]},
                {"name": "BRIDGE_ROOF", "mesh": 1},
            ],
            "meshes": meshes,
            "materials": [{"name": "opaque", "alphaMode": "OPAQUE"}],
            "bufferViews": buffer_views,
            "accessors": accessors,
            "buffers": [{"byteLength": len(bin_buf)}],
        }
        raw_glb = glb_to_astc.build_glb(doc, bytes(bin_buf))

        cfg = bake_ao_colab.BakeConfig(num_samples=32, max_distance=30.0, backend="numpy")
        baked_bytes, stats = bake_ao_colab.bake_glb_bytes(raw_glb, config=cfg)

        self.assertEqual(stats.baked_visual_primitives, 3)
        out_doc, out_bin = glb_to_astc.parse_glb(baked_bytes)

        m_under = out_doc["nodes"][0]["mesh"]
        m_open = out_doc["nodes"][1]["mesh"]
        self.assertNotEqual(m_under, m_open, "Instanced nodes must have separate mesh entries after bake")

        acc_under = out_doc["meshes"][m_under]["primitives"][0]["attributes"]["COLOR_0"]
        acc_open = out_doc["meshes"][m_open]["primitives"][0]["attributes"]["COLOR_0"]
        self.assertEqual(out_doc["accessors"][acc_under]["type"], "VEC4")
        self.assertEqual(out_doc["accessors"][acc_open]["type"], "VEC4")

        col_under = bake_ao_colab._read_accessor(out_doc, out_bin, acc_under)
        col_open = bake_ao_colab._read_accessor(out_doc, out_bin, acc_open)

        # Vertex alpha must be preserved verbatim (0.42) on both instances.
        np.testing.assert_allclose(col_under[:, 3], 0.42, atol=1e-5)
        np.testing.assert_allclose(col_open[:, 3], 0.42, atol=1e-5)

        # Open-sky instance must stay bright (not double-multiplied by under-bridge AO!).
        self.assertLess(float(col_under[:, 0].mean()), 0.55)
        self.assertGreater(float(col_open[:, 0].mean()), 0.90)
        # Existing RGB tint (R=1.0, G=0.8, B=0.6) ratios must be preserved.
        np.testing.assert_allclose(col_open[:, 1] / col_open[:, 0], 0.8, atol=1e-4)
        np.testing.assert_allclose(col_open[:, 2] / col_open[:, 0], 0.6, atol=1e-4)


class TestBakeIblProbes(unittest.TestCase):
    def test_ktx2_cubemap_128x128_6faces_7mips_contract(self) -> None:
        payload = bake_ibl_probes.generate_probe_ktx2(
            "noon",
            size=128,
            mip_count=7,
            samples=8,
            srgb=False,
            backend="numpy",
            allow_fallback=True,
        )
        info = bake_ibl_probes.parse_ktx2_cubemap_header(payload)

        self.assertEqual(info["vkFormat"], ktx2_writer.VK_FORMAT_ASTC_4x4_UNORM_BLOCK)
        self.assertEqual(info["typeSize"], 1)
        self.assertEqual(info["pixelWidth"], 128)
        self.assertEqual(info["pixelHeight"], 128)
        self.assertEqual(info["pixelDepth"], 0)
        self.assertEqual(info["layerCount"], 0)
        self.assertEqual(info["faceCount"], 6)
        self.assertEqual(info["levelCount"], 7)
        self.assertEqual(info["supercompressionScheme"], 0)
        self.assertEqual(len(info["levels"]), 7)

        expected_dims = [(128, 128), (64, 64), (32, 32), (16, 16), (8, 8), (4, 4), (2, 2)]
        for i, (ew, eh) in enumerate(expected_dims):
            lv = info["levels"][i]
            self.assertEqual((lv["width"], lv["height"]), (ew, eh))
            expected_face = ktx2_writer.expected_astc_level_bytes(ew, eh, 4, 4)
            self.assertEqual(lv["faceByteLength"], expected_face)
            self.assertEqual(lv["byteLength"], expected_face * 6)
            self.assertEqual(lv["uncompressedByteLength"], expected_face * 6)
            self.assertEqual(lv["byteOffset"] % 16, 0)

        # KTX2 spec: mip levels are stored smallest-to-largest on disk.
        offsets = [lv["byteOffset"] for lv in info["levels"]]
        self.assertEqual(offsets, sorted(offsets, reverse=True))

    def test_srgb_format_and_all_three_presets(self) -> None:
        with tempfile.TemporaryDirectory(prefix="gt4_wave12_probes_") as tmpdir:
            written = bake_ibl_probes.generate_all_probes(
                tmpdir,
                size=32,
                mip_count=5,
                samples=4,
                srgb=True,
                backend="numpy",
                allow_fallback=True,
            )
            self.assertEqual(set(written.keys()), {"noon", "golden_hour", "overcast"})
            for name, path in written.items():
                self.assertTrue(path.is_file(), f"Missing output file for {name}")
                info = bake_ibl_probes.parse_ktx2_cubemap_header(path.read_bytes())
                self.assertEqual(info["vkFormat"], ktx2_writer.VK_FORMAT_ASTC_4x4_SRGB_BLOCK)
                self.assertEqual(info["faceCount"], 6)
                self.assertEqual(info["levelCount"], 5)

        # Verify presets have distinct physical color signatures at horizon (+X face).
        horiz_dir = np.array([[1.0, 0.05, 0.0]], dtype=np.float32)
        rad_noon = bake_ibl_probes.eval_procedural_sky_numpy(horiz_dir, bake_ibl_probes.PROBE_PRESETS["noon"])[0]
        rad_gold = bake_ibl_probes.eval_procedural_sky_numpy(horiz_dir, bake_ibl_probes.PROBE_PRESETS["golden_hour"])[0]
        rad_over = bake_ibl_probes.eval_procedural_sky_numpy(horiz_dir, bake_ibl_probes.PROBE_PRESETS["overcast"])[0]

        # Golden hour horizon must be strongly warmer (R > B) than noon (B >= R).
        self.assertGreater(rad_gold[0], rad_gold[2] * 1.5)
        self.assertGreater(rad_noon[2], rad_noon[0])
        # Overcast horizon is neutral cool-gray (R, G, B close together).
        self.assertLess(float(np.max(rad_over) - np.min(rad_over)), 0.15)


if __name__ == "__main__":
    unittest.main()
