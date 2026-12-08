"""Unit tests for Tier 2 Offline Photorealism pipeline (`bake_tier2_photoreal.py`)."""

from __future__ import annotations

import io
import json
import math
from pathlib import Path
import struct
import sys

import numpy as np
from PIL import Image
import pytest

TOOL_DIR = Path(__file__).resolve().parent
if str(TOOL_DIR) not in sys.path:
    sys.path.insert(0, str(TOOL_DIR))

import bake_ibl_probes  # noqa: E402
import bake_tier2_photoreal as t2  # noqa: E402
import ktx2_writer  # noqa: E402


def _make_png_bytes(width: int, height: int, rgb: tuple[int, int, int], alpha: int = 255) -> bytes:
    arr = np.zeros((height, width, 4), dtype=np.uint8)
    # Add deterministic micro-variation so delighting / Toksvig have real texture signal
    yy, xx = np.mgrid[0:height, 0:width]
    wave = (np.sin(xx * 0.45) * np.cos(yy * 0.35) * 18.0 + (xx / max(width, 1) - 0.5) * 35.0)
    for c in range(3):
        arr[:, :, c] = np.clip(rgb[c] + wave, 0, 255).astype(np.uint8)
    arr[:, :, 3] = alpha
    buf = io.BytesIO()
    Image.fromarray(arr, mode="RGBA").save(buf, format="PNG")
    return buf.getvalue()


