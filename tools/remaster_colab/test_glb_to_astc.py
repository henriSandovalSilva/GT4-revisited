"""Unit tests for tools/remaster_colab/glb_to_astc.py.

Run from repository root:
    python -m unittest -v tools/remaster_colab/test_glb_to_astc.py
"""

from __future__ import annotations

import io
import struct
import sys
import tempfile
import unittest
from pathlib import Path

from PIL import Image

TOOL_DIR = Path(__file__).resolve().parent
if str(TOOL_DIR) not in sys.path:
    sys.path.insert(0, str(TOOL_DIR))

import glb_to_astc  # noqa: E402
import ktx2_writer  # noqa: E402


def _make_sample_glb(
    width: int = 32,
    height: int = 16,
    *,
    fmt: str = "PNG",
    mime_type: str = "image/png",
) -> tuple[bytes, bytes, bytes]:
    """Build a minimal valid GLB with 1 triangle (positions + indices) and 1 embedded image."""
    positions = struct.pack("<9f", 0.0, 0.0, 0.0, 1.0, 0.0, 0.0, 0.0, 1.0, 0.0)
    indices = struct.pack("<3H", 0, 1, 2) + b"\x00\x00"  # 4-byte padded

    img = Image.new("RGBA", (width, height), (180, 40, 20, 255))
    buf = io.BytesIO()
    if fmt == "JPEG":
        img.convert("RGB").save(buf, format="JPEG", quality=90)
    else:
        img.save(buf, format="PNG")
    img_bytes = buf.getvalue()

    bin_buf = bytearray()
    pos_off = 0
    bin_buf.extend(positions)
    idx_off = len(bin_buf)
    bin_buf.extend(indices)
    img_off = len(bin_buf)
    bin_buf.extend(img_bytes)
    while len(bin_buf) % 4:
        bin_buf.append(0)

    doc = {
        "asset": {"version": "2.0"},
        "scene": 0,
        "scenes": [{"nodes": [0]}],
        "nodes": [{"name": "COL_ASPHALT", "mesh": 0}],
        "meshes": [
            {
                "primitives": [
                    {
                        "attributes": {"POSITION": 0},
                        "indices": 1,
                        "material": 0,
                    }
                ]
            }
        ],
        "materials": [
            {
                "name": "road_mat",
                "pbrMetallicRoughness": {
                    "baseColorTexture": {"index": 0},
                },
            }
        ],
        "textures": [{"source": 0}],
        "images": [{"name": "asphalt", "bufferView": 2, "mimeType": mime_type}],
        "accessors": [
            {
                "bufferView": 0,
                "componentType": 5126,
                "count": 3,
                "type": "VEC3",
                "min": [0.0, 0.0, 0.0],
                "max": [1.0, 1.0, 0.0],
            },
            {
                "bufferView": 1,
                "componentType": 5123,
                "count": 3,
                "type": "SCALAR",
            },
        ],
        "bufferViews": [
            {"buffer": 0, "byteOffset": pos_off, "byteLength": len(positions)},
            {"buffer": 0, "byteOffset": idx_off, "byteLength": 6},
            {"buffer": 0, "byteOffset": img_off, "byteLength": len(img_bytes)},
        ],
        "buffers": [{"byteLength": len(bin_buf)}],
    }
    return glb_to_astc.build_glb(doc, bytes(bin_buf)), positions, indices[:6]


