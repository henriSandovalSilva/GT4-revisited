"""Unit tests for the GT4 Quest 3 offline remaster & KTX2 ASTC pipeline.

Run from repository root:
    python -m unittest -v tools/remaster_colab/test_remaster.py
"""

from __future__ import annotations

import json
import struct
import sys
import tempfile
import unittest
import zipfile
from pathlib import Path

import numpy as np
from PIL import Image

REPO_ROOT = Path(__file__).resolve().parents[2]
TOOL_DIR = Path(__file__).resolve().parent
if str(TOOL_DIR) not in sys.path:
    sys.path.insert(0, str(TOOL_DIR))

import ktx2_writer  # noqa: E402
import pack_remaster  # noqa: E402


class TestAnimFilterAndKeys(unittest.TestCase):
    def test_skips_clut_animated_textures(self) -> None:
        self.assertTrue(pack_remaster.should_skip_texture("set0-4-anim-0123456789abcdef.png"))
        self.assertTrue(pack_remaster.should_skip_texture("crs/tsukuba/set1-2-paint3-anim-fedcba9876543210.png"))
        self.assertTrue(pack_remaster.should_skip_texture("img0-0-ANIM-ABCDEF0123456789.PNG"))
        self.assertTrue(pack_remaster.should_skip_texture("anim-0123456789abcdef.ktx2"))

    def test_keeps_non_animated_textures_without_false_positives(self) -> None:
        self.assertFalse(pack_remaster.should_skip_texture("set0-4-0123456789abcdef.png"))
        self.assertFalse(pack_remaster.should_skip_texture("car/hq/nsx_r_02/set0-0-paint2-0123456789abcdef.png"))
        self.assertFalse(pack_remaster.should_skip_texture("animal-0123456789abcdef.png"))
        self.assertFalse(pack_remaster.should_skip_texture("0123456789abcdef.png"))

    def test_extract_texture_key_matches_engine_rules(self) -> None:
        self.assertEqual(pack_remaster.extract_texture_key("0123456789abcdef.png"), "0123456789abcdef")
        self.assertEqual(pack_remaster.extract_texture_key("set0-3-ABCDEF0123456789.PNG"), "abcdef0123456789")
        self.assertEqual(pack_remaster.extract_texture_key("tyre_0123456789abcdef.ktx2"), "0123456789abcdef")
        self.assertEqual(pack_remaster.extract_texture_key("tyre.0123456789abcdef.png"), "0123456789abcdef")
        self.assertEqual(pack_remaster.extract_texture_key("tyre 0123456789abcdef.png"), "0123456789abcdef")
        # Invalid separator or short key must be rejected.
        self.assertIsNone(pack_remaster.extract_texture_key("tyreX0123456789abcdef.png"))
        self.assertIsNone(pack_remaster.extract_texture_key("short-01234567.png"))
        self.assertIsNone(pack_remaster.extract_texture_key("textures.txt"))


class TestAlphaBorderInpaintAndUpscale(unittest.TestCase):
    def test_inpaint_removes_black_halo_on_transparent_edges(self) -> None:
        # Classic PS2 decal: bright red square in center, pure black (0,0,0,0) transparent border.
        arr = np.zeros((16, 16, 4), dtype=np.uint8)
        arr[4:12, 4:12] = (240, 20, 20, 255)
        src = Image.fromarray(arr, mode="RGBA")

        bled = pack_remaster.inpaint_alpha_border(src, iterations=6)
        bled_arr = np.asarray(bled)

        # Opaque core must remain untouched.
        np.testing.assert_array_equal(bled_arr[6, 6], np.array([240, 20, 20], dtype=np.uint8))
        # Adjacent transparent pixels must inherit red instead of black (0,0,0).
        self.assertGreaterEqual(int(bled_arr[3, 6, 0]), 230)
        self.assertLessEqual(int(bled_arr[3, 6, 1]), 25)
        self.assertGreaterEqual(int(bled_arr[12, 8, 0]), 230)

        # Simulate 4x AI upscale (bicubic RGB) and verify edge pixels have zero dark halo.
        def mock_4x(rgb_img: Image.Image) -> Image.Image:
            return rgb_img.resize((rgb_img.width * 4, rgb_img.height * 4), Image.Resampling.BICUBIC)

        up = pack_remaster.upscale_rgba_clean(src, upscaler=mock_4x, inpaint_iterations=6)
        self.assertEqual(up.size, (64, 64))
        up_arr = np.asarray(up)

        # Semi-transparent anti-aliased edge pixels (alpha between 30 and 220) must stay red, not darkened!
        edge_mask = (up_arr[:, :, 3] >= 30) & (up_arr[:, :, 3] <= 220)
        self.assertTrue(np.any(edge_mask), "Expected semi-transparent border pixels after 4x upscale")
        min_edge_red = int(up_arr[:, :, 0][edge_mask].min())
        self.assertGreaterEqual(min_edge_red, 210, f"Detected dark halo on alpha edge: min R={min_edge_red}")

        # Transparent outer corners stay fully transparent (alpha == 0).
        self.assertEqual(int(up_arr[0, 0, 3]), 0)
        # Opaque center stays fully opaque (alpha == 255).
        self.assertEqual(int(up_arr[32, 32, 3]), 255)