def _build_synthetic_track_glb(path: Path) -> Path:
    """Build a minimal valid GLB track loop with safe asphalt + blocked sponsor/foliage textures."""
    # Create an octagonal track ring of road quads + side wall triangles
    n_seg = 16
    r_in, r_out = 40.0, 52.0
    verts: list[list[float]] = []
    norms: list[list[float]] = []
    uvs: list[list[float]] = []
    indices: list[int] = []

    for i in range(n_seg):
        th0 = 2.0 * math.pi * i / n_seg
        th1 = 2.0 * math.pi * ((i + 1) % n_seg) / n_seg
        base = len(verts)
        for r, th, u, v in (
            (r_in, th0, 0.0, 0.0),
            (r_out, th0, 1.0, 0.0),
            (r_out, th1, 1.0, 1.0),
            (r_in, th1, 0.0, 1.0),
        ):
            verts.append([r * math.cos(th), 0.0, r * math.sin(th)])
            norms.append([0.0, 1.0, 0.0])
            uvs.append([u, v])
        indices.extend([base + 0, base + 1, base + 2, base + 0, base + 2, base + 3])

    pos_bytes = np.asarray(verts, dtype="<f4").tobytes()
    nrm_bytes = np.asarray(norms, dtype="<f4").tobytes()
    uv_bytes = np.asarray(uvs, dtype="<f4").tobytes()
    idx_bytes = np.asarray(indices, dtype="<u4").tobytes()

    asphalt_png = _make_png_bytes(64, 64, (92, 94, 98), alpha=255)
    sponsor_png = _make_png_bytes(64, 64, (220, 40, 40), alpha=255)
    tree_png = _make_png_bytes(64, 64, (45, 110, 40), alpha=120)

    def pad4(b: bytes) -> bytes:
        rem = len(b) % 4
        return b + (b"\x00" * (4 - rem) if rem else b"")

    chunks = [pos_bytes, nrm_bytes, uv_bytes, idx_bytes, asphalt_png, sponsor_png, tree_png]
    buffer_views = []
    bin_parts = []
    offset = 0
    for raw in chunks:
        buffer_views.append({"buffer": 0, "byteOffset": offset, "byteLength": len(raw)})
        padded = pad4(raw)
        bin_parts.append(padded)
        offset += len(padded)
    bin_blob = b"".join(bin_parts)

    v_arr = np.asarray(verts, dtype=np.float32)
    doc = {
        "asset": {"version": "2.0"},
        "scene": 0,
        "scenes": [{"nodes": [0]}],
        "nodes": [{"name": "road_visual_0", "mesh": 0}],
        "meshes": [
            {
                "name": "track_ring",
                "primitives": [
                    {
                        "attributes": {"POSITION": 0, "NORMAL": 1, "TEXCOORD_0": 2},
                        "indices": 3,
                        "material": 0,
                    }
                ],
            }
        ],
        "materials": [
            {
                "name": "road_asphalt_main",
                "alphaMode": "OPAQUE",
                "pbrMetallicRoughness": {"baseColorTexture": {"index": 0}},
            },
            {
                "name": "sponsor_billboard_01",
                "alphaMode": "OPAQUE",
                "pbrMetallicRoughness": {"baseColorTexture": {"index": 1}},
            },
            {
                "name": "pine_tree_foliage",
                "alphaMode": "MASK",
                "alphaCutoff": 0.5,
                "pbrMetallicRoughness": {"baseColorTexture": {"index": 2}},
            },
        ],
        "textures": [{"source": 0}, {"source": 1}, {"source": 2}],
        "images": [
            {"name": "asphalt_main.png", "mimeType": "image/png", "bufferView": 4},
            {"name": "sponsor_rolex_board.png", "mimeType": "image/png", "bufferView": 5},
            {"name": "tree_leaf_mask.png", "mimeType": "image/png", "bufferView": 6},
        ],
        "accessors": [
            {
                "bufferView": 0,
                "componentType": 5126,
                "count": len(verts),
                "type": "VEC3",
                "min": v_arr.min(axis=0).tolist(),
                "max": v_arr.max(axis=0).tolist(),
            },
            {"bufferView": 1, "componentType": 5126, "count": len(norms), "type": "VEC3"},
            {"bufferView": 2, "componentType": 5126, "count": len(uvs), "type": "VEC2"},
            {"bufferView": 3, "componentType": 5125, "count": len(indices), "type": "SCALAR"},
        ],
        "bufferViews": buffer_views,
        "buffers": [{"byteLength": len(bin_blob)}],
    }

    json_bytes = json.dumps(doc, separators=(",", ":")).encode("utf-8")
    while len(json_bytes) % 4 != 0:
        json_bytes += b" "
    total_len = 12 + 8 + len(json_bytes) + 8 + len(bin_blob)
    glb = (
        struct.pack("<4sII", b"glTF", 2, total_len)
        + struct.pack("<II", len(json_bytes), 0x4E4F534A)
        + json_bytes
        + struct.pack("<II", len(bin_blob), 0x004E4942)
        + bin_blob
    )
    path.write_bytes(glb)
    return path


def test_l2_sh_projection_constant_radiance_exact():
    dirs = t2.fibonacci_sphere_dirs(256)
    rad = np.tile(np.array([[0.35, 0.65, 0.90]], dtype=np.float32), (len(dirs), 1))
    coeffs = t2.project_radiance_to_l2_sh(dirs, rad, window_l2=1.0)
    assert coeffs.shape == (9, 3)
    # Constant radiance C gives L0 = 2 * sqrt(pi) * C, all L1..L8 ~= 0
    scale = 2.0 * math.sqrt(math.pi)
    assert np.allclose(coeffs[0], np.array([0.35, 0.65, 0.90]) * scale, atol=1e-2)
    assert np.max(np.abs(coeffs[1:])) < 5e-2


def test_rgbm_roundtrip_and_gutter_dilation():
    hdr = np.zeros((32, 32, 3), dtype=np.float32)
    hdr[8:24, 8:24] = np.array([0.25, 1.80, 4.50], dtype=np.float32)
    rgbm = t2.encode_rgbm(hdr, max_range=6.0)
    assert rgbm.dtype == np.uint8 and rgbm.shape == (32, 32, 4)

    decoded = t2.decode_rgbm(rgbm, max_range=6.0)
    assert np.allclose(decoded[12, 12], np.array([0.25, 1.80, 4.50]), atol=0.05)

    valid = np.zeros((32, 32), dtype=bool)
    valid[8:24, 8:24] = True
    dilated = t2.dilate_rgba_gutter(rgbm, valid, iterations=4)
    # Pixels within 4 texels outside chart border must now carry valid non-black RGBM values
    assert np.allclose(t2.decode_rgbm(dilated[6:8, 12], max_range=6.0), np.array([0.25, 1.80, 4.50]), atol=0.06)


