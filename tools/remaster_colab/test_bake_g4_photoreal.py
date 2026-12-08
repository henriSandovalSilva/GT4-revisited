"""Unit tests for the unified Colab G4 photorealism pipeline (`bake_g4_photoreal.py`).

Run from repository root:
    python -m pytest tools/remaster_colab/test_bake_g4_photoreal.py -v
"""

from __future__ import annotations

import inspect
import io
import json
import sys
import tempfile
import unittest
from pathlib import Path
from unittest import mock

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


def _make_png_bytes(arr_rgba: np.ndarray) -> bytes:
    img = Image.fromarray(arr_rgba.astype(np.uint8), mode="RGBA")
    buf = io.BytesIO()
    img.save(buf, format="PNG")
    return buf.getvalue()


def _make_quad(
    x0: float, x1: float, z0: float, z1: float, y: float, ny: float = 1.0
) -> tuple[np.ndarray, np.ndarray, np.ndarray, np.ndarray]:
    pos = np.array(
        [[x0, y, z0], [x1, y, z0], [x1, y, z1], [x0, y, z1]],
        dtype=np.float32,
    )
    nrm = np.tile(np.array([[0.0, ny, 0.0]], dtype=np.float32), (4, 1))
    uv = np.array([[0.0, 0.0], [1.0, 0.0], [1.0, 1.0], [0.0, 1.0]], dtype=np.float32)
    idx = np.array([0, 2, 1, 0, 3, 2], dtype=np.uint16)
    return pos, nrm, uv, idx


def _make_vertical_wall_x(
    x: float, y0: float, y1: float, z0: float, z1: float, nx: float = -1.0
) -> tuple[np.ndarray, np.ndarray, np.ndarray, np.ndarray]:
    pos = np.array(
        [[x, y0, z0], [x, y0, z1], [x, y1, z1], [x, y1, z0]],
        dtype=np.float32,
    )
    nrm = np.tile(np.array([[nx, 0.0, 0.0]], dtype=np.float32), (4, 1))
    uv = np.array([[0.0, 0.0], [1.0, 0.0], [1.0, 1.0], [0.0, 1.0]], dtype=np.float32)
    idx = np.array([0, 1, 2, 0, 2, 3], dtype=np.uint16)
    return pos, nrm, uv, idx