class TestSmartDownscaleAndClassification(unittest.TestCase):
    def test_apply_resolution_cap_preserves_aspect_and_never_upscales(self) -> None:
        wide = Image.new("RGBA", (4096, 2048), (100, 150, 200, 255))
        capped = pack_remaster.apply_resolution_cap(wide, 2048)
        self.assertEqual(capped.size, (2048, 1024))

        tall = Image.new("RGBA", (512, 2048), (100, 150, 200, 255))
        capped_tall = pack_remaster.apply_resolution_cap(tall, 1024)
        self.assertEqual(capped_tall.size, (256, 1024))

        small = Image.new("RGBA", (256, 128), (100, 150, 200, 255))
        untouched = pack_remaster.apply_resolution_cap(small, 1024)
        self.assertEqual(untouched.size, (256, 128))

    def test_premultiplied_downscale_keeps_clean_edge_color(self) -> None:
        # Bright green opaque half + black transparent half: naive box/lanczos darkens border to ~127.
        arr = np.zeros((64, 64, 4), dtype=np.uint8)
        arr[:, :32] = (10, 240, 10, 255)
        img = Image.fromarray(arr, mode="RGBA")
        down = pack_remaster.apply_resolution_cap(img, 32)
        down_arr = np.asarray(down)
        # Visible pixels (alpha > 10) should keep green close to 240, not halved by black RGB.
        visible = down_arr[:, :, 3] > 10
        self.assertGreaterEqual(int(down_arr[:, :, 1][visible].min()), 220)

    def test_classify_texture_profiles(self) -> None:
        car = pack_remaster.classify_texture("car/hq/nsx_r_02/set0-0-0123456789abcdef.png", (512, 512))
        self.assertEqual(car.block_size, "4x4")
        self.assertEqual(car.max_side, 2048)

        ui = pack_remaster.classify_texture("projects/gt4/gtmode/img0-0-0123456789abcdef.png", (512, 256))
        self.assertEqual(ui.block_size, "4x4")
        self.assertEqual(ui.max_side, 2048)

        track = pack_remaster.classify_texture("crs/tsukuba/set2-14-0123456789abcdef.png", (512, 512))
        self.assertEqual(track.block_size, "6x6")
        self.assertEqual(track.max_side, 1024)