def test_pbr_delight_safety_gate_strict_red_team():
    opaque_img = Image.new("RGBA", (32, 32), (100, 100, 100, 255))
    alpha_img = Image.new("RGBA", (32, 32), (100, 100, 100, 180))

    # Safe tileable/organic opaque surfaces pass
    for name, mat in (
        ("spa_asphalt_01.png", "road_tarmac"),
        ("kerb_red_white.png", "track_kerb"),
        ("pit_concrete_wall.png", "concrete"),
        ("carbon_weave.png", "chassis_carbon"),
    ):
        ok, reason = t2.classify_pbr_delight_safety(name, [mat], ["OPAQUE"], opaque_img)
        assert ok, f"Expected safe for {name}, got {reason}"

    # Blocked surfaces (Red Team #384): sponsors, signs, logos, MASK/BLEND, alpha < 250, trees, liveries, atlases
    for name, mat, am, img in (
        ("rolex_sponsor_board.png", "track_sign", "OPAQUE", opaque_img),
        ("ferrari_livery_body.png", "car_paint", "OPAQUE", opaque_img),
        ("mixed_props_atlas.png", "asphalt_atlas", "OPAQUE", opaque_img),
        ("asphalt_alpha.png", "road_asphalt", "OPAQUE", alpha_img),
        ("asphalt_mask.png", "road_asphalt", "MASK", opaque_img),
        ("pine_tree_foliage.png", "tree_leaves", "MASK", alpha_img),
        ("fence_wire.png", "catch_fence", "BLEND", alpha_img),
        ("brake_marker_100.png", "distance_board", "OPAQUE", opaque_img),
    ):
        ok, _reason = t2.classify_pbr_delight_safety(name, [mat], [am], img)
        assert not ok, f"Expected BLOCKED for {name}/{mat}/{am}"