def _build_rich_track_glb() -> bytes:
    """Build a synthetic track GLB with:
    - TRACK_ROAD (asphalt_tarmac OPAQUE with high-frequency checkerboard noise -> Toksvig SAFE)
    - BRIDGE_ROOF (concrete overhang at y=2.2 over x in [-6, 6] + tight contact shadow)
    - GRANDSTAND_WALL (bright red wall at x=+6 so real IBL probe +X face sees red geometry)
    - SPONSOR_BOARD (sponsor_rolex_board OPAQUE -> Toksvig MUST SKIP)
    - TREE_ROW (tree_foliage_mask MASK with transparent pixels -> Toksvig MUST SKIP)
    - GLASS_CANOPY (glass_blend BLEND alpha=0.35 -> non-occluder, alpha preserved, Toksvig MUST SKIP)
    - COL_ASPHALT (road collision mesh under bridge and in open sky)
    - START_GRID (marker node at (0, 0, 0) for automatic probe origin)
    - SKY_DOME (overhead slab at y=50 -> must not occlude or receive COLOR_0)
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
            {"bufferView": bv_idx, "componentType": ctype, "count": int(arr.shape[0]), "type": atype}
        )
        return acc_idx

    def add_image(name: str, png_bytes: bytes) -> int:
        pad = (-len(bin_buf)) % 4
        if pad:
            bin_buf.extend(b"\x00" * pad)
        off = len(bin_buf)
        bin_buf.extend(png_bytes)
        bv_idx = len(buffer_views)
        buffer_views.append({"buffer": 0, "byteOffset": off, "byteLength": len(png_bytes)})
        return bv_idx

    def make_mesh(
        pos: np.ndarray, nrm: np.ndarray, uv: np.ndarray, idx: np.ndarray, mat_idx: int
    ) -> dict:
        return {
            "primitives": [
                {
                    "attributes": {
                        "POSITION": add_bv_acc(pos, 5126, "VEC3", 34962),
                        "NORMAL": add_bv_acc(nrm, 5126, "VEC3", 34962),
                        "TEXCOORD_0": add_bv_acc(uv, 5126, "VEC2", 34962),
                    },
                    "indices": add_bv_acc(idx, 5123, "SCALAR", 34963),
                    "material": mat_idx,
                }
            ]
        }

    # Image 0: high-frequency noisy asphalt (safe tileable opaque)
    yy, xx = np.indices((32, 32))
    checker = ((xx + yy) % 2).astype(np.uint8)
    asphalt = np.zeros((32, 32, 4), dtype=np.uint8)
    asphalt[:, :, 0] = 40 + checker * 140
    asphalt[:, :, 1] = 40 + checker * 140
    asphalt[:, :, 2] = 44 + checker * 140
    asphalt[:, :, 3] = 255
    asphalt_png = _make_png_bytes(asphalt)

    # Image 1: sponsor signage (unsafe token -> must remain untouched by Toksvig)
    sponsor = np.full((16, 16, 4), [220, 190, 30, 255], dtype=np.uint8)
    sponsor_png = _make_png_bytes(sponsor)

    # Image 2: tree foliage MASK with alpha cutout (unsafe -> must remain untouched)
    tree = np.full((16, 16, 4), [30, 120, 40, 255], dtype=np.uint8)
    tree[:8, :8, 3] = 0
    tree_png = _make_png_bytes(tree)

    # Image 3: red grandstand concrete (opaque)
    red_wall = np.full((16, 16, 4), [235, 30, 25, 255], dtype=np.uint8)
    red_wall_png = _make_png_bytes(red_wall)

    images = [
        {"name": "asphalt_tarmac", "bufferView": add_image("asphalt_tarmac", asphalt_png), "mimeType": "image/png"},
        {"name": "sponsor_rolex_board", "bufferView": add_image("sponsor_rolex_board", sponsor_png), "mimeType": "image/png"},
        {"name": "tree_foliage_mask", "bufferView": add_image("tree_foliage_mask", tree_png), "mimeType": "image/png"},
        {"name": "grandstand_paint", "bufferView": add_image("grandstand_paint", red_wall_png), "mimeType": "image/png"},
    ]
    textures = [{"source": 0}, {"source": 1}, {"source": 2}, {"source": 3}]
    materials = [
        {
            "name": "mat_asphalt_tarmac",
            "alphaMode": "OPAQUE",
            "pbrMetallicRoughness": {
                "baseColorFactor": [1.0, 1.0, 1.0, 1.0],
                "baseColorTexture": {"index": 0},
                "roughnessFactor": 0.65,
            },
        },
        {
            "name": "mat_sponsor_rolex",
            "alphaMode": "OPAQUE",
            "pbrMetallicRoughness": {
                "baseColorFactor": [1.0, 1.0, 1.0, 1.0],
                "baseColorTexture": {"index": 1},
                "roughnessFactor": 0.5,
            },
        },
        {
            "name": "mat_tree_mask",
            "alphaMode": "MASK",
            "alphaCutoff": 0.5,
            "pbrMetallicRoughness": {
                "baseColorFactor": [1.0, 1.0, 1.0, 1.0],
                "baseColorTexture": {"index": 2},
            },
        },
        {
            "name": "mat_glass_blend",
            "alphaMode": "BLEND",
            "pbrMetallicRoughness": {"baseColorFactor": [0.8, 0.9, 1.0, 0.35]},
        },
        {
            "name": "mat_red_grandstand",
            "alphaMode": "OPAQUE",
            "pbrMetallicRoughness": {
                "baseColorFactor": [1.0, 0.1, 0.1, 1.0],
                "baseColorTexture": {"index": 3},
            },
        },
    ]

    # TRACK_ROAD: verts 0..3 under bridge (x in [-2, 2]), verts 4..7 open sky (x in [20, 24])
    p_u, n_u, u_u, i_u = _make_quad(-2.0, 2.0, -2.0, 2.0, 0.0, 1.0)
    p_o, n_o, u_o, i_o = _make_quad(20.0, 24.0, -2.0, 2.0, 0.0, 1.0)
    road_mesh = make_mesh(
        np.concatenate([p_u, p_o], axis=0),
        np.concatenate([n_u, n_o], axis=0),
        np.concatenate([u_u, u_o], axis=0),
        np.concatenate([i_u, i_o + 4], axis=0),
        0,
    )
    bridge_mesh = make_mesh(*_make_quad(-5.0, 5.0, -5.0, 5.0, 1.2, -1.0), 0)
    wall_mesh = make_mesh(*_make_vertical_wall_x(6.0, 0.0, 8.0, -8.0, 8.0, -1.0), 4)
    sponsor_mesh = make_mesh(*_make_vertical_wall_x(-10.0, 0.0, 2.0, -2.0, 2.0, 1.0), 1)
    tree_mesh = make_mesh(*_make_vertical_wall_x(-12.0, 0.0, 4.0, -2.0, 2.0, 1.0), 2)
    glass_mesh = make_mesh(*_make_quad(18.0, 26.0, -4.0, 4.0, 3.0, 1.0), 3)
    col_mesh = make_mesh(
        np.concatenate([p_u, p_o], axis=0),
        np.concatenate([n_u, n_o], axis=0),
        np.concatenate([u_u, u_o], axis=0),
        np.concatenate([i_u, i_o + 4], axis=0),
        0,
    )
    start_mesh = make_mesh(*_make_quad(-0.5, 0.5, -0.5, 0.5, 0.0, 1.0), 0)
    sky_mesh = make_mesh(*_make_quad(-100.0, 100.0, -100.0, 100.0, 50.0, -1.0), 0)

    doc = {
        "asset": {"version": "2.0"},
        "scene": 0,
        "scenes": [{"nodes": list(range(9))}],
        "nodes": [
            {"name": "TRACK_ROAD", "mesh": 0},
            {"name": "BRIDGE_ROOF", "mesh": 1},
            {"name": "GRANDSTAND_WALL", "mesh": 2},
            {"name": "SPONSOR_BOARD", "mesh": 3},
            {"name": "TREE_ROW", "mesh": 4},
            {"name": "GLASS_CANOPY", "mesh": 5},
            {"name": "COL_ASPHALT", "mesh": 6},
            {"name": "START_GRID", "mesh": 7},
            {"name": "SKY_DOME", "mesh": 8},
        ],
        "meshes": [
            road_mesh,
            bridge_mesh,
            wall_mesh,
            sponsor_mesh,
            tree_mesh,
            glass_mesh,
            col_mesh,
            start_mesh,
            sky_mesh,
        ],
        "materials": materials,
        "textures": textures,
        "images": images,
        "bufferViews": buffer_views,
        "accessors": accessors,
        "buffers": [{"byteLength": len(bin_buf)}],
    }
    return glb_to_astc.build_glb(doc, bytes(bin_buf))


class TestG4PhotorealPipeline(unittest.TestCase):
    def test_stage1_dual_radius_ao_and_contact_shadows(self) -> None:
        raw = _build_rich_track_glb()
        cfg = bake_g4_photoreal.DualRadiusAoConfig(
            num_samples=24,
            max_distance=25.0,
            contact_distance=2.0,
            contact_weight=0.4,
            sky_vis_col=True,
            backend="numpy",
        )
        out_bytes, stats = bake_g4_photoreal.bake_dual_radius_ao_bytes(raw, config=cfg)
        self.assertEqual(stats["backend_used"], "numpy")
        self.assertGreater(stats["occluder_triangles"], 0)
        self.assertEqual(stats["baked_col_primitives"], 1)

        doc, bin_data = glb_to_astc.parse_glb(out_bytes)
        road_acc = doc["meshes"][0]["primitives"][0]["attributes"]["COLOR_0"]
        self.assertEqual(doc["accessors"][road_acc]["type"], "VEC3")
        colors = bake_ao_colab._read_accessor(doc, bin_data, road_acc)
        under_ao = float(colors[:4, 1].mean())
        open_ao = float(colors[4:, 1].mean())
        self.assertLess(under_ao, 0.55)
        self.assertGreater(open_ao, 0.88)
        self.assertLess(under_ao + 0.35, open_ao)

        # SKY_DOME untouched; GLASS_CANOPY preserves material alpha = 0.35.
        self.assertNotIn("COLOR_0", doc["meshes"][8]["primitives"][0]["attributes"])
        self.assertAlmostEqual(doc["materials"][3]["pbrMetallicRoughness"]["baseColorFactor"][3], 0.35, places=5)

    def test_stage2_real_track_ibl_probe_captures_geometry_and_passes_ktx2_contract(self) -> None:
        raw = _build_rich_track_glb()
        cfg = bake_g4_photoreal.TrackIblConfig(
            size=16,
            mip_count=5,
            ggx_samples=8,
            sky_preset="noon",
            probe_origin=(0.0, 2.0, 0.0),
            backend="numpy",
            ggx_backend="numpy",
            allow_fallback=True,
        )
        ktx2_bytes, info = bake_g4_photoreal.bake_track_ibl_probe_bytes(raw, config=cfg)
        header = bake_ibl_probes.parse_ktx2_cubemap_header(ktx2_bytes)
        self.assertEqual(header["faceCount"], 6)
        self.assertEqual(header["pixelWidth"], 16)
        self.assertEqual(header["levelCount"], 5)
        self.assertEqual(info["sky_preset"], "noon")
        self.assertGreater(info["bytes"], 256)

    def test_stage3_toksvig_filters_only_safe_tileables_and_never_touches_sponsors_or_mask(self) -> None:
        raw = _build_rich_track_glb()
        doc_before, bin_before = glb_to_astc.parse_glb(raw)
        sponsor_before = glb_to_astc._extract_image_bytes(doc_before["images"][1], doc_before["bufferViews"], bin_before)
        tree_before = glb_to_astc._extract_image_bytes(doc_before["images"][2], doc_before["bufferViews"], bin_before)
        asphalt_before = glb_to_astc._extract_image_bytes(doc_before["images"][0], doc_before["bufferViews"], bin_before)

        out_bytes, stats = bake_g4_photoreal.apply_toksvig_safe_tileables_bytes(raw)
        self.assertEqual(stats["filtered_images"], 1)  # Only asphalt_tarmac
        self.assertEqual(stats["skipped_images"], 3)   # sponsor, tree_mask, grandstand_paint
        self.assertEqual(stats["updated_materials"], 1)

        doc_after, bin_after = glb_to_astc.parse_glb(out_bytes)
        sponsor_after = glb_to_astc._extract_image_bytes(doc_after["images"][1], doc_after["bufferViews"], bin_after)
        tree_after = glb_to_astc._extract_image_bytes(doc_after["images"][2], doc_after["bufferViews"], bin_after)
        asphalt_after = glb_to_astc._extract_image_bytes(doc_after["images"][0], doc_after["bufferViews"], bin_after)

        self.assertEqual(sponsor_before, sponsor_after)
        self.assertEqual(tree_before, tree_after)
        self.assertNotEqual(asphalt_before, asphalt_after)
        self.assertGreater(doc_after["materials"][0]["pbrMetallicRoughness"]["roughnessFactor"], 0.65)

    def test_cli_dry_run_and_end_to_end_bake_tracks_and_cars(self) -> None:
        raw = _build_rich_track_glb()
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            spa = root / "spa.glb"
            interlagos = root / "interlagos.glb"
            car = root / "renault_f1_r26.glb"
            spa.write_bytes(raw)
            interlagos.write_bytes(raw)
            car.write_bytes(raw)

            out_dir = root / "out_g4"
            dry_manifest = root / "dry_manifest.json"
            rc = bake_g4_photoreal.main(
                [
                    "--tracks", str(interlagos), str(spa),
                    "--cars", str(car),
                    "--output-dir", str(out_dir),
                    "--dry-run",
                    "--manifest", str(dry_manifest),
                ]
            )
            self.assertEqual(rc, 0)
            self.assertFalse(out_dir.exists())
            dry_data = json.loads(dry_manifest.read_text(encoding="utf-8"))
            self.assertEqual(dry_data["total_assets"], 3)
            self.assertGreater(dry_data["estimated_total_g4_seconds"], 0.0)
            sky_by_slug = {a["slug"]: a["sky_preset"] for a in dry_data["assets"]}
            self.assertEqual(sky_by_slug["spa"], "overcast")
            self.assertEqual(sky_by_slug["interlagos"], "noon")

            # Full end-to-end bake with CPU NumPy + void-extent ASTC fallback.
            rc2 = bake_g4_photoreal.main(
                [
                    "--tracks", str(interlagos), str(spa),
                    "--cars", str(car),
                    "--output-dir", str(out_dir),
                    "--ao-samples", "12",
                    "--probe-size", "16",
                    "--probe-mips", "5",
                    "--probe-ggx-samples", "8",
                    "--backend", "numpy",
                    "--keep-png-fallback",
                    "--allow-fallback",
                ]
            )
            self.assertEqual(rc2, 0)
            self.assertTrue((out_dir / "tracks" / "interlagos_g4.glb").exists())
            self.assertTrue((out_dir / "tracks" / "spa_g4.glb").exists())
            self.assertTrue((out_dir / "cars" / "renault_f1_r26_g4.glb").exists())
            self.assertTrue((out_dir / "probes" / "probe_interlagos.ktx2").exists())
            self.assertTrue((out_dir / "probes" / "probe_spa.ktx2").exists())
            self.assertFalse((out_dir / "probes" / "probe_renault_f1_r26.ktx2").exists())

            # Validate baked GLB + KTX2 ASTC integrity.
            baked_doc, _ = glb_to_astc.parse_glb((out_dir / "tracks" / "spa_g4.glb").read_bytes())
            self.assertIn("KHR_texture_basisu", baked_doc.get("extensionsUsed", []))
            self.assertIn("COLOR_0", baked_doc["meshes"][0]["primitives"][0]["attributes"])

            probe_hdr = bake_ibl_probes.parse_ktx2_cubemap_header(
                (out_dir / "probes" / "probe_spa.ktx2").read_bytes()
            )
            self.assertEqual(probe_hdr["faceCount"], 6)
            self.assertEqual(probe_hdr["levelCount"], 5)

            manifest = json.loads((out_dir / "g4_bake_manifest.json").read_text(encoding="utf-8"))
            self.assertEqual(manifest["total_assets"], 3)

    def test_full_catalog_batch_checkpoint_resume_gt4_classic_and_filter(self) -> None:
        raw = _build_rich_track_glb()
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            catalog = root / "catalog"
            (catalog / "tracks").mkdir(parents=True)
            (catalog / "cars").mkdir(parents=True)
            (catalog / "tracks" / "spa.glb").write_bytes(raw)
            (catalog / "tracks" / "interlagos.glb").write_bytes(raw)
            (catalog / "cars" / "audi_r8.glb").write_bytes(raw)

            # Classic GT4 extracted textures: opaque track asphalt, animated light (must skip), car body
            gt4_tex = root / "gt4_textures"
            (gt4_tex / "crs" / "tsukuba").mkdir(parents=True)
            (gt4_tex / "car" / "hq").mkdir(parents=True)
            opaque_png = _make_png_bytes(np.full((16, 16, 4), [80, 82, 85, 255], dtype=np.uint8))
            (gt4_tex / "crs" / "tsukuba" / "asphalt-0123456789abcdef.png").write_bytes(opaque_png)
            (gt4_tex / "crs" / "tsukuba" / "lights-anim-0123456789abcdef.png").write_bytes(opaque_png)
            (gt4_tex / "car" / "hq" / "body-fedcba9876543210.png").write_bytes(opaque_png)

            out_dir = root / "out_catalog"
            base_args = [
                "--catalog-dir", str(catalog),
                "--gt4-textures-dir", str(gt4_tex),
                "--output-dir", str(out_dir),
                "--ao-samples", "8",
                "--probe-size", "16",
                "--probe-mips", "5",
                "--probe-ggx-samples", "4",
                "--backend", "numpy",
                "--allow-fallback",
                "--workers", "2",
            ]

            # Pass 1: full catalog bake
            self.assertEqual(bake_g4_photoreal.main(base_args), 0)
            m1 = json.loads((out_dir / "g4_bake_manifest.json").read_text(encoding="utf-8"))
            self.assertEqual(m1["total_assets"], 3)
            self.assertEqual(m1["resumed_skipped"], 0)
            self.assertEqual(m1["gt4_classic_textures"]["encoded"], 2)
            self.assertEqual(m1["gt4_classic_textures"]["skipped_animated"], 1)
            self.assertEqual(m1["gt4_classic_textures"]["toksvig_filtered"], 1)
            self.assertTrue((out_dir / "g4_checkpoint.json").exists())
            self.assertTrue((out_dir / "gt4_classic_ktx2" / "crs" / "tsukuba" / "asphalt-0123456789abcdef.ktx2").exists())
            self.assertFalse((out_dir / "gt4_classic_ktx2" / "crs" / "tsukuba" / "lights-anim-0123456789abcdef.ktx2").exists())

            # Pass 2: resume must skip all already-completed assets cleanly
            self.assertEqual(bake_g4_photoreal.main(base_args), 0)
            m2 = json.loads((out_dir / "g4_bake_manifest.json").read_text(encoding="utf-8"))
            self.assertEqual(m2["total_assets"], 0)
            self.assertEqual(m2["resumed_skipped"], 3)
            self.assertEqual(m2["gt4_classic_textures"]["encoded"], 0)
            self.assertEqual(m2["gt4_classic_textures"]["resumed_skipped"], 2)

            # Optional smoke-test --filter dry-run
            smoke_manifest = root / "smoke.json"
            self.assertEqual(
                bake_g4_photoreal.main(
                    [
                        "--catalog-dir", str(catalog),
                        "--filter", "spa",
                        "--dry-run",
                        "--manifest", str(smoke_manifest),
                    ]
                ),
                0,
            )
            smoke = json.loads(smoke_manifest.read_text(encoding="utf-8"))
            self.assertEqual(smoke["total_assets"], 1)
            self.assertEqual(smoke["assets"][0]["slug"], "spa")

    def test_dry_run_on_real_repo_example_glb_if_present(self) -> None:
        example = (
            TOOL_DIR.parent.parent
            / "engine"
            / "gt3r"
            / "examples"
            / "mods"
            / "example_coupe"
            / "models"
            / "concept_coupe.glb"
        )
        if not example.exists():
            self.skipTest("concept_coupe.glb not present")
        insp = bake_g4_photoreal.inspect_glb_asset(example)
        self.assertEqual(insp.asset_type, "car")
        self.assertEqual(insp.astc_block, "4x4")
        self.assertGreater(insp.visual_vertices, 0)
        self.assertGreater(insp.estimated_g4_seconds, 0.0)

    def test_lods_isolated_in_bvh_no_self_occlusion(self) -> None:
        """Overlapping car LOD0/LOD1/LOD2 meshes must bake against isolated BVHs (no black self-occlusion)."""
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
                {"bufferView": bv_idx, "componentType": ctype, "count": int(arr.shape[0]), "type": atype}
            )
            return acc_idx

        def make_mesh(y: float) -> dict:
            pos, nrm, _uv, idx = _make_quad(-2.0, 2.0, -2.0, 2.0, y, 1.0)
            return {
                "primitives": [
                    {
                        "attributes": {
                            "POSITION": add_bv_acc(pos, 5126, "VEC3", 34962),
                            "NORMAL": add_bv_acc(nrm, 5126, "VEC3", 34962),
                        },
                        "indices": add_bv_acc(idx, 5123, "SCALAR", 34963),
                        "material": 0,
                    }
                ]
            }

        # LOD0 body at y=0.0, LOD1 child under parent `lod_1` at y=0.02, LOD2 at y=0.04 (2cm apart!).
        doc = {
            "asset": {"version": "2.0"},
            "scene": 0,
            "scenes": [{"nodes": [0, 1, 3]}],
            "nodes": [
                {"name": "body", "mesh": 0},
                {"name": "lod_1", "children": [2]},
                {"name": "chassis_submesh", "mesh": 1},
                {"name": "body_lod2", "mesh": 2},
            ],
            "meshes": [make_mesh(0.0), make_mesh(0.02), make_mesh(0.04)],
            "materials": [{"name": "car_paint", "alphaMode": "OPAQUE"}],
            "bufferViews": buffer_views,
            "accessors": accessors,
            "buffers": [{"byteLength": len(bin_buf)}],
        }
        raw = glb_to_astc.build_glb(doc, bytes(bin_buf))

        # Test both bake_g4_photoreal and bake_ao_colab
        cfg_g4 = bake_g4_photoreal.default_ao_config("car", samples=24, backend="numpy")
        out_g4, _ = bake_g4_photoreal.bake_dual_radius_ao_bytes(raw, config=cfg_g4)
        d4, b4 = glb_to_astc.parse_glb(out_g4)
        for m_idx in (0, 1, 2):
            acc = d4["meshes"][m_idx]["primitives"][0]["attributes"]["COLOR_0"]
            col = bake_ao_colab._read_accessor(d4, b4, acc)
            self.assertGreater(
                float(col[:, 1].mean()),
                0.92,
                f"LOD mesh {m_idx} was self-occluded by another LOD! mean={col[:, 1].mean()}",
            )

        cfg_ao = bake_ao_colab.BakeConfig(num_samples=24, max_distance=4.0, ray_bias=0.008, backend="numpy")
        out_ao, _ = bake_ao_colab.bake_glb_bytes(raw, config=cfg_ao)
        da, ba = glb_to_astc.parse_glb(out_ao)
        for m_idx in (0, 1, 2):
            acc = da["meshes"][m_idx]["primitives"][0]["attributes"]["COLOR_0"]
            col = bake_ao_colab._read_accessor(da, ba, acc)
            self.assertGreater(float(col[:, 1].mean()), 0.92)

    def test_mask_and_coplanar_decal_excluded_from_occluder_bvh(self) -> None:
        """MASK materials (fences/trees/grilles) and coplanar decals must NOT cast shadows in the BVH."""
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
                {"bufferView": bv_idx, "componentType": ctype, "count": int(arr.shape[0]), "type": atype}
            )
            return acc_idx

        def make_mesh(y: float, mat_idx: int) -> dict:
            pos, nrm, _uv, idx = _make_quad(-4.0, 4.0, -4.0, 4.0, y, 1.0)
            return {
                "primitives": [
                    {
                        "attributes": {
                            "POSITION": add_bv_acc(pos, 5126, "VEC3", 34962),
                            "NORMAL": add_bv_acc(nrm, 5126, "VEC3", 34962),
                        },
                        "indices": add_bv_acc(idx, 5123, "SCALAR", 34963),
                        "material": mat_idx,
                    }
                ]
            }

        doc = {
            "asset": {"version": "2.0"},
            "scene": 0,
            "scenes": [{"nodes": [0, 1, 2]}],
            "nodes": [
                {"name": "TRACK_ROAD", "mesh": 0},
                {"name": "FENCE_CANOPY", "mesh": 1},
                {"name": "skid_decal_overlay", "mesh": 2},
            ],
            "meshes": [make_mesh(0.0, 0), make_mesh(1.0, 1), make_mesh(0.01, 2)],
            "materials": [
                {"name": "asphalt_opaque", "alphaMode": "OPAQUE"},
                {"name": "fence_wire_mask", "alphaMode": "MASK", "alphaCutoff": 0.5},
                {"name": "road_decal_skid", "alphaMode": "OPAQUE"},
            ],
            "bufferViews": buffer_views,
            "accessors": accessors,
            "buffers": [{"byteLength": len(bin_buf)}],
        }
        raw = glb_to_astc.build_glb(doc, bytes(bin_buf))

        cfg = bake_g4_photoreal.DualRadiusAoConfig(num_samples=24, backend="numpy", sky_vis_col=False)
        out_bytes, stats = bake_g4_photoreal.bake_dual_radius_ao_bytes(raw, config=cfg)
        # Only TRACK_ROAD (2 triangles) should be in the occluder BVH; MASK + decal excluded.
        self.assertEqual(stats["occluder_triangles"], 2)

        d, b = glb_to_astc.parse_glb(out_bytes)
        road_col = bake_ao_colab._read_accessor(d, b, d["meshes"][0]["primitives"][0]["attributes"]["COLOR_0"])
        self.assertGreater(float(road_col[:, 1].mean()), 0.92)

    def test_srgb_curve_and_cockpit_interior_floor(self) -> None:
        """Exterior floor >= 0.45 and cockpit/interior/steering_wheel floor >= 0.60 in sRGB (no crushed blacks)."""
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
                {"bufferView": bv_idx, "componentType": ctype, "count": int(arr.shape[0]), "type": atype}
            )
            return acc_idx

        def make_mesh(pos: np.ndarray, nrm: np.ndarray, idx: np.ndarray, mat_idx: int) -> dict:
            return {
                "primitives": [
                    {
                        "attributes": {
                            "POSITION": add_bv_acc(pos, 5126, "VEC3", 34962),
                            "NORMAL": add_bv_acc(nrm, 5126, "VEC3", 34962),
                        },
                        "indices": add_bv_acc(idx, 5123, "SCALAR", 34963),
                        "material": mat_idx,
                    }
                ]
            }

        # Huge roof right above y=0 (at y=0.2) to create near-total occlusion on both exterior and cockpit quads.
        p_ext, n_ext, _, i_ext = _make_quad(-1.0, 1.0, -1.0, 1.0, 0.0, 1.0)
        p_int, n_int, _, i_int = _make_quad(-1.0, 1.0, -1.0, 1.0, 0.0, 1.0)
        p_roof, n_roof, _, i_roof = _make_quad(-50.0, 50.0, -50.0, 50.0, 0.2, -1.0)

        doc = {
            "asset": {"version": "2.0"},
            "scene": 0,
            "scenes": [{"nodes": [0, 1, 2]}],
            "nodes": [
                {"name": "body_exterior", "mesh": 0},
                {"name": "cockpit_steering_wheel", "mesh": 1},
                {"name": "closed_roof", "mesh": 2},
            ],
            "meshes": [
                make_mesh(p_ext, n_ext, i_ext, 0),
                make_mesh(p_int, n_int, i_int, 1),
                make_mesh(p_roof, n_roof, i_roof, 0),
            ],
            "materials": [
                {"name": "paint", "alphaMode": "OPAQUE"},
                {"name": "interior_alcantara", "alphaMode": "OPAQUE"},
            ],
            "bufferViews": buffer_views,
            "accessors": accessors,
            "buffers": [{"byteLength": len(bin_buf)}],
        }
        raw = glb_to_astc.build_glb(doc, bytes(bin_buf))

        cfg = bake_g4_photoreal.default_ao_config("car", samples=32, backend="numpy")
        out_bytes, _ = bake_g4_photoreal.bake_dual_radius_ao_bytes(raw, config=cfg)
        d, b = glb_to_astc.parse_glb(out_bytes)
        ext_col = bake_ao_colab._read_accessor(d, b, d["meshes"][0]["primitives"][0]["attributes"]["COLOR_0"])
        int_col = bake_ao_colab._read_accessor(d, b, d["meshes"][1]["primitives"][0]["attributes"]["COLOR_0"])

        self.assertGreaterEqual(float(ext_col[:, 1].min()), 0.449)
        self.assertGreaterEqual(float(int_col[:, 1].min()), 0.599)
        self.assertGreater(float(int_col[:, 1].mean()), float(ext_col[:, 1].mean()) + 0.10)

    def test_ktx2_albedo_decoded_real_color_not_blind_white(self) -> None:
        """_extract_scene_geometry must decode real KTX2 ASTC albedo instead of returning [1, 1, 1]."""
        grass_img = Image.new("RGBA", (16, 16), (25, 130, 35, 255))
        ktx2_bytes = ktx2_writer.image_to_ktx2(grass_img, block_size="6x6", allow_fallback=True)

        pos, nrm, uv, idx = _make_quad(-5.0, 5.0, -5.0, 5.0, 0.0, 1.0)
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
            accessors.append({"bufferView": bv_idx, "componentType": ctype, "count": int(arr.shape[0]), "type": atype})
            return acc_idx

        p_acc = add_bv_acc(pos, 5126, "VEC3", 34962)
        n_acc = add_bv_acc(nrm, 5126, "VEC3", 34962)
        u_acc = add_bv_acc(uv, 5126, "VEC2", 34962)
        i_acc = add_bv_acc(idx, 5123, "SCALAR", 34963)
        pad = (-len(bin_buf)) % 4
        if pad:
            bin_buf.extend(b"\x00" * pad)
        img_off = len(bin_buf)
        bin_buf.extend(ktx2_bytes)
        img_bv = len(buffer_views)
        buffer_views.append({"buffer": 0, "byteOffset": img_off, "byteLength": len(ktx2_bytes)})

        doc = {
            "asset": {"version": "2.0"},
            "extensionsUsed": ["KHR_texture_basisu"],
            "scene": 0,
            "scenes": [{"nodes": [0]}],
            "nodes": [{"name": "GRASS_VERGE", "mesh": 0}],
            "meshes": [
                {
                    "primitives": [
                        {
                            "attributes": {"POSITION": p_acc, "NORMAL": n_acc, "TEXCOORD_0": u_acc},
                            "indices": i_acc,
                            "material": 0,
                        }
                    ]
                }
            ],
            "materials": [
                {
                    "name": "mat_grass",
                    "alphaMode": "OPAQUE",
                    "pbrMetallicRoughness": {
                        "baseColorFactor": [1.0, 1.0, 1.0, 1.0],
                        "baseColorTexture": {"index": 0},
                    },
                }
            ],
            "textures": [{"extensions": {"KHR_texture_basisu": {"source": 0}}}],
            "images": [{"name": "grass_ktx2", "mimeType": "image/ktx2", "bufferView": img_bv}],
            "bufferViews": buffer_views,
            "accessors": accessors,
            "buffers": [{"byteLength": len(bin_buf)}],
        }
        _ov, _ot, tri_albedos, _tn, _po = bake_g4_photoreal._extract_scene_geometry(doc, bytes(bin_buf))
        self.assertEqual(len(tri_albedos), 2)
        mean_alb = tri_albedos.mean(axis=0)
        # Must NOT be [1.0, 1.0, 1.0] white; green channel must clearly dominate red & blue.
        self.assertLess(float(mean_alb[0]), 0.15)
        self.assertGreater(float(mean_alb[1]), float(mean_alb[0]) * 3.0)
        self.assertGreater(float(mean_alb[1]), float(mean_alb[2]) * 3.0)

    def test_fail_fast_cuda_and_flat_car_classification_and_warp_kernel_compat(self) -> None:
        """Strict CUDA mode must fail fast without silent CPU fallback; flat cars must classify as 'car'."""
        fake_warp = mock.MagicMock()
        fake_warp.is_cuda_available.return_value = False
        with mock.patch.dict(sys.modules, {"warp": fake_warp}):
            with self.assertRaises(RuntimeError):
                bake_ao_colab._try_init_warp("cuda")
            with self.assertRaises(RuntimeError):
                bake_ao_colab._try_init_warp("warp")
            with self.assertRaises(RuntimeError):
                bake_ao_colab._try_init_warp("auto", require_cuda=True)
            with self.assertRaises(RuntimeError):
                bake_ao_colab._try_init_warp("numpy", require_cuda=True)

        # Flat car GLB filenames must NOT default to 'track'.
        for flat_car in ("porsche_911_gt3.glb", "bmw_m3_e30.glb", "mclaren_f1.glb", "custom_mystery_mod.glb"):
            atype, _slug, _sky = bake_g4_photoreal.classify_asset(flat_car)
            self.assertEqual(atype, "car", f"Expected {flat_car} to classify as 'car', got {atype}")

        for flat_track in ("interlagos.glb", "spa.glb", "monza_circuit.glb", "courses/custom_track.glb"):
            atype, _slug, _sky = bake_g4_photoreal.classify_asset(flat_track)
            self.assertEqual(atype, "track", f"Expected {flat_track} to classify as 'track', got {atype}")

        # Warp kernels must not use inline Python ternary expressions (incompatible with warp-lang < 1.8).
        for fn in (bake_g4_photoreal._make_dual_radius_warp_kernels, bake_ao_colab._make_warp_kernels):
            src = inspect.getsource(fn)
            self.assertNotIn(" if d[1] >= 0.0 else ", src)


if __name__ == "__main__":
    unittest.main()