class TestGlbToAstc(unittest.TestCase):
    def test_track_profile_astc_6x6_preserves_geometry_verbatim(self) -> None:
        src_glb, expected_pos, expected_idx = _make_sample_glb(64, 32, fmt="PNG", mime_type="image/png")

        out_glb, stats = glb_to_astc.convert_glb_bytes(
            src_glb,
            block_size="6x6",
            allow_fallback=True,
        )

        self.assertEqual(stats.total_images, 1)
        self.assertEqual(stats.converted_images, 1)
        self.assertEqual(stats.kept_ktx2_images, 0)
        self.assertGreater(stats.vram_before_bytes, stats.vram_after_bytes)

        doc, bin_data = glb_to_astc.parse_glb(out_glb)
        self.assertIn("KHR_texture_basisu", doc.get("extensionsUsed", []))

        # Verify geometry accessors point to exact original bytes.
        pos_bv = doc["bufferViews"][doc["accessors"][0]["bufferView"]]
        idx_bv = doc["bufferViews"][doc["accessors"][1]["bufferView"]]
        self.assertEqual(
            bin_data[pos_bv["byteOffset"] : pos_bv["byteOffset"] + pos_bv["byteLength"]],
            expected_pos,
        )
        self.assertEqual(
            bin_data[idx_bv["byteOffset"] : idx_bv["byteOffset"] + idx_bv["byteLength"]],
            expected_idx,
        )

        # Verify embedded KTX2 ASTC 6x6 image with full mipmaps.
        im = doc["images"][0]
        self.assertEqual(im["mimeType"], "image/ktx2")
        self.assertEqual(doc["textures"][0]["extensions"]["KHR_texture_basisu"]["source"], 0)
        ktx_bv = doc["bufferViews"][im["bufferView"]]
        ktx_bytes = bin_data[ktx_bv["byteOffset"] : ktx_bv["byteOffset"] + ktx_bv["byteLength"]]
        info = ktx2_writer.parse_ktx2_header(ktx_bytes)
        self.assertEqual(info["vkFormat"], ktx2_writer.VK_FORMAT_ASTC_6x6_UNORM_BLOCK)
        self.assertEqual(info["pixelWidth"], 64)
        self.assertEqual(info["pixelHeight"], 32)
        self.assertEqual(info["levelCount"], ktx2_writer.expected_mip_count(64, 32))

    def test_car_profile_astc_4x4_from_jpeg_and_idempotent_rerun(self) -> None:
        src_glb, expected_pos, _ = _make_sample_glb(32, 32, fmt="JPEG", mime_type="image/jpeg")

        out1, stats1 = glb_to_astc.convert_glb_bytes(src_glb, block_size="4x4", allow_fallback=True)
        self.assertEqual(stats1.converted_images, 1)

        doc1, bin1 = glb_to_astc.parse_glb(out1)
        im1 = doc1["images"][0]
        ktx_bv = doc1["bufferViews"][im1["bufferView"]]
        ktx1 = bin1[ktx_bv["byteOffset"] : ktx_bv["byteOffset"] + ktx_bv["byteLength"]]
        info1 = ktx2_writer.parse_ktx2_header(ktx1)
        self.assertEqual(info1["vkFormat"], ktx2_writer.VK_FORMAT_ASTC_4x4_UNORM_BLOCK)

        # Running again on an already-KTX2 GLB preserves KTX2 bytes untouched.
        out2, stats2 = glb_to_astc.convert_glb_bytes(out1, block_size="4x4", allow_fallback=True)
        self.assertEqual(stats2.converted_images, 0)
        self.assertEqual(stats2.kept_ktx2_images, 1)
        doc2, bin2 = glb_to_astc.parse_glb(out2)
        pos_bv2 = doc2["bufferViews"][doc2["accessors"][0]["bufferView"]]
        self.assertEqual(
            bin2[pos_bv2["byteOffset"] : pos_bv2["byteOffset"] + pos_bv2["byteLength"]],
            expected_pos,
        )

    def test_keep_png_fallback_wires_khr_texture_basisu_dual_images(self) -> None:
        src_glb, _, _ = _make_sample_glb(16, 16, fmt="PNG", mime_type="image/png")

        out_glb, stats = glb_to_astc.convert_glb_bytes(
            src_glb,
            block_size="6x6",
            keep_png_fallback=True,
            allow_fallback=True,
        )
        self.assertEqual(stats.converted_images, 1)

        doc, bin_data = glb_to_astc.parse_glb(out_glb)
        self.assertEqual(len(doc["images"]), 2)
        tex0 = doc["textures"][0]
        self.assertEqual(tex0["source"], 0)
        self.assertEqual(doc["images"][0]["mimeType"], "image/png")
        ktx_idx = tex0["extensions"]["KHR_texture_basisu"]["source"]
        self.assertEqual(ktx_idx, 1)
        self.assertEqual(doc["images"][ktx_idx]["mimeType"], "image/ktx2")

        ktx_bv = doc["bufferViews"][doc["images"][ktx_idx]["bufferView"]]
        ktx_bytes = bin_data[ktx_bv["byteOffset"] : ktx_bv["byteOffset"] + ktx_bv["byteLength"]]
        info = ktx2_writer.parse_ktx2_header(ktx_bytes)
        self.assertEqual(info["vkFormat"], ktx2_writer.VK_FORMAT_ASTC_6x6_UNORM_BLOCK)

    def test_cli_end_to_end_file_conversion(self) -> None:
        src_glb, _, _ = _make_sample_glb(24, 24, fmt="PNG", mime_type="image/png")
        with tempfile.TemporaryDirectory() as tmp:
            in_path = Path(tmp) / "interlagos.glb"
            out_path = Path(tmp) / "interlagos_astc.glb"
            in_path.write_bytes(src_glb)
            rc = glb_to_astc.main([str(in_path), "-o", str(out_path), "--profile", "track", "--allow-fallback"])
            self.assertEqual(rc, 0)
            self.assertTrue(out_path.is_file())
            doc, _ = glb_to_astc.parse_glb(out_path.read_bytes())
            self.assertEqual(doc["images"][0]["mimeType"], "image/ktx2")


if __name__ == "__main__":
    unittest.main()