def test_end_to_end_tier2_pipeline_and_gt2p_binary(tmp_path: Path):
    glb_path = _build_synthetic_track_glb(tmp_path / "spa_mini.glb")
    out_dir = tmp_path / "out_tier2"

    # 1. Dry-run smoke check
    dry = t2.bake_track_tier2(glb_path, out_dir, dry_run=True)
    assert dry["dry_run"] is True
    assert dry["sky_preset"] == "overcast"
    assert dry["estimated_sh_stations"] >= 4

    # 2. Full Tier 2 pipeline (SH + PCC + 17^3 LUT + Safe PBR + RGBM ASTC_6x6_UNORM lightmap)
    cfg = t2.Tier2Config(
        sky_preset="overcast",
        sh_spacing_m=30.0,
        sh_lateral_count=3,
        sh_samples=24,
        pcc_sectors=2,
        pcc_probe_size=16,
        pcc_probe_mips=4,
        pcc_ggx_samples=8,
        bake_pbr=True,
        pbr_backend="heuristic",
        bake_lightmap=True,
        lightmap_size=64,
        lightmap_samples=8,
        allow_astc_fallback=True,
        backend="numpy",
    )
    report = t2.bake_track_tier2(glb_path, out_dir, config=cfg)

    # Verify GT2P binary integrity
    gt2p_path = Path(report["gt2p_path"])
    assert gt2p_path.exists()
    summary = t2.parse_gt2p_summary(gt2p_path.read_bytes())
    assert summary["sh_station_count"] >= 4
    assert summary["sh_lateral_count"] == 3
    assert summary["pcc_probe_count"] == 2
    assert summary["lut_zone_count"] == 3

    # Verify PCC sector cubemap KTX2 headers
    assert len(report["pcc_probes"]) == 2
    for pinfo in report["pcc_probes"]:
        probe_file = out_dir / pinfo["cubemap_asset"]
        assert probe_file.exists()
        hdr = bake_ibl_probes.parse_ktx2_cubemap_header(probe_file.read_bytes())
        assert hdr["faceCount"] == 6
        assert hdr["pixelWidth"] == 16
        assert hdr["levelCount"] == 4

    # Verify .cube LUT files exported
    for zname in report["lut_zones"]:
        cube = out_dir / "luts" / f"spa_mini_{zname}.cube"
        assert cube.exists()
        text = cube.read_text(encoding="utf-8")
        assert "LUT_3D_SIZE 17" in text

    # Verify strict Safe PBR filtering: ONLY asphalt processed; sponsor & tree MUST be skipped!
    pbr = report["pbr_safe"]
    assert pbr["processed_count"] == 1
    assert pbr["processed"][0]["name"] == "asphalt_main.png"
    assert pbr["processed"][0]["mean_roughness_after_toksvig"] >= pbr["processed"][0]["mean_roughness_before_toksvig"]
    skipped_names = {item["name"] for item in pbr["skipped"]}
    assert "sponsor_rolex_board.png" in skipped_names
    assert "tree_leaf_mask.png" in skipped_names

    # Verify Indirect Lightmap output is VK_FORMAT_ASTC_6x6_UNORM_BLOCK (165) — zero SDL3 patch needed!
    lm = report["indirect_lightmap"]
    assert lm["vk_format"] == ktx2_writer.VK_FORMAT_ASTC_6x6_UNORM_BLOCK
    assert lm["pathtracer_backend"] == "numpy_rt"
    lm_path = Path(lm["ktx2_path"])
    assert lm_path.exists()
    lm_hdr = ktx2_writer.parse_ktx2_header(lm_path.read_bytes())
    assert lm_hdr["vkFormat"] == 165
    assert lm_hdr["pixelWidth"] == 64 and lm_hdr["pixelHeight"] == 64
    assert Path(lm["uv2_path"]).read_bytes()[:4] == t2.LMV2_MAGIC


def test_tier2_honest_backends_and_fail_fast_cuda(tmp_path: Path, monkeypatch):
    """Tier 2 must fail fast on unavailable CUDA/unimplemented backends and never fake backend labels."""
    from unittest import mock

    fake_warp = mock.MagicMock()
    fake_warp.is_cuda_available.return_value = False
    monkeypatch.setitem(sys.modules, "warp", fake_warp)

    glb_path = _build_synthetic_track_glb(tmp_path / "interlagos_mini.glb")
    out_dir = tmp_path / "out_fail"

    with pytest.raises(RuntimeError):
        t2.bake_track_tier2(
            glb_path,
            out_dir,
            config=t2.Tier2Config(backend="cuda", allow_astc_fallback=True),
        )

    with pytest.raises(RuntimeError):
        t2.bake_track_tier2(
            glb_path,
            out_dir,
            config=t2.Tier2Config(backend="auto", require_cuda=True, allow_astc_fallback=True),
        )

    # Requesting unimplemented Mitsuba backend in Stage 5 must fail explicitly (never pretend).
    verts = np.array([[0, 0, 0], [10, 0, 0], [10, 0, 10]], dtype=np.float32)
    tris = np.array([[0, 1, 2]], dtype=np.int32)
    albs = np.array([[0.3, 0.3, 0.3]], dtype=np.float32)
    nrms = np.array([[0, 1, 0]], dtype=np.float32)
    with pytest.raises(RuntimeError):
        t2.bake_indirect_lightmap_rgbm(
            verts,
            tris,
            albs,
            nrms,
            out_dir,
            config=t2.Tier2Config(lightmap_size=16, lightmap_backend="mitsuba", allow_astc_fallback=True),
        )