class TestKtx2BinaryIntegrity(unittest.TestCase):
    def _assert_valid_ktx2(self, payload: bytes, width: int, height: int, expected_vk_format: int, bw: int, bh: int) -> dict:
        self.assertTrue(payload.startswith(ktx2_writer.KTX2_MAGIC))
        parsed = ktx2_writer.parse_ktx2_header(payload)
        self.assertEqual(parsed["vkFormat"], expected_vk_format)
        self.assertEqual(parsed["typeSize"], 1)
        self.assertEqual(parsed["pixelWidth"], width)
        self.assertEqual(parsed["pixelHeight"], height)
        self.assertEqual(parsed["pixelDepth"], 0)
        self.assertEqual(parsed["layerCount"], 0)
        self.assertEqual(parsed["faceCount"], 1)
        self.assertEqual(parsed["supercompressionScheme"], 0)
        self.assertEqual(parsed["levelCount"], ktx2_writer.expected_mip_count(width, height))

        # Check DFD ASTC colorModel (162) and texelBlockDimension (bw-1, bh-1).
        dfd_off = parsed["dfdByteOffset"]
        dfd_len = parsed["dfdByteLength"]
        self.assertEqual(dfd_len, 44)
        color_model = payload[dfd_off + 12]
        block_dim_x = payload[dfd_off + 16] + 1
        block_dim_y = payload[dfd_off + 17] + 1
        self.assertEqual(color_model, ktx2_writer.KHR_DF_MODEL_ASTC)
        self.assertEqual((block_dim_x, block_dim_y), (bw, bh))

        # Check levelIndex offsets: 16-byte aligned, non-overlapping, stored smallest-to-largest.
        levels = parsed["levels"]
        min_data_off = ktx2_writer.KTX2_HEADER_SIZE + len(levels) * ktx2_writer.KTX2_LEVEL_ENTRY_SIZE
        for i, lvl in enumerate(levels):
            self.assertEqual(lvl["byteOffset"] % 16, 0)
            self.assertGreaterEqual(lvl["byteOffset"], min_data_off)
            self.assertLessEqual(lvl["byteOffset"] + lvl["byteLength"], len(payload))
            if i + 1 < len(levels):
                # KTX2 spec: smaller mip (i+1) comes earlier in file than larger mip (i).
                self.assertLess(levels[i + 1]["byteOffset"], lvl["byteOffset"])
        return parsed

    def test_astc_4x4_and_6x6_power_of_two_and_npot(self) -> None:
        for (w, h, block_size, vk_fmt, bw, bh) in (
            (64, 64, "4x4", ktx2_writer.VK_FORMAT_ASTC_4x4_UNORM_BLOCK, 4, 4),
            (128, 64, "6x6", ktx2_writer.VK_FORMAT_ASTC_6x6_UNORM_BLOCK, 6, 6),
            (100, 60, "4x4", ktx2_writer.VK_FORMAT_ASTC_4x4_UNORM_BLOCK, 4, 4),
            (75, 45, "6x6", ktx2_writer.VK_FORMAT_ASTC_6x6_UNORM_BLOCK, 6, 6),
        ):
            img = Image.new("RGBA", (w, h), (32, 128, 224, 255))
            payload = ktx2_writer.image_to_ktx2(img, block_size=block_size, allow_fallback=True)
            parsed = self._assert_valid_ktx2(payload, w, h, vk_fmt, bw, bh)

            # Verify void-extent ASTC block header & encoded RGBA UNORM16 color on mip 0.
            mip0_off = parsed["levels"][0]["byteOffset"]
            block0 = payload[mip0_off : mip0_off + 16]
            self.assertEqual(block0[:8], b"\xFC\xFD\xFF\xFF\xFF\xFF\xFF\xFF")
            r16, g16, b16, a16 = struct.unpack_from("<HHHH", block0, 8)
            self.assertEqual((r16 >> 8, g16 >> 8, b16 >> 8, a16 >> 8), (32, 128, 224, 255))

    def test_rejects_oversized_dimensions(self) -> None:
        with self.assertRaises(ValueError):
            ktx2_writer.write_ktx2([b"\x00" * 16], 8192, 64, "4x4")

    def test_build_mip_chain_preserves_alpha_coverage_for_mask_fence(self) -> None:
        # 128x128 chainlink/wire fence mask: 1px vertical bars every 8 cols + 1px horizontal wires every 8 rows
        # (~23.4% coverage at alphaCutoff=0.5). Thin 1px features drop below 0.5 quickly under Lanczos downscaling.
        arr = np.zeros((128, 128, 4), dtype=np.uint8)
        arr[:, ::8] = (200, 210, 220, 255)
        arr[::8, :] = (200, 210, 220, 255)
        fence = Image.fromarray(arr, mode="RGBA")
        cov0 = ktx2_writer.alpha_coverage(fence, 0.5)
        self.assertGreater(cov0, 0.18)
        self.assertLess(cov0, 0.30)

        # Without Castaño preservation, mip 1 and mip 2 lose almost all coverage (fence vanishes at distance).
        raw_mips = ktx2_writer.build_mip_chain(fence, alpha_cutoff=None)
        self.assertLess(ktx2_writer.alpha_coverage(raw_mips[2], 0.5), 0.02)

        # With default Castaño coverage preservation (alpha_cutoff=0.5), mips 1..3 keep fence coverage close to mip 0.
        preserved_mips = ktx2_writer.build_mip_chain(fence, alpha_cutoff=0.5)
        self.assertEqual(len(preserved_mips), ktx2_writer.expected_mip_count(128, 128))
        for lvl in (1, 2, 3):
            cov = ktx2_writer.alpha_coverage(preserved_mips[lvl], 0.5)
            self.assertAlmostEqual(cov, cov0, delta=0.08, msg=f"Mip {lvl} drifted from mip 0 coverage ({cov} vs {cov0})")
            # Visible pixels keep clean straight RGB (no dark halo).
            lvl_arr = np.asarray(preserved_mips[lvl])
            vis = lvl_arr[:, :, 3] >= 128
            self.assertTrue(np.any(vis), f"Mip {lvl} has no visible alpha-tested pixels")
            self.assertGreaterEqual(int(lvl_arr[:, :, 0][vis].min()), 180)


class TestEndToEndPackAndZip(unittest.TestCase):
    def test_pack_directory_and_create_mod_zip(self) -> None:
        with tempfile.TemporaryDirectory(prefix="gt4_remaster_test_") as tmp:
            root = Path(tmp)
            in_dir = root / "dump"
            out_dir = root / "mod"
            zip_path = root / "gt4_quest3_remaster.zip"

            car_png = in_dir / "car" / "hq" / "nsx_r_02" / "set0-0-0123456789abcdef.png"
            crs_png = in_dir / "crs" / "tsukuba" / "set2-1-fedcba9876543210.png"
            anim_png = in_dir / "crs" / "tsukuba" / "set2-9-anim-1122334455667788.png"
            txt_file = in_dir / "textures.txt"

            for p in (car_png, crs_png, anim_png):
                p.parent.mkdir(parents=True, exist_ok=True)
            Image.new("RGBA", (64, 64), (200, 40, 40, 255)).save(car_png)
            Image.new("RGBA", (64, 64), (80, 80, 90, 255)).save(crs_png)
            Image.new("RGBA", (32, 32), (255, 255, 0, 255)).save(anim_png)
            txt_file.write_text("# dump index\n", encoding="utf-8")

            def mock_2x(rgb: Image.Image) -> Image.Image:
                return rgb.resize((rgb.width * 2, rgb.height * 2), Image.Resampling.BICUBIC)

            cfg = pack_remaster.PackConfig(
                max_side_4x4=128,
                max_side_6x6=64,
                allow_fallback=True,
                workers=1,
            )
            stats = pack_remaster.pack_directory(in_dir, out_dir, cfg, upscaler=mock_2x)

            self.assertEqual(stats.failed, 0)
            self.assertEqual(stats.skipped_anim, 1)
            self.assertEqual(stats.packed_4x4, 1)
            self.assertEqual(stats.packed_6x6, 1)

            # Verify animated texture was never written.
            self.assertFalse((out_dir / "textures" / "crs" / "tsukuba" / "set2-9-anim-1122334455667788.ktx2").exists())

            # Create ZIP and verify contents + binary integrity of every .ktx2 inside.
            pack_remaster.create_mod_zip(out_dir, zip_path)
            self.assertTrue(zip_path.is_file())

            with zipfile.ZipFile(zip_path, "r") as zf:
                names = set(zf.namelist())
                self.assertIn("mod.ini", names)
                self.assertIn("manifest.json", names)
                car_arc = "textures/car/hq/nsx_r_02/set0-0-0123456789abcdef.ktx2"
                crs_arc = "textures/crs/tsukuba/set2-1-fedcba9876543210.ktx2"
                self.assertIn(car_arc, names)
                self.assertIn(crs_arc, names)

                car_hdr = ktx2_writer.parse_ktx2_header(zf.read(car_arc))
                self.assertEqual(car_hdr["vkFormat"], ktx2_writer.VK_FORMAT_ASTC_4x4_UNORM_BLOCK)
                self.assertEqual((car_hdr["pixelWidth"], car_hdr["pixelHeight"]), (128, 128))

                crs_hdr = ktx2_writer.parse_ktx2_header(zf.read(crs_arc))
                self.assertEqual(crs_hdr["vkFormat"], ktx2_writer.VK_FORMAT_ASTC_6x6_UNORM_BLOCK)
                # 64 -> 2x upscale = 128 -> capped to max_side_6x6=64!
                self.assertEqual((crs_hdr["pixelWidth"], crs_hdr["pixelHeight"]), (64, 64))


class TestColabNotebookValidity(unittest.TestCase):
    def test_notebook_is_valid_nbformat_v4(self) -> None:
        nb_path = TOOL_DIR / "colab_remaster_gt4.ipynb"
        self.assertTrue(nb_path.is_file(), f"Missing notebook: {nb_path}")
        nb = json.loads(nb_path.read_text(encoding="utf-8"))
        self.assertEqual(nb.get("nbformat"), 4)
        self.assertGreaterEqual(len(nb.get("cells", [])), 5)
        code_cells = [c for c in nb["cells"] if c.get("cell_type") == "code"]
        self.assertGreaterEqual(len(code_cells), 4)
        joined_source = "\n".join("".join(c.get("source", [])) for c in code_cells)
        self.assertIn("astcenc", joined_source)
        self.assertIn("4x-UltraSharp", joined_source)
        self.assertIn("pack_remaster", joined_source)


if __name__ == "__main__":
    unittest.main()
