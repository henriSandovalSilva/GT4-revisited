"""End-to-end unit and integration tests for tools.ac2gt4."""

from __future__ import annotations

import io
import json
import math
import struct
import tempfile
import unittest
from pathlib import Path
from typing import Dict, List, Tuple

from PIL import Image

from tools.ac2gt4.__main__ import main as cli_main
from tools.ac2gt4.acd_parser import (
    _format_tire_size,
    apply_turbo_boost,
    infer_car_brand,
    load_car_data,
    pack_acd_bytes,
    unpack_acd_bytes,
)
from tools.ac2gt4.ini_gen import DEFAULT_CAR_DONOR, normalize_car_donor, select_car_donor
from tools.ac2gt4.ai_parser import (
    AiPoint,
    generate_checkpoints_from_ai_line,
    parse_fast_lane_bytes,
    write_ai_line_csv,
    write_fast_lane_bytes,
)
from tools.ac2gt4.glb_writer import (
    MAX_COL_TRIANGLES,
    MAX_COL_VERTICES,
    convert_car_kn5_to_glb,
    convert_track_kn5_to_glb,
    parse_ext_config_hide_patterns,
    parse_surfaces_ini_text,
)
from tools.ac2gt4.kn5_parser import (
    EncryptedKn5Error,
    Kn5File,
    Kn5Material,
    Kn5MaterialProperty,
    Kn5Node,
    Kn5Texture,
    Kn5TextureMapping,
    parse_kn5_bytes,
    write_kn5_bytes,
)


def _make_png(width: int, height: int, color: Tuple[int, int, int, int] = (180, 40, 40, 255)) -> bytes:
    img = Image.new("RGBA", (width, height), color)
    buf = io.BytesIO()
    img.save(buf, format="PNG")
    return buf.getvalue()


def _parse_glb_chunks(glb_bytes: bytes) -> Tuple[dict, bytes]:
    assert glb_bytes[:4] == b"glTF", "Missing glTF magic"
    version, total_len = struct.unpack_from("<II", glb_bytes, 4)
    assert version == 2
    assert total_len == len(glb_bytes)
    pos = 12
    doc = None
    bin_chunk = b""
    while pos + 8 <= total_len:
        clen, ctype = struct.unpack_from("<II", glb_bytes, pos)
        pos += 8
        payload = glb_bytes[pos : pos + clen]
        pos += clen
        if ctype == 0x4E4F534A:
            doc = json.loads(payload.decode("utf-8"))
        elif ctype == 0x004E4942:
            bin_chunk = payload
    assert doc is not None, "Missing JSON chunk"
    return doc, bin_chunk


def _quad_mesh(name: str, material_id: int = 0, y: float = 0.0, size: float = 10.0) -> Kn5Node:
    s = size * 0.5
    return Kn5Node(
        node_class=2,
        name=name,
        material_id=material_id,
        positions=[(-s, y, -s), (s, y, -s), (s, y, s), (-s, y, s)],
        normals=[(0.0, 1.0, 0.0)] * 4,
        uvs=[(0.0, 0.0), (1.0, 0.0), (1.0, 1.0), (0.0, 1.0)],
        indices=[0, 1, 2, 0, 2, 3],
    )


def _translation_mat4(tx: float, ty: float, tz: float) -> Tuple[float, ...]:
    return (
        1.0, 0.0, 0.0, 0.0,
        0.0, 1.0, 0.0, 0.0,
        0.0, 0.0, 1.0, 0.0,
        tx, ty, tz, 1.0,
    )


class TestAc2Gt4(unittest.TestCase):
    def test_kn5_rejects_encrypted_mod(self) -> None:
        encrypted = b"__AC_SHADERS_PATCH_KN5ENC_v1__" + b"\x00" * 64
        with self.assertRaises(EncryptedKn5Error):
            parse_kn5_bytes(encrypted)

    def test_kn5_v5_and_v6_roundtrip(self) -> None:
        png = _make_png(16, 16)
        mat = Kn5Material(
            name="car_paint",
            shader="ksPerPixelReflection",
            blend_mode=0,
            alpha_tested=False,
            depth_mode=0,
            properties=[Kn5MaterialProperty("ksDiffuse", 0.8, (0.0, 0.0), (0.0, 0.0, 0.0), (0.0, 0.0, 0.0, 0.0))],
            textures=[Kn5TextureMapping("txDiffuse", 0, "body.png")],
        )
        root = Kn5Node(node_class=1, name="ROOT", children=[_quad_mesh("BODY_MAIN", 0)])
        for ver in (5, 6):
            kn5 = Kn5File(version=ver, textures=[Kn5Texture("body.png", 1, png)], materials=[mat], root=root)
            parsed = parse_kn5_bytes(write_kn5_bytes(kn5))
            self.assertEqual(parsed.version, ver)
            self.assertEqual(len(parsed.textures), 1)
            self.assertEqual(parsed.textures[0].name, "body.png")
            self.assertEqual(len(parsed.materials), 1)
            self.assertEqual(parsed.root.children[0].name, "BODY_MAIN")
            self.assertEqual(len(parsed.root.children[0].positions), 4)

    def test_acd_pack_unpack_and_parse(self) -> None:
        folder = "ac_f1_2024"
        files: Dict[str, bytes] = {
            "car.ini": b"[INFO]\nSCREEN_NAME=Formula AC 2024\n[BASIC]\nTOTALMASS=798\n[GRAPHICS]\nDRIVEREYES=0.0,0.62,-0.15\n",
            "engine.ini": b"[ENGINE_DATA]\nMINIMUM=4000\nLIMITER=15000\n",
            "power.lut": b"4000|320\n8000|480\n12000|540\n15000|490\n",
            "drivetrain.ini": b"[TRACTION]\nTYPE=RWD\n[GEARS]\nCOUNT=8\nGEAR_R=-3.2\nGEAR_1=3.1\nGEAR_2=2.4\nGEAR_3=1.9\nGEAR_4=1.55\nGEAR_5=1.30\nGEAR_6=1.10\nGEAR_7=0.95\nGEAR_8=0.84\nFINAL=3.85\n",
            "tyres.ini": b"[FRONT]\nWIDTH=0.305\nRADIUS=0.360\nRIM_RADIUS=0.2286\n[REAR]\nWIDTH=0.405\nRADIUS=0.360\nRIM_RADIUS=0.2286\n",
            "aero.ini": b"[WING_0]\nCD_GAIN=0.82\n",
        }
        packed = pack_acd_bytes(files, folder)
        unpacked = unpack_acd_bytes(packed, folder)
        self.assertEqual(set(unpacked.keys()), set(files.keys()))
        self.assertIn(b"TOTALMASS=798", unpacked["car.ini"])

        with tempfile.TemporaryDirectory() as tmp:
            car_dir = Path(tmp) / folder
            car_dir.mkdir()
            (car_dir / "data.acd").write_bytes(packed)
            cd = load_car_data(car_dir)
            self.assertEqual(cd.name, "Formula AC 2024")
            self.assertEqual(cd.weight_kg, 798.0)
            self.assertEqual(cd.max_rpm, 15000.0)
            self.assertEqual(cd.drive_type, "MR")
            self.assertEqual(len(cd.gears), 8)
            self.assertAlmostEqual(cd.final_drive or 0.0, 3.85)
            self.assertEqual(cd.driver_eyes, (0.0, 0.62, -0.15))
            self.assertIsNotNone(cd.front_tire)
            self.assertIsNotNone(cd.rear_tire)

    def test_car_cli_end_to_end(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root_tmp = Path(tmp)
            car_dir = root_tmp / "f1_test_car"
            (car_dir / "data").mkdir(parents=True)
            (car_dir / "data" / "car.ini").write_text(
                "[INFO]\nSCREEN_NAME=Test Formula 1\n[BASIC]\nTOTALMASS=798\n[GRAPHICS]\nDRIVEREYES=0.0,0.60,-0.20\n",
                encoding="utf-8",
            )
            (car_dir / "data" / "engine.ini").write_text(
                "[ENGINE_DATA]\nMINIMUM=4000\nLIMITER=15000\n", encoding="utf-8"
            )
            (car_dir / "data" / "power.lut").write_text(
                "4000|300\n10000|520\n15000|480\n", encoding="utf-8"
            )
            (car_dir / "data" / "drivetrain.ini").write_text(
                "[TRACTION]\nTYPE=RWD\n[GEARS]\nCOUNT=6\nGEAR_1=3.0\nGEAR_2=2.2\nGEAR_3=1.7\nGEAR_4=1.35\nGEAR_5=1.1\nGEAR_6=0.92\nFINAL=3.6\n",
                encoding="utf-8",
            )

            # Build synthetic car KN5 v6 with oversized 1024x1024 texture, COCKPIT_HR + nested STEER_HR, and stripped nodes
            big_png = _make_png(1024, 1024, (220, 20, 20, 255))
            mat = Kn5Material(
                name="body_paint",
                shader="ksPerPixelReflection",
                blend_mode=0,
                alpha_tested=False,
                depth_mode=0,
                textures=[Kn5TextureMapping("txDiffuse", 0, "livery.png")],
            )
            steer_dummy = Kn5Node(
                node_class=1,
                name="STEER_HR",
                matrix=_translation_mat4(0.0, 0.55, 0.35),
                children=[_quad_mesh("steer_rim", 0, size=0.3)],
            )
            cockpit_dummy = Kn5Node(
                node_class=1,
                name="COCKPIT_HR",
                children=[_quad_mesh("cockpit_tub", 0, size=1.0), steer_dummy],
            )
            root = Kn5Node(
                node_class=1,
                name="CAR_ROOT",
                children=[
                    _quad_mesh("CHASSIS_BODY", 0, size=4.0),
                    cockpit_dummy,
                    Kn5Node(node_class=1, name="WHEEL_LF", children=[_quad_mesh("rim_lf", 0, size=0.6)]),
                    Kn5Node(node_class=1, name="DRIVER_BODY", children=[_quad_mesh("helmet", 0, size=0.4)]),
                    _quad_mesh("COLLIDER", 0, size=4.0),
                ],
            )
            kn5 = Kn5File(version=6, textures=[Kn5Texture("livery.png", 1, big_png)], materials=[mat], root=root)
            (car_dir / "f1_test_car.kn5").write_bytes(write_kn5_bytes(kn5))

            out_dir = root_tmp / "out_car_mod"
            rc = cli_main([
                "car", str(car_dir),
                "-o", str(out_dir),
                "--max-tex", "256",
                "--wheel", "f1_pirelli_18",
            ])
            self.assertEqual(rc, 0)

            glb_path = out_dir / "cars" / "f1_test_car.glb"
            ini_path = out_dir / "cars" / "f1_test_car.ini"
            self.assertTrue(glb_path.is_file())
            self.assertTrue(ini_path.is_file())
            self.assertTrue((out_dir / "mod.ini").is_file())

            doc, bin_chunk = _parse_glb_chunks(glb_path.read_bytes())
            node_names = {n["name"] for n in doc["nodes"]}
            self.assertIn("steering_wheel", node_names)
            self.assertIn("interior", node_names)
            self.assertIn("CHASSIS_BODY", node_names)
            self.assertNotIn("WHEEL_LF", node_names)
            self.assertNotIn("DRIVER_BODY", node_names)
            self.assertNotIn("COLLIDER", node_names)

            # Steering wheel pivot preserved in node matrix
            steer = next(n for n in doc["nodes"] if n["name"] == "steering_wheel")
            self.assertAlmostEqual(steer["matrix"][13], 0.55, places=4)
            self.assertAlmostEqual(steer["matrix"][14], 0.35, places=4)

            # Embedded PNG texture was capped to <= 256px
            img_bv = doc["bufferViews"][doc["images"][0]["bufferView"]]
            img_bytes = bin_chunk[img_bv["byteOffset"] : img_bv["byteOffset"] + img_bv["byteLength"]]
            with Image.open(io.BytesIO(img_bytes)) as im:
                self.assertLessEqual(max(im.size), 256)

            ini_text = ini_path.read_text(encoding="utf-8")
            self.assertIn("label = f1_test_car", ini_text)
            self.assertIn(f"donor = {DEFAULT_CAR_DONOR}", ini_text)
            self.assertIn("wheel = f1_pirelli_18", ini_text)
            self.assertIn("has_interior = 1", ini_text)
            self.assertIn("seat = 0.000, 0.600, -0.200", ini_text)

    def test_turbo_boost_applied_to_power_curve(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            car_dir = Path(tmp) / "F40_Turbo_Test"
            (car_dir / "data").mkdir(parents=True)
            (car_dir / "data" / "engine.ini").write_text(
                "[ENGINE_DATA]\nMINIMUM=1000\nLIMITER=7600\n"
                "[TURBO_0]\nMAX_BOOST=1.0\nWASTEGATE=0.58\nREFERENCE_RPM=3600\nGAMMA=5\n"
                "[TURBO_1]\nMAX_BOOST=1.0\nWASTEGATE=0.58\nREFERENCE_RPM=3600\nGAMMA=5\n",
                encoding="utf-8",
            )
            (car_dir / "data" / "power.lut").write_text(
                "0|0\n1800|100\n3600|200\n7000|200\n",
                encoding="utf-8",
            )
            cd = load_car_data(car_dir)
            curve = dict(cd.power_curve)
            self.assertAlmostEqual(curve[0.0], 0.0, places=4)
            # At 1800 RPM (half reference_rpm), each turbo adds (0.5**5)*1.0 = 0.03125 -> total multiplier 1.0625
            self.assertAlmostEqual(curve[1800.0], 100.0 * (1.0 + 2.0 * (0.5 ** 5)), places=4)
            # At 3600 and 7000 RPM, both turbos are wastegate-capped at 0.58 -> total multiplier 2.16
            self.assertAlmostEqual(curve[3600.0], 200.0 * 2.16, places=4)
            self.assertAlmostEqual(curve[7000.0], 200.0 * 2.16, places=4)

        # Verify no-turbo engine leaves curve untouched
        plain = [(1000.0, 150.0), (5000.0, 300.0)]
        self.assertEqual(apply_turbo_boost(plain, {"engine_data": {"limiter": "7000"}}), plain)

    def test_donor_defaults_and_aliases(self) -> None:
        self.assertEqual(DEFAULT_CAR_DONOR, "formula_gran_turismo_04")
        self.assertEqual(normalize_car_donor("formula_gt_04"), "formula_gran_turismo_04")
        self.assertEqual(normalize_car_donor("m3_gtr_race_01"), "m3_gtr_alms_01")
        self.assertEqual(normalize_car_donor("787b_91"), "_787b_91")
        self.assertEqual(normalize_car_donor("nsx_r_02"), "nsx_r_02")

    def test_track_cli_and_ai_line_end_to_end(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root_tmp = Path(tmp)
            track_dir = root_tmp / "spa_test"
            (track_dir / "ai").mkdir(parents=True)
            (track_dir / "ui").mkdir(parents=True)
            (track_dir / "ui" / "ui_track.json").write_text(
                json.dumps({"name": "Spa Test Circuit"}), encoding="utf-8"
            )

            # Synthetic 32-point closed oval fast_lane.ai (~1256m circumference)
            ai_pts: List[AiPoint] = []
            radius = 200.0
            for i in range(32):
                ang = (2.0 * math.pi * i) / 32.0
                ai_pts.append(
                    AiPoint(
                        x=math.cos(ang) * radius,
                        y=0.0,
                        z=math.sin(ang) * radius,
                        left_w=6.5,
                        right_w=6.5,
                        speed_mps=55.0,
                    )
                )
            (track_dir / "ai" / "fast_lane.ai").write_bytes(write_fast_lane_bytes(ai_pts))

            tex_png = _make_png(64, 64, (90, 90, 95, 255))
            stand_png = _make_png(64, 64, (140, 140, 150, 255))
            mat = Kn5Material(
                name="asphalt",
                shader="ksPerPixel",
                blend_mode=0,
                alpha_tested=False,
                depth_mode=0,
                textures=[Kn5TextureMapping("txDiffuse", 0, "road.png")],
            )
            mat_stand = Kn5Material(
                name="stand",
                shader="ksPerPixel",
                blend_mode=0,
                alpha_tested=False,
                depth_mode=0,
                textures=[Kn5TextureMapping("txDiffuse", 0, "stand.png")],
            )
            root = Kn5Node(
                node_class=1,
                name="TRACK_ROOT",
                children=[
                    _quad_mesh("1ROAD_01", 0, y=0.0, size=20.0),
                    _quad_mesh("1KERB_01", 0, y=0.02, size=5.0),
                    _quad_mesh("1GRASS_01", 0, y=-0.05, size=40.0),
                    _quad_mesh("1SAND_01", 0, y=-0.05, size=15.0),
                    _quad_mesh("1WALL_01", 0, y=1.0, size=10.0),
                    _quad_mesh("GRANDSTAND_01", 1, y=2.0, size=30.0),
                    Kn5Node(node_class=1, name="AC_START_0", matrix=_translation_mat4(200.0, 0.0, 0.0)),
                    Kn5Node(node_class=1, name="AC_START_1", matrix=_translation_mat4(196.0, 0.0, -8.0)),
                    # Only 1 AC_TIME gate (< 3) -> should trigger synthetic CP_* from fast_lane.ai
                    Kn5Node(node_class=1, name="AC_TIME_0_L", matrix=_translation_mat4(192.0, 0.0, 0.0)),
                    Kn5Node(node_class=1, name="AC_TIME_0_R", matrix=_translation_mat4(208.0, 0.0, 0.0)),
                ],
            )
            kn5 = Kn5File(
                version=5,
                textures=[Kn5Texture("road.png", 1, tex_png), Kn5Texture("stand.png", 1, stand_png)],
                materials=[mat, mat_stand],
                root=root,
            )
            (track_dir / "spa_test.kn5").write_bytes(write_kn5_bytes(kn5))

            out_dir = root_tmp / "out_track_mod"
            rc = cli_main(["track", str(track_dir), "-o", str(out_dir)])
            self.assertEqual(rc, 0)

            glb_path = out_dir / "courses" / "spa_test.glb"
            ini_path = out_dir / "courses" / "spa_test.ini"
            csv_path = out_dir / "courses" / "spa_test_ai.csv"
            self.assertTrue(glb_path.is_file())
            self.assertTrue(ini_path.is_file())
            self.assertTrue(csv_path.is_file())

            doc, _bin = _parse_glb_chunks(glb_path.read_bytes())
            names = [n["name"] for n in doc["nodes"]]
            self.assertIn("COL_ASPHALT_1ROAD_01", names)
            self.assertIn("COL_CURB_1KERB_01", names)
            self.assertIn("COL_GRASS_1GRASS_01", names)
            self.assertIn("COL_GRAVEL_1SAND_01", names)
            self.assertIn("WALL_1WALL_01", names)
            self.assertIn("BATCH_asphalt", names)
            self.assertIn("GRANDSTAND_01", names)
            self.assertIn("START_0", names)
            self.assertIn("START_1", names)
            cp_nodes = [n for n in names if n.startswith("CP_")]
            self.assertGreaterEqual(len(cp_nodes), 8)

            # Validate ai_line.csv contract
            csv_lines = csv_path.read_text(encoding="utf-8").splitlines()
            self.assertEqual(csv_lines[0], "x,y,z,left_w,right_w,speed_mps")
            self.assertEqual(len(csv_lines), 33)  # header + 32 points

            ini_text = ini_path.read_text(encoding="utf-8")
            self.assertIn("glb = courses/spa_test.glb", ini_text)
            self.assertIn("ai_line = courses/spa_test_ai.csv", ini_text)
            self.assertIn("name = Spa Test Circuit", ini_text)

    def test_car_inactive_cockpit_and_steer_hr_preserved(self) -> None:
        # Regression test for mods like msf_2004_red_f04 where COCKPIT_HR has active=False in KN5
        steer_dummy = Kn5Node(
            node_class=1,
            name="STEER_HR",
            active=False,
            matrix=_translation_mat4(0.0, 0.48, 0.28),
            children=[_quad_mesh("steer_wheel_mesh", -1, size=0.28)],
        )
        cockpit_dummy = Kn5Node(
            node_class=1,
            name="COCKPIT_HR",
            active=False,
            children=[_quad_mesh("cockpit_tub", -1, size=1.0), steer_dummy],
        )
        root = Kn5Node(
            node_class=1,
            name="CAR_ROOT",
            children=[_quad_mesh("BODY", -1, size=4.0), cockpit_dummy],
        )
        kn5 = Kn5File(version=5, textures=[], materials=[], root=root)
        with tempfile.TemporaryDirectory() as tmp:
            glb_path = Path(tmp) / "f2004.glb"
            rep = convert_car_kn5_to_glb(kn5, glb_path)
            self.assertTrue(rep.has_steering_wheel)
            self.assertTrue(rep.has_interior)
            doc, _ = _parse_glb_chunks(glb_path.read_bytes())
            names = {n["name"] for n in doc["nodes"]}
            self.assertIn("steering_wheel", names)
            self.assertIn("interior", names)

    def test_surfaces_ini_captures_kunos_custom_asphalt_keys(self) -> None:
        surf_ini = (
            "[SURFACE_0]\nKEY=ASPH-SPA_BLACK\nFRICTION=0.98\nIS_VALID_TRACK=1\nIS_PITLANE=0\n"
            "[SURFACE_1]\nKEY=PITSPA\nFRICTION=0.96\nIS_VALID_TRACK=1\nIS_PITLANE=1\n"
            "[SURFACE_2]\nKEY=TARMSIL_A_\nFRICTION=0.97\nIS_VALID_TRACK=1\nIS_PITLANE=0\n"
            "[SURFACE_3]\nKEY=GRS-CUT-A\nFRICTION=0.60\nIS_VALID_TRACK=0\nDIRT_ADDITIVE=0.5\n"
        )
        rules = parse_surfaces_ini_text(surf_ini)
        root = Kn5Node(
            node_class=1,
            name="ROOT",
            children=[
                _quad_mesh("01ASPH-SPA_BLACK_01", -1, y=0.0, size=20.0),
                _quad_mesh("1PITSPA_01", -1, y=0.0, size=10.0),
                _quad_mesh("05TARMSIL_A_01", -1, y=0.0, size=20.0),
                _quad_mesh("1GRS-CUT-A_01", -1, y=0.0, size=20.0),
            ],
        )
        kn5 = Kn5File(version=5, textures=[], materials=[], root=root)
        with tempfile.TemporaryDirectory() as tmp:
            glb_path = Path(tmp) / "kunos.glb"
            rep = convert_track_kn5_to_glb(kn5, glb_path, extra_col_rules=rules)
            self.assertEqual(rep.col_triangles_after, 8)
            doc, _ = _parse_glb_chunks(glb_path.read_bytes())
            names = {n["name"] for n in doc["nodes"]}
            self.assertIn("COL_ASPHALT_01ASPH-SPA_BLACK_01", names)
            self.assertIn("COL_PIT_1PITSPA_01", names)
            self.assertIn("COL_ASPHALT_05TARMSIL_A_01", names)
            self.assertIn("COL_GRASS_1GRS-CUT-A_01", names)

    def test_col_decimation_enforces_65535_vertex_ceiling(self) -> None:
        def _make_grid(nx: int, nz: int, name: str = "1ROAD_HEAVY") -> Kn5Node:
            positions: List[Tuple[float, float, float]] = []
            for iz in range(nz + 1):
                for ix in range(nx + 1):
                    # Gentle realistic crest in Y to verify smoothness is preserved
                    y = 0.5 * math.sin(ix * 0.03)
                    positions.append((float(ix), y, float(iz)))
            indices: List[int] = []
            stride = nx + 1
            for iz in range(nz):
                for ix in range(nx):
                    v0 = iz * stride + ix
                    v1 = v0 + 1
                    v2 = v0 + stride
                    v3 = v2 + 1
                    indices.extend((v0, v2, v1, v1, v2, v3))
            return Kn5Node(
                node_class=2,
                name=name,
                is_visible=False,
                is_renderable=False,
                positions=positions,
                normals=[(0.0, 1.0, 0.0)] * len(positions),
                uvs=[(0.0, 0.0)] * len(positions),
                indices=indices,
            )

        with tempfile.TemporaryDirectory() as tmp:
            # 1) 120x120 = 28,800 tris / 14,641 shared verts fits under the new 65,535 shared ceiling untouched!
            kn5_med = Kn5File(
                version=5,
                textures=[],
                materials=[],
                root=Kn5Node(node_class=1, name="ROOT", children=[_make_grid(120, 120), _quad_mesh("VIS_BUILDING", -1)]),
            )
            rep_med = convert_track_kn5_to_glb(kn5_med, Path(tmp) / "med.glb")
            self.assertFalse(rep_med.col_decimated)
            self.assertEqual(rep_med.col_triangles_after, 28800)
            self.assertLessEqual(rep_med.col_vertices_after, MAX_COL_VERTICES)

            # 2) 190x190 = 72,200 tris (> 65,535 ceiling) triggers manifold edge collapse with 0 holes!
            kn5_heavy = Kn5File(
                version=5,
                textures=[],
                materials=[],
                root=Kn5Node(node_class=1, name="ROOT", children=[_make_grid(190, 190), _quad_mesh("VIS_BUILDING", -1)]),
            )
            glb_path = Path(tmp) / "heavy.glb"
            rep = convert_track_kn5_to_glb(kn5_heavy, glb_path)
            self.assertTrue(rep.col_decimated)
            self.assertGreater(rep.col_triangles_after, 40000)
            self.assertLessEqual(rep.col_triangles_after, MAX_COL_TRIANGLES)
            self.assertLessEqual(rep.col_vertices_after, MAX_COL_VERTICES)
            self.assertTrue(any("65535" in w for w in rep.warnings))

            # Verify watertight topological coverage: sample interior points must hit COL_ASPHALT with 0 holes
            doc, bin_chunk = _parse_glb_chunks(glb_path.read_bytes())
            col_nodes = [n for n in doc["nodes"] if n["name"].startswith("COL_") and "mesh" in n]
            self.assertGreaterEqual(len(col_nodes), 1)
            tris: List[Tuple[Tuple[float, float], Tuple[float, float], Tuple[float, float]]] = []
            for cn in col_nodes:
                pr = doc["meshes"][cn["mesh"]]["primitives"][0]
                pa = doc["accessors"][pr["attributes"]["POSITION"]]
                pbv = doc["bufferViews"][pa["bufferView"]]
                poff = pbv.get("byteOffset", 0) + pa.get("byteOffset", 0)
                verts = [
                    struct.unpack_from("<3f", bin_chunk, poff + i * 12)
                    for i in range(pa["count"])
                ]
                ia = doc["accessors"][pr["indices"]]
                ibv = doc["bufferViews"][ia["bufferView"]]
                ioff = ibv.get("byteOffset", 0) + ia.get("byteOffset", 0)
                fmt = "<H" if ia["componentType"] == 5123 else "<I"
                step = 2 if ia["componentType"] == 5123 else 4
                idxs = [struct.unpack_from(fmt, bin_chunk, ioff + i * step)[0] for i in range(ia["count"])]
                for k in range(0, len(idxs), 3):
                    a, b, c = verts[idxs[k]], verts[idxs[k + 1]], verts[idxs[k + 2]]
                    tris.append(((a[0], a[2]), (b[0], b[2]), (c[0], c[2])))

            import numpy as np

            tri_arr = np.asarray(tris, dtype=np.float64)  # (T, 3, 2)
            ax, az = tri_arr[:, 0, 0], tri_arr[:, 0, 1]
            bx, bz = tri_arr[:, 1, 0], tri_arr[:, 1, 1]
            cx, cz = tri_arr[:, 2, 0], tri_arr[:, 2, 1]

            def _hit_xz(px: float, pz: float) -> bool:
                d1 = (px - bx) * (az - bz) - (ax - bx) * (pz - bz)
                d2 = (px - cx) * (bz - cz) - (bx - cx) * (pz - cz)
                d3 = (px - ax) * (cz - az) - (cx - ax) * (pz - az)
                has_neg = (d1 < -1e-4) | (d2 < -1e-4) | (d3 < -1e-4)
                has_pos = (d1 > 1e-4) | (d2 > 1e-4) | (d3 > 1e-4)
                return bool(np.any(~(has_neg & has_pos)))

            hits = 0
            total = 0
            for gx in range(5, 185, 15):
                for gz in range(5, 185, 15):
                    total += 1
                    if _hit_xz(float(gx) + 0.37, float(gz) + 0.61):
                        hits += 1
            self.assertEqual(hits, total, f"Expected 100% watertight coverage, got {hits}/{total}")

    def test_material_get_texture_strict_priority_over_kn5_order(self) -> None:
        # Regression test: txMaps listed before txDiffuse in KN5 must never hijack baseColorTexture.
        mat = Kn5Material(
            name="body_paint",
            shader="ksPerPixelMultiMap",
            blend_mode=0,
            alpha_tested=False,
            depth_mode=0,
            textures=[
                Kn5TextureMapping("txMaps", 0, "spec_maps.png"),
                Kn5TextureMapping("txDetail", 1, "detail.png"),
                Kn5TextureMapping("txDiffuse", 2, "albedo.png"),
            ],
        )
        self.assertEqual(mat.get_texture("txDiffuse", "txMaps", "txDetail"), "albedo.png")
        self.assertEqual(mat.get_texture("txDetail", "txMaps"), "detail.png")
        self.assertEqual(mat.get_texture("txNormal", "txMaps"), "spec_maps.png")

        albedo_png = _make_png(16, 16, (220, 30, 30, 255))
        maps_png = _make_png(16, 16, (40, 200, 80, 255))
        root = Kn5Node(node_class=1, name="ROOT", children=[_quad_mesh("BODY", 0)])
        kn5 = Kn5File(
            version=6,
            textures=[
                Kn5Texture("spec_maps.png", 1, maps_png),
                Kn5Texture("albedo.png", 1, albedo_png),
            ],
            materials=[mat],
            root=root,
        )
        with tempfile.TemporaryDirectory() as tmp:
            glb_path = Path(tmp) / "prio.glb"
            convert_car_kn5_to_glb(kn5, glb_path)
            doc, _ = _parse_glb_chunks(glb_path.read_bytes())
            tex_idx = doc["materials"][0]["pbrMetallicRoughness"]["baseColorTexture"]["index"]
            img_idx = doc["textures"][tex_idx]["source"]
            self.assertEqual(doc["images"][img_idx]["name"], "albedo.png")

    def test_car_cli_loads_native_lod_b_and_lod_c(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root_tmp = Path(tmp)
            car_dir = root_tmp / "gt3_lod_car"
            (car_dir / "data").mkdir(parents=True)
            (car_dir / "data" / "car.ini").write_text(
                "[INFO]\nSCREEN_NAME=GT3 LOD Test\n[BASIC]\nTOTALMASS=1250\n",
                encoding="utf-8",
            )
            livery_png = _make_png(32, 32, (200, 50, 50, 255))
            lod1_extra_png = _make_png(16, 16, (50, 50, 200, 255))
            mat_main = Kn5Material(
                name="paint",
                shader="ksPerPixelReflection",
                blend_mode=0,
                alpha_tested=False,
                depth_mode=0,
                textures=[Kn5TextureMapping("txDiffuse", 0, "livery.png")],
            )
            mat_lod1_extra = Kn5Material(
                name="lod1_mat",
                shader="ksPerPixel",
                blend_mode=0,
                alpha_tested=False,
                depth_mode=0,
                textures=[Kn5TextureMapping("txDiffuse", 0, "lod1_extra.png")],
            )

            kn5_a = Kn5File(
                version=6,
                textures=[Kn5Texture("livery.png", 1, livery_png)],
                materials=[mat_main],
                root=Kn5Node(node_class=1, name="ROOT", children=[_quad_mesh("BODY_LOD0", 0, size=4.0)]),
            )
            kn5_b = Kn5File(
                version=6,
                textures=[
                    Kn5Texture("livery.png", 1, livery_png),
                    Kn5Texture("lod1_extra.png", 1, lod1_extra_png),
                ],
                materials=[mat_main, mat_lod1_extra],
                root=Kn5Node(
                    node_class=1,
                    name="ROOT_B",
                    children=[
                        _quad_mesh("BODY_LOD1", 1, size=4.0),
                        Kn5Node(node_class=1, name="WHEEL_LF", children=[_quad_mesh("rim_b", 0, size=0.6)]),
                    ],
                ),
            )
            kn5_c = Kn5File(
                version=6,
                textures=[Kn5Texture("livery.png", 1, livery_png)],
                materials=[mat_main],
                root=Kn5Node(
                    node_class=1,
                    name="ROOT_C",
                    children=[
                        _quad_mesh("BODY_LOD2", 0, size=4.0),
                        _quad_mesh("COLLIDER", 0, size=4.0),
                    ],
                ),
            )
            (car_dir / "gt3_lod_car.kn5").write_bytes(write_kn5_bytes(kn5_a))
            (car_dir / "gt3_lod_car_lod_b.kn5").write_bytes(write_kn5_bytes(kn5_b))
            (car_dir / "gt3_lod_car_lod_c.kn5").write_bytes(write_kn5_bytes(kn5_c))

            out_dir = root_tmp / "out_lod_car"
            rc = cli_main(["car", str(car_dir), "-o", str(out_dir)])
            self.assertEqual(rc, 0)

            glb_path = out_dir / "cars" / "gt3_lod_car.glb"
            doc, _ = _parse_glb_chunks(glb_path.read_bytes())
            nodes_by_name = {n["name"]: n for n in doc["nodes"]}
            scene_root_names = {doc["nodes"][i]["name"] for i in doc["scenes"][0]["nodes"]}

            self.assertIn("lod1", scene_root_names)
            self.assertIn("lod2", scene_root_names)
            lod1_child_names = {doc["nodes"][i]["name"] for i in nodes_by_name["lod1"]["children"]}
            lod2_child_names = {doc["nodes"][i]["name"] for i in nodes_by_name["lod2"]["children"]}
            self.assertIn("BODY_LOD1", lod1_child_names)
            self.assertIn("BODY_LOD2", lod2_child_names)
            self.assertNotIn("WHEEL_LF", nodes_by_name)
            self.assertNotIn("COLLIDER", nodes_by_name)
            # Shared livery.png deduplicated across LOD0/LOD1/LOD2; only livery.png + lod1_extra.png embedded
            self.assertEqual(len(doc["images"]), 2)

    def test_cockpit_hr_skips_cockpit_lr_and_falls_back_when_empty(self) -> None:
        # When COCKPIT_HR has geometry, COCKPIT_LR must be skipped to prevent VR z-fighting.
        cockpit_hr = Kn5Node(
            node_class=1,
            name="COCKPIT_HR",
            active=False,
            children=[_quad_mesh("HI_DASH", -1, size=1.0)],
        )
        cockpit_lr = Kn5Node(
            node_class=1,
            name="COCKPIT_LR",
            active=False,
            children=[_quad_mesh("LO_DASH", -1, size=1.0)],
        )
        kn5_both = Kn5File(
            version=6,
            textures=[],
            materials=[],
            root=Kn5Node(node_class=1, name="ROOT", children=[_quad_mesh("BODY", -1), cockpit_lr, cockpit_hr]),
        )
        with tempfile.TemporaryDirectory() as tmp:
            glb_both = Path(tmp) / "both.glb"
            rep_both = convert_car_kn5_to_glb(kn5_both, glb_both)
            self.assertTrue(rep_both.has_interior)
            doc, _ = _parse_glb_chunks(glb_both.read_bytes())
            names = {n["name"] for n in doc["nodes"]}
            self.assertIn("HI_DASH", names)
            self.assertNotIn("LO_DASH", names)

            # When COCKPIT_HR is empty, fall back to COCKPIT_LR.
            empty_hr = Kn5Node(node_class=1, name="COCKPIT_HR", active=False, children=[])
            kn5_fallback = Kn5File(
                version=6,
                textures=[],
                materials=[],
                root=Kn5Node(node_class=1, name="ROOT", children=[_quad_mesh("BODY", -1), empty_hr, cockpit_lr]),
            )
            glb_fb = Path(tmp) / "fallback.glb"
            rep_fb = convert_car_kn5_to_glb(kn5_fallback, glb_fb)
            self.assertTrue(rep_fb.has_interior)
            doc_fb, _ = _parse_glb_chunks(glb_fb.read_bytes())
            names_fb = {n["name"] for n in doc_fb["nodes"]}
            self.assertIn("LO_DASH", names_fb)

    def test_track_layout_produces_distinct_default_labels(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root_tmp = Path(tmp)
            track_dir = root_tmp / "park"
            (track_dir / "ui" / "gp").mkdir(parents=True)
            (track_dir / "ui" / "short").mkdir(parents=True)
            (track_dir / "ui" / "gp" / "ui_track.json").write_text(
                json.dumps({"name": "Park GP"}), encoding="utf-8"
            )
            (track_dir / "ui" / "short" / "ui_track.json").write_text(
                json.dumps({"name": "Park Short"}), encoding="utf-8"
            )
            kn5_gp = Kn5File(
                version=5,
                textures=[],
                materials=[],
                root=Kn5Node(node_class=1, name="ROOT", children=[_quad_mesh("1ROAD_GP", -1, size=20.0)]),
            )
            kn5_short = Kn5File(
                version=5,
                textures=[],
                materials=[],
                root=Kn5Node(node_class=1, name="ROOT", children=[_quad_mesh("1ROAD_SHORT", -1, size=10.0)]),
            )
            (track_dir / "park_gp.kn5").write_bytes(write_kn5_bytes(kn5_gp))
            (track_dir / "park_short.kn5").write_bytes(write_kn5_bytes(kn5_short))
            (track_dir / "models_gp.ini").write_text("[MODEL_0]\nFILE=park_gp.kn5\n", encoding="utf-8")
            (track_dir / "models_short.ini").write_text("[MODEL_0]\nFILE=park_short.kn5\n", encoding="utf-8")

            out_dir = root_tmp / "shared_pack"
            self.assertEqual(cli_main(["track", str(track_dir), "--layout", "gp", "-o", str(out_dir)]), 0)
            self.assertEqual(cli_main(["track", str(track_dir), "--layout", "short", "-o", str(out_dir)]), 0)

            gp_glb = out_dir / "courses" / "park_gp.glb"
            gp_ini = out_dir / "courses" / "park_gp.ini"
            short_glb = out_dir / "courses" / "park_short.glb"
            short_ini = out_dir / "courses" / "park_short.ini"
            self.assertTrue(gp_glb.is_file() and gp_ini.is_file())
            self.assertTrue(short_glb.is_file() and short_ini.is_file())
            self.assertIn("label = park_gp", gp_ini.read_text(encoding="utf-8"))
            self.assertIn("name = Park GP", gp_ini.read_text(encoding="utf-8"))
            self.assertIn("label = park_short", short_ini.read_text(encoding="utf-8"))
            self.assertIn("name = Park Short", short_ini.read_text(encoding="utf-8"))

            # Explicit --label still overrides the layout-derived default.
            self.assertEqual(
                cli_main(["track", str(track_dir), "--layout", "short", "--label", "custom_park", "-o", str(out_dir)]),
                0,
            )
            self.assertTrue((out_dir / "courses" / "custom_park.glb").is_file())
            self.assertTrue((out_dir / "courses" / "custom_park.ini").is_file())

    def test_kn5_rejects_tail_encrypted_csp_mod_and_strips_nul_strings(self) -> None:
        # CSP KN5 encryption appends __AC_SHADERS_PATCH_KN5ENC_v1__ at the tail of a valid sc6969 v6 file.
        mat = Kn5Material(
            name="REDBULL_PAINT\x00\x00\x00",
            shader="ksPerPixel",
            blend_mode=0,
            alpha_tested=False,
            depth_mode=0,
        )
        kn5 = Kn5File(version=6, textures=[], materials=[mat], root=Kn5Node(node_class=1, name="ROOT\x00JUNK"))
        raw = write_kn5_bytes(kn5)

        parsed = parse_kn5_bytes(raw)
        self.assertEqual(parsed.materials[0].name, "REDBULL_PAINT")
        self.assertEqual(parsed.root.name, "ROOT")

        tail_encrypted = raw + b"__AC_SHADERS_PATCH_KN5ENC_v1__" + struct.pack("<II", 0x12345678, 1)
        with self.assertRaises(EncryptedKn5Error):
            parse_kn5_bytes(tail_encrypted)

    def test_dds_dx10_srgb_formats_decode_and_failures_warn(self) -> None:
        from tools.ac2gt4.tex_opt import decode_texture_image, optimize_texture_to_png

        # Build a valid 4x4 DX10 BC1_UNORM_SRGB (DXGI=72) DDS with solid red RGB565 (0xF800)
        hdr = bytearray(148)
        hdr[0:4] = b"DDS "
        struct.pack_into("<I", hdr, 4, 124)       # dwSize
        struct.pack_into("<I", hdr, 8, 0x1007)    # DDSD_CAPS|HEIGHT|WIDTH|PIXELFORMAT
        struct.pack_into("<II", hdr, 12, 4, 4)    # height=4, width=4
        struct.pack_into("<I", hdr, 76, 32)       # ddspf.dwSize
        struct.pack_into("<I", hdr, 80, 0x4)      # DDPF_FOURCC
        hdr[84:88] = b"DX10"
        struct.pack_into("<I", hdr, 108, 0x1000)  # DDSCAPS_TEXTURE
        struct.pack_into("<IIIII", hdr, 128, 72, 3, 0, 1, 0)  # DXGI_FORMAT_BC1_UNORM_SRGB, TEXTURE2D
        bc1_red_block = struct.pack("<HHI", 0xF800, 0xF800, 0x00000000)
        dds_bc1_srgb = bytes(hdr) + bc1_red_block

        im, err = decode_texture_image(dds_bc1_srgb, name="red_bc1_srgb.dds")
        self.assertIsNone(err)
        self.assertIsNotNone(im)
        assert im is not None
        self.assertEqual(im.size, (4, 4))
        px = im.convert("RGB").getpixel((0, 0))
        self.assertGreater(px[0], 220)
        self.assertLess(px[1], 20)
        self.assertLess(px[2], 20)

        # Build a 2x2 DX10 B8G8R8A8_UNORM_SRGB (DXGI=91) uncompressed DDS (solid blue RGBA=(20, 40, 230, 255))
        hdr2 = bytearray(hdr)
        struct.pack_into("<II", hdr2, 12, 2, 2)
        struct.pack_into("<I", hdr2, 128, 91)
        bgra_payload = bytes([230, 40, 20, 255] * 4)
        im2, err2 = decode_texture_image(bytes(hdr2) + bgra_payload, name="blue_bgra_srgb.dds")
        self.assertIsNone(err2)
        self.assertIsNotNone(im2)
        assert im2 is not None
        self.assertEqual(im2.convert("RGB").getpixel((0, 0)), (20, 40, 230))

        # Corrupt payload must NEVER fail silently: must record a warning
        warns: List[str] = []
        _png, w, h = optimize_texture_to_png(b"NOT_A_TEXTURE", name="broken.dds", warnings_out=warns)
        self.assertEqual((w, h), (1, 1))
        self.assertEqual(len(warns), 1)
        self.assertIn("broken.dds", warns[0])

    def test_car_skins_auto_selection_lods_ini_and_use_detail_compositing(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            root_tmp = Path(tmp)
            car_dir = root_tmp / "ferrari_248_test"
            (car_dir / "data").mkdir(parents=True)
            (car_dir / "data" / "car.ini").write_text(
                "[INFO]\nSCREEN_NAME=Ferrari 248 F1\n[BASIC]\nTOTALMASS=605\n", encoding="utf-8"
            )
            (car_dir / "data" / "lods.ini").write_text(
                "[LOD_0]\nFILE=f248_LOD_0.kn5\nIN=0\nOUT=15\n[LOD_1]\nFILE=f248_LOD_1.kn5\nIN=15\nOUT=100\n",
                encoding="utf-8",
            )

            # Base KN5 has gray template AO with alpha=0 (for paint) and alpha=255 (for white badge corner)
            ao_img = Image.new("RGBA", (32, 32), (240, 240, 240, 0))
            for y in range(8):
                for x in range(8):
                    ao_img.putpixel((x, y), (250, 250, 250, 255))
            ao_buf = io.BytesIO()
            ao_img.save(ao_buf, format="PNG")
            ao_bytes = ao_buf.getvalue()

            gray_template = _make_png(32, 32, (140, 140, 140, 255))
            unused_normal = _make_png(32, 32, (128, 128, 255, 255))
            unused_damage = _make_png(32, 32, (50, 50, 50, 255))

            # Material 0: direct skin override (ferrari_top -> should get _paint suffix)
            mat_direct = Kn5Material(
                name="ferrari_top",
                shader="ksPerPixelMultiMap_damage_dirt",
                blend_mode=0,
                alpha_tested=False,
                depth_mode=0,
                properties=[
                    Kn5MaterialProperty("fresnelMaxLevel", 0.4, (0, 0), (0, 0, 0), (0, 0, 0, 0)),
                    Kn5MaterialProperty("useDetail", 0.0, (0, 0), (0, 0, 0), (0, 0, 0, 0)),
                ],
                textures=[
                    Kn5TextureMapping("txDiffuse", 0, "FER_C.png"),
                    Kn5TextureMapping("txNormal", 1, "NM_C.png"),
                    Kn5TextureMapping("txDamage", 2, "DMG_C.png"),
                ],
            )
            # Material 1: useDetail=1 metallic paint (ao * metal_detail where alpha=0, white badge where alpha=255)
            mat_detail = Kn5Material(
                name="carpaint_detail",
                shader="ksPerPixelMultiMap",
                blend_mode=0,
                alpha_tested=False,
                depth_mode=0,
                properties=[
                    Kn5MaterialProperty("useDetail", 1.0, (0, 0), (0, 0, 0), (0, 0, 0, 0)),
                    Kn5MaterialProperty("detailUVMultiplier", 40.0, (0, 0), (0, 0, 0), (0, 0, 0, 0)),
                ],
                textures=[
                    Kn5TextureMapping("txDiffuse", 0, "ao_base.png"),
                    Kn5TextureMapping("txDetail", 1, "metal_detail.png"),
                ],
            )
            # Material 2: glass with bogus ksEmissive=(2,2,2) -> must NOT export emissiveFactor
            mat_glass = Kn5Material(
                name="MAT_VETRO",
                shader="ksPerPixelReflection",
                blend_mode=1,
                alpha_tested=False,
                depth_mode=0,
                properties=[
                    Kn5MaterialProperty("ksEmissive", 0.0, (0, 0), (2.0, 2.0, 2.0), (0, 0, 0, 0)),
                ],
                textures=[Kn5TextureMapping("txDiffuse", 0, "FER_C.png")],
            )
            # Material 3: brake LED with ksEmissive=(2,0,0) -> clamped to [1,0,0]
            mat_led = Kn5Material(
                name="LED_REAR_LIGHT",
                shader="ksPerPixel",
                blend_mode=0,
                alpha_tested=False,
                depth_mode=0,
                properties=[
                    Kn5MaterialProperty("ksEmissive", 0.0, (0, 0), (2.0, 0.0, 0.0), (0, 0, 0, 0)),
                ],
                textures=[],
            )

            kn5_0 = Kn5File(
                version=6,
                textures=[
                    Kn5Texture("FER_C.png", 1, gray_template),
                    Kn5Texture("ao_base.png", 1, ao_bytes),
                    Kn5Texture("metal_detail.png", 1, gray_template),
                    Kn5Texture("NM_C.png", 1, unused_normal),
                    Kn5Texture("DMG_C.png", 1, unused_damage),
                ],
                materials=[mat_direct, mat_detail, mat_glass, mat_led],
                root=Kn5Node(
                    node_class=1,
                    name="ROOT",
                    children=[
                        _quad_mesh("CHASSIS", 0),
                        _quad_mesh("SIDE_POD", 1),
                        _quad_mesh("WINDSCREEN", 2),
                        _quad_mesh("REAR_LED", 3),
                        _quad_mesh("DAMAGE_GLASS_0", 2),  # Must be stripped!
                        _quad_mesh("RIM_BLUR_LF", 0),     # Must be stripped!
                    ],
                ),
            )
            kn5_1 = Kn5File(
                version=6,
                textures=[Kn5Texture("FER_C.png", 1, gray_template)],
                materials=[mat_direct],
                root=Kn5Node(node_class=1, name="ROOT_LOD1", children=[_quad_mesh("CHASSIS_LOD1", 0)]),
            )
            (car_dir / "f248_LOD_0.kn5").write_bytes(write_kn5_bytes(kn5_0))
            (car_dir / "f248_LOD_1.kn5").write_bytes(write_kn5_bytes(kn5_1))

            # Create two skins: alphabetical first is BMW (blue), brand+default is Schumacher_Default (red)
            bmw_skin = car_dir / "skins" / "bmw_sauber"
            bmw_skin.mkdir(parents=True)
            (bmw_skin / "ui_skin.json").write_text(json.dumps({"team": "BMW Sauber"}), encoding="utf-8")
            (bmw_skin / "FER_C.png").write_bytes(_make_png(32, 32, (20, 40, 220, 255)))

            fer_skin = car_dir / "skins" / "Schumacher_Default"
            fer_skin.mkdir(parents=True)
            (fer_skin / "ui_skin.json").write_text(json.dumps({"skinname": "Default", "team": "Ferrari"}), encoding="utf-8")
            (fer_skin / "FER_C.png").write_bytes(_make_png(32, 32, (210, 20, 20, 255)))
            (fer_skin / "metal_detail.png").write_bytes(_make_png(16, 16, (200, 10, 10, 255)))

            out_dir = root_tmp / "out_f248"
            rc = cli_main(["car", str(car_dir), "-o", str(out_dir)])
            self.assertEqual(rc, 0)

            doc, bin_chunk = _parse_glb_chunks((out_dir / "cars" / "ferrari_248_test.glb").read_bytes())
            node_names = {n["name"] for n in doc["nodes"]}
            self.assertIn("lod1", node_names)
            self.assertNotIn("DAMAGE_GLASS_0", node_names)
            self.assertNotIn("RIM_BLUR_LF", node_names)

            # Unused normal/damage maps must NOT be embedded
            img_names = [im["name"] for im in doc["images"]]
            self.assertNotIn("NM_C.png", img_names)
            self.assertNotIn("DMG_C.png", img_names)

            mats_by_prefix = {m["name"]: m for m in doc["materials"]}
            self.assertIn("ferrari_top_paint", mats_by_prefix)
            self.assertIn("MAT_VETRO_glass", mats_by_prefix)
            self.assertTrue(mats_by_prefix["MAT_VETRO_glass"].get("doubleSided"))
            self.assertNotIn("emissiveFactor", mats_by_prefix["MAT_VETRO_glass"])
            self.assertEqual(mats_by_prefix["LED_REAR_LIGHT_brake"]["emissiveFactor"], [1.0, 0.0, 0.0])

            # Verify Schumacher_Default red skin was applied to FER_C.png (and exported as RGB opaque)
            fer_mat = mats_by_prefix["ferrari_top_paint"]
            fer_img_idx = doc["textures"][fer_mat["pbrMetallicRoughness"]["baseColorTexture"]["index"]]["source"]
            bv = doc["bufferViews"][doc["images"][fer_img_idx]["bufferView"]]
            with Image.open(io.BytesIO(bin_chunk[bv["byteOffset"] : bv["byteOffset"] + bv["byteLength"]])) as im:
                self.assertEqual(im.mode, "RGB")
                r, g, b = im.getpixel((16, 16))
                self.assertGreater(r, 180)
                self.assertLess(g, 40)

            # Verify useDetail composited metal_detail red on alpha=0 paint AND kept alpha=255 badge white!
            det_mat = mats_by_prefix["carpaint_detail"]
            det_img_idx = doc["textures"][det_mat["pbrMetallicRoughness"]["baseColorTexture"]["index"]]["source"]
            bv2 = doc["bufferViews"][doc["images"][det_img_idx]["bufferView"]]
            with Image.open(io.BytesIO(bin_chunk[bv2["byteOffset"] : bv2["byteOffset"] + bv2["byteLength"]])) as im2:
                self.assertEqual(im2.mode, "RGB")
                pr, pg, pb = im2.getpixel((20, 20))  # paint area (alpha=0)
                self.assertGreater(pr, 150)
                self.assertLess(pg, 25)
                br, bg, bb = im2.getpixel((2, 2))    # badge area (alpha=255)
                self.assertGreater(br, 230)
                self.assertGreater(bg, 230)
                self.assertGreater(bb, 230)

            # Explicit --skin bmw_sauber overrides auto-selection
            out_bmw = root_tmp / "out_bmw"
            self.assertEqual(cli_main(["car", str(car_dir), "-o", str(out_bmw), "--skin", "bmw_sauber"]), 0)
            doc_b, bin_b = _parse_glb_chunks((out_bmw / "cars" / "ferrari_248_test.glb").read_bytes())
            fer_b = next(m for m in doc_b["materials"] if m["name"] == "ferrari_top_paint")
            idx_b = doc_b["textures"][fer_b["pbrMetallicRoughness"]["baseColorTexture"]["index"]]["source"]
            bvb = doc_b["bufferViews"][doc_b["images"][idx_b]["bufferView"]]
            with Image.open(io.BytesIO(bin_b[bvb["byteOffset"] : bvb["byteOffset"] + bvb["byteLength"]])) as imb:
                r, g, b = imb.getpixel((16, 16))
                self.assertGreater(b, 180)
                self.assertLess(r, 40)

    def test_track_batching_compaction_winding_walls_sky_lod_and_alpha_props(self) -> None:
        # Construct a mesh with 5000 vertices where only 4 are referenced (compaction test)
        bloated_positions = [(float(i), 0.0, 0.0) for i in range(5000)]
        bloated_positions[0] = (-5.0, 0.0, -5.0)
        bloated_positions[1] = (5.0, 0.0, -5.0)
        bloated_positions[2] = (5.0, 0.0, 5.0)
        bloated_positions[3] = (-5.0, 0.0, 5.0)
        bloated_mesh = Kn5Node(
            node_class=2,
            name="BLOATED_WALL_VIS",
            material_id=0,
            positions=bloated_positions,
            normals=[(0.0, 1.0, 0.0)] * 5000,
            uvs=[(0.0, 0.0)] * 5000,
            indices=[0, 1, 2, 0, 2, 3],
        )
        # Mirrored parent dummy (det = -1) to test world-space winding flip
        mirror_mat = (
            -1.0, 0.0, 0.0, 0.0,
            0.0, 1.0, 0.0, 0.0,
            0.0, 0.0, 1.0, 0.0,
            10.0, 0.0, 0.0, 1.0,
        )
        mirrored_dummy = Kn5Node(node_class=1, name="MIRROR", matrix=mirror_mat, children=[_quad_mesh("MIRROR_QUAD", 0)])
        distant_lod = _quad_mesh("DISTANT_LOD_DUP", 0)
        distant_lod.lod_in = 120.0

        # Duplicate material across multi-KN5 should deduplicate with material 0
        mat0 = Kn5Material(name="road_mat", shader="ksPerPixel", blend_mode=0, alpha_tested=False, depth_mode=0,
                           textures=[Kn5TextureMapping("txDiffuse", 0, "road.png")])
        mat0_dup = Kn5Material(name="road_mat_dup", shader="ksPerPixel", blend_mode=0, alpha_tested=False, depth_mode=0,
                               textures=[Kn5TextureMapping("txDiffuse", 0, "road.png")])
        mat_blend = Kn5Material(
            name="groove_mat", shader="ksPerPixelAlpha", blend_mode=1, alpha_tested=False, depth_mode=0,
            properties=[Kn5MaterialProperty("alpha", 0.4, (0, 0), (0, 0, 0), (0, 0, 0, 0))],
            textures=[Kn5TextureMapping("txDiffuse", 0, "fence.png")],
        )
        mat_mask = Kn5Material(
            name="tree_mat", shader="ksTree", blend_mode=0, alpha_tested=True, depth_mode=0,
            properties=[Kn5MaterialProperty("ksAlphaRef", 0.35, (0, 0), (0, 0, 0), (0, 0, 0, 0))],
            textures=[Kn5TextureMapping("txDiffuse", 0, "fence.png")],
        )

        # Two nearby BLEND nodes (same 160m cell) and one far BLEND node (400m away)
        b_near1 = Kn5Node(node_class=1, name="B1", matrix=_translation_mat4(10.0, 0.0, 10.0), children=[_quad_mesh("FENCE_1", 2)])
        b_near2 = Kn5Node(node_class=1, name="B2", matrix=_translation_mat4(25.0, 0.0, 10.0), children=[_quad_mesh("FENCE_2", 2)])
        b_far = Kn5Node(node_class=1, name="B3", matrix=_translation_mat4(400.0, 0.0, 0.0), children=[_quad_mesh("FENCE_FAR", 2)])

        root = Kn5Node(
            node_class=1,
            name="ROOT",
            children=[
                bloated_mesh,
                mirrored_dummy,
                _quad_mesh("1ROAD_A", 1),  # uses mat0_dup -> merges with mat0!
                distant_lod,               # lod_in=120 -> skipped!
                b_near1,
                b_near2,
                b_far,
                _quad_mesh("TREE_CARD", 3),
                _quad_mesh("SKY_DOME", 0),
                _quad_mesh("1WALL_A", 0),
                _quad_mesh("1WALL_B", 0),
            ],
        )
        kn5 = Kn5File(
            version=5,
            textures=[
                Kn5Texture("road.png", 1, _make_png(16, 16, (80, 80, 80, 255))),
                Kn5Texture("fence.png", 1, _make_png(16, 16, (200, 200, 200, 128))),
                Kn5Texture("unused_nm.png", 1, _make_png(16, 16, (128, 128, 255, 255))),
            ],
            materials=[mat0, mat0_dup, mat_blend, mat_mask],
            root=root,
        )
        with tempfile.TemporaryDirectory() as tmp:
            glb_path = Path(tmp) / "batched_track.glb"
            rep = convert_track_kn5_to_glb(kn5, glb_path)
            self.assertGreaterEqual(rep.vertices_compacted, 4996)
            self.assertGreater(rep.batched_nodes_before, rep.batched_nodes_after)
            # 4 opaque nodes + 2 walls share deduplicated mat0 -> 1 BATCH_road_mat; 3 blend nodes -> 2 spatial chunks; 1 tree -> 4 total!
            self.assertEqual(rep.batched_nodes_after, 4)

            doc, bin_chunk = _parse_glb_chunks(glb_path.read_bytes())
            names = [n["name"] for n in doc["nodes"]]
            self.assertIn("SKY_DOME", names)
            self.assertIn("WALL_TRACK", names)
            self.assertNotIn("DISTANT_LOD_DUP", names)
            # Unused normal map pruned; road.png + fence.png embedded (2 images)
            self.assertEqual(len(doc["images"]), 2)
            # Duplicate road_mat_dup collapsed into road_mat (3 unique materials total)
            self.assertEqual(len(doc["materials"]), 3)

            # Check alpha property on BLEND material and ksAlphaRef + doubleSided on ksTree MASK material
            m_blend = next(m for m in doc["materials"] if m["name"] == "groove_mat")
            self.assertAlmostEqual(m_blend["pbrMetallicRoughness"]["baseColorFactor"][3], 0.4, places=3)
            m_tree = next(m for m in doc["materials"] if m["name"] == "tree_mat")
            self.assertEqual(m_tree["alphaMode"], "MASK")
            self.assertAlmostEqual(m_tree["alphaCutoff"], 0.35, places=3)
            self.assertTrue(m_tree.get("doubleSided"))

            # Verify WALL_TRACK has POSITION only (no NORMAL or TEXCOORD_0)
            wall_node = next(n for n in doc["nodes"] if n["name"] == "WALL_TRACK")
            wall_attrs = doc["meshes"][wall_node["mesh"]]["primitives"][0]["attributes"]
            self.assertIn("POSITION", wall_attrs)
            self.assertNotIn("NORMAL", wall_attrs)
            self.assertNotIn("TEXCOORD_0", wall_attrs)

            # Verify mirrored triangle winding was flipped so all normals point consistently (+Y cross product)
            batch_node = next(n for n in doc["nodes"] if n["name"] == "BATCH_road_mat")
            bpr = doc["meshes"][batch_node["mesh"]]["primitives"][0]
            pa = doc["accessors"][bpr["attributes"]["POSITION"]]
            pbv = doc["bufferViews"][pa["bufferView"]]
            poff = pbv.get("byteOffset", 0)
            verts = [struct.unpack_from("<3f", bin_chunk, poff + i * 12) for i in range(pa["count"])]
            ia = doc["accessors"][bpr["indices"]]
            ibv = doc["bufferViews"][ia["bufferView"]]
            ioff = ibv.get("byteOffset", 0)
            fmt = "<H" if ia["componentType"] == 5123 else "<I"
            step = 2 if ia["componentType"] == 5123 else 4
            idxs = [struct.unpack_from(fmt, bin_chunk, ioff + i * step)[0] for i in range(ia["count"])]
            # 5 quads * 2 tris = 10 tris (bloated + mirror + 1ROAD_A + 1WALL_A + 1WALL_B; distant_lod skipped, SKY separate)
            self.assertEqual(len(idxs), 30)
            # Every triangle in our +Y quads must have consistent cross-product Y sign (no inverted mirrored face)
            signs = set()
            for t in range(0, len(idxs), 3):
                a, b, c = verts[idxs[t]], verts[idxs[t + 1]], verts[idxs[t + 2]]
                uy, uz = b[1] - a[1], b[2] - a[2]
                ux = b[0] - a[0]
                vx, vy, vz = c[0] - a[0], c[1] - a[1], c[2] - a[2]
                ny = uz * vx - ux * vz
                signs.add(1 if ny > 0 else -1)
            self.assertEqual(len(signs), 1)

    def test_use_detail_downscale_preserves_zero_alpha_rgb_and_decal_glass_auto_alpha(self) -> None:
        # Regression 1: Pillow RGBA.resize() premultiplies RGB by alpha=0 and zeroes the image unless
        # RGB and alpha mask are resized separately. Test 64x64 AO (alpha=0) downscaled to 32x32!
        ao_64 = _make_png(64, 64, (240, 240, 240, 0))
        det_64 = _make_png(64, 64, (40, 120, 220, 255))

        # Regression 2: Decal with blend=0, AT=False and transparent background promoted to MASK;
        # Glass with blend=0, AT=False and translucent alpha promoted to BLEND.
        decal_im = Image.new("RGBA", (32, 32), (0, 0, 0, 0))
        for y in range(8, 24):
            for x in range(8, 24):
                decal_im.putpixel((x, y), (255, 255, 0, 255))
        dbuf = io.BytesIO()
        decal_im.save(dbuf, format="PNG")
        glass_png = _make_png(16, 16, (60, 70, 75, 110))

        mat_paint = Kn5Material(
            name="r26_paint",
            shader="ksPerPixelMultiMap",
            blend_mode=0,
            alpha_tested=False,
            depth_mode=0,
            properties=[
                Kn5MaterialProperty("useDetail", 1.0, (0, 0), (0, 0, 0), (0, 0, 0, 0)),
                Kn5MaterialProperty("detailUVMultiplier", 1.0, (0, 0), (0, 0, 0), (0, 0, 0, 0)),
            ],
            textures=[
                Kn5TextureMapping("txDiffuse", 0, "ao.png"),
                Kn5TextureMapping("txDetail", 1, "livery_det.png"),
            ],
        )
        mat_decal = Kn5Material(
            name="add_decal",
            shader="ksPerPixel",
            blend_mode=0,
            alpha_tested=False,
            depth_mode=0,
            textures=[Kn5TextureMapping("txDiffuse", 0, "add_decal_da.png")],
        )
        mat_glass = Kn5Material(
            name="Glass",
            shader="ksPerPixelReflection",
            blend_mode=0,
            alpha_tested=False,
            depth_mode=0,
            textures=[Kn5TextureMapping("txDiffuse", 0, "glass.png")],
        )
        kn5 = Kn5File(
            version=6,
            textures=[
                Kn5Texture("ao.png", 1, ao_64),
                Kn5Texture("livery_det.png", 1, det_64),
                Kn5Texture("add_decal_da.png", 1, dbuf.getvalue()),
                Kn5Texture("glass.png", 1, glass_png),
            ],
            materials=[mat_paint, mat_decal, mat_glass],
            root=Kn5Node(
                node_class=1,
                name="ROOT",
                children=[
                    _quad_mesh("BODY", 0),
                    _quad_mesh("DECAL_OVERLAY", 1),
                    _quad_mesh("VISOR", 2),
                ],
            ),
        )
        with tempfile.TemporaryDirectory() as tmp:
            glb_path = Path(tmp) / "r26_reg.glb"
            convert_car_kn5_to_glb(kn5, glb_path, max_tex_dim=32)
            doc, bin_chunk = _parse_glb_chunks(glb_path.read_bytes())
            mats = {m["name"]: m for m in doc["materials"]}

            # Downscaled 64->32 AO*detail must stay blue (NOT wiped to 0,0,0!)
            p_tex = mats["r26_paint"]["pbrMetallicRoughness"]["baseColorTexture"]["index"]
            p_img = doc["images"][doc["textures"][p_tex]["source"]]
            pbv = doc["bufferViews"][p_img["bufferView"]]
            with Image.open(io.BytesIO(bin_chunk[pbv["byteOffset"] : pbv["byteOffset"] + pbv["byteLength"]])) as im:
                self.assertEqual(im.size, (32, 32))
                r, g, b = im.convert("RGB").getpixel((16, 16))
                self.assertGreater(b, 180, f"Zero-alpha AO downscale got wiped: {(r, g, b)}")
                self.assertGreater(g, 90)

            self.assertEqual(mats["add_decal"].get("alphaMode"), "MASK")
            self.assertTrue(mats["add_decal"].get("doubleSided"))
            self.assertEqual(mats["Glass"].get("alphaMode"), "BLEND")
            self.assertTrue(mats["Glass"].get("doubleSided"))

    def test_car_thumbnail_extraction_maker_inference_and_smart_donor(self) -> None:
        from tools.ac2gt4.acd_parser import CarData

        # Maker inference when ui_car.json brand is missing
        self.assertEqual(infer_car_brand("", "Alfa Giulietta TCR", "t78_alfa_giulietta_tcr"), "Alfa Romeo")
        self.assertEqual(infer_car_brand("", "i30 N TCR", "t78_i30n_tcr19"), "Hyundai")
        self.assertEqual(infer_car_brand("", "VW Golf TCR", "t78_vw_golf_tcr"), "Volkswagen")
        self.assertEqual(infer_car_brand("", "Cupra TCR", "t78_cupra_tcr"), "SEAT")
        self.assertEqual(infer_car_brand("Mercedes", "AMG GT3", "trr_gt3_mercedes_amg_gt3_evo"), "Mercedes-Benz")

        # Smart donor selection never puts formula_gran_turismo_04 on closed GT3/street/TCR/WRC cars
        self.assertEqual(select_car_donor(CarData(folder_name="bmw_m4_gt3_acc", drive_type="FR")), "m3_gtr_alms_01")
        self.assertEqual(select_car_donor(CarData(folder_name="ste_r8_v10_coupe_20", drive_type="AWD")), "rs6_avant_02")
        self.assertEqual(select_car_donor(CarData(folder_name="tp_mclaren_f1gtr_longtail", name="McLaren F1 GTR", drive_type="MR")), "mclaren_f1_gtr_long_97")
        self.assertEqual(select_car_donor(CarData(folder_name="t78_audi_rs3_lms", drive_type="FF")), "gathers_civic_98")
        self.assertEqual(select_car_donor(CarData(folder_name="rw_toyota_yaris_2017_wrc", drive_type="AWD")), "impreza_wrc_03")
        self.assertEqual(select_car_donor(CarData(folder_name="ferrari_248f1", drive_type="MR")), "formula_gran_turismo_04")
        self.assertEqual(select_car_donor(CarData(folder_name="lotus_49", name="Lotus 49", drive_type="MR")), "formula_gran_turismo_04")

        # End-to-end thumbnail center-crop (16:9 -> 5:3 250x150 PNG) + fallback skin preview + [dealer]
        with tempfile.TemporaryDirectory() as tmp:
            root_tmp = Path(tmp)
            car_dir = root_tmp / "bmw_m4_gt3_acc"
            (car_dir / "data").mkdir(parents=True)
            (car_dir / "data" / "car.ini").write_text("[INFO]\nSCREEN_NAME=BMW M4 GT3\n[BASIC]\nTOTALMASS=1300\n", encoding="utf-8")
            (car_dir / "data" / "drivetrain.ini").write_text("[TRACTION]\nTYPE=RWD\n[GEARS]\nCOUNT=6\nGEAR_1=3.0\nFINAL=3.5\n", encoding="utf-8")
            kn5 = Kn5File(
                version=6,
                textures=[Kn5Texture("body.png", 1, _make_png(16, 16, (100, 100, 100, 255)))],
                materials=[Kn5Material("paint", "ksPerPixel", 0, False, 0, textures=[Kn5TextureMapping("txDiffuse", 0, "body.png")])],
                root=Kn5Node(node_class=1, name="ROOT", children=[_quad_mesh("BODY", 0)]),
            )
            (car_dir / "bmw_m4_gt3_acc.kn5").write_bytes(write_kn5_bytes(kn5))

            # Chosen skin (default) has no preview; second skin has a 16:9 preview.jpg -> fallback must pick it!
            s1 = car_dir / "skins" / "00_default"
            s1.mkdir(parents=True)
            (s1 / "body.png").write_bytes(_make_png(16, 16, (200, 20, 20, 255)))

            s2 = car_dir / "skins" / "01_alt"
            s2.mkdir(parents=True)
            # 16:9 image (640x360): green center strip, red side margins (center-crop must keep green center!)
            prev_im = Image.new("RGB", (640, 360), (220, 20, 20))
            for y in range(360):
                for x in range(100, 540):
                    prev_im.putpixel((x, y), (30, 200, 40))
            prev_im.save(s2 / "preview.jpg", format="JPEG", quality=95)

            out_dir = root_tmp / "out_m4"
            rc = cli_main(["car", str(car_dir), "-o", str(out_dir)])
            self.assertEqual(rc, 0)

            thumb_path = out_dir / "cars" / "bmw_m4_gt3_acc_thumb.png"
            self.assertTrue(thumb_path.is_file())
            with Image.open(thumb_path) as tim:
                self.assertEqual(tim.size, (250, 150))
                self.assertEqual(tim.mode, "RGB")
                r, g, b = tim.getpixel((125, 75))
                self.assertGreater(g, 170)
                self.assertLess(r, 60)

            ini_text = (out_dir / "cars" / "bmw_m4_gt3_acc.ini").read_text(encoding="utf-8")
            self.assertIn("donor = m3_gtr_alms_01", ini_text)
            self.assertIn("maker = BMW", ini_text)
            self.assertIn("[dealer]", ini_text)
            self.assertIn("thumb = cars/bmw_m4_gt3_acc_thumb.png", ini_text)
            self.assertIn("picture = cars/bmw_m4_gt3_acc_thumb.png", ini_text)

    def test_car_wheel_recentering_body_dims_and_exact_tire_radius(self) -> None:
        # 1) Tire size formatter accepts aspect >= 5 and tenths of an inch, keeping R within <= 1.5 mm
        def _parse_r(size_str: str) -> float:
            w_s, rest = size_str.split("/")
            a_s, d_s = rest.split("R")
            w_mm, a_pct, d_in = int(w_s), int(a_s), float(d_s)
            self.assertEqual(w_mm % 5, 0)
            self.assertEqual(a_pct % 5, 0)
            self.assertGreaterEqual(a_pct, 5)
            self.assertLessEqual(a_pct, 100)
            di = int(round(d_in * 10))
            self.assertGreaterEqual(di, 100)
            self.assertLessEqual(di, 255)
            return (d_in * 0.0254) * 0.5 + (w_mm / 1000.0) * (a_pct / 100.0)

        for w_m, r_m, rim_m in (
            (0.305, 0.340, 0.315),   # GTR Rocket Bunny huge visual rim -> needs aspect < 20 & decimal rim
            (0.315, 0.355, 0.305),   # Audi RS6 GT huge visual rim
            (0.305, 0.360, 0.2286),  # F1 18-inch
            (0.245, 0.320, 0.2286),  # TCR 18-inch
        ):
            sz = _format_tire_size(w_m, r_m, rim_m)
            self.assertIsNotNone(sz)
            assert sz is not None
            actual_r = _parse_r(sz)
            self.assertLessEqual(abs(actual_r - r_m), 0.0015, f"{sz} gave R={actual_r:.4f} vs target {r_m:.4f}")

        # 2) Build a 3D car with 4 offset wheels: wheelbase=2.80m centered at Z=+0.35m, ground at Y=-0.12m
        def _box_mesh(name: str, x0: float, x1: float, y0: float, y1: float, z0: float, z1: float) -> Kn5Node:
            pts = [
                (x0, y0, z0), (x1, y0, z0), (x1, y1, z0), (x0, y1, z0),
                (x0, y0, z1), (x1, y0, z1), (x1, y1, z1), (x0, y1, z1),
            ]
            idxs = [
                0, 1, 2, 0, 2, 3,  4, 6, 5, 4, 7, 6,
                0, 4, 5, 0, 5, 1,  3, 2, 6, 3, 6, 7,
                0, 3, 7, 0, 7, 4,  1, 5, 6, 1, 6, 2,
            ]
            return Kn5Node(
                node_class=2, name=name, material_id=-1,
                positions=pts, normals=[(0.0, 1.0, 0.0)] * 8, uvs=[(0.0, 0.0)] * 8, indices=idxs,
            )

        z_mid = 0.35
        y_gnd = -0.12
        r_wh = 0.33
        zf, zr = z_mid + 1.40, z_mid - 1.40  # wheelbase = 2.80 m
        xf, xr = 0.81, 0.83                  # front_track = 1.62 m, rear_track = 1.66 m

        def _wheel_node(name: str, cx: float, cz: float) -> Kn5Node:
            return Kn5Node(
                node_class=1,
                name=name,
                children=[_box_mesh(f"{name}_mesh", cx - 0.14, cx + 0.14, y_gnd, y_gnd + 2 * r_wh, cz - r_wh, cz + r_wh)],
            )

        body_box = _box_mesh("CHASSIS", -0.95, 0.95, y_gnd + 0.08, y_gnd + 1.32, z_mid - 2.25, z_mid + 2.25)
        steer = Kn5Node(
            node_class=1,
            name="STEER_HR",
            matrix=_translation_mat4(0.35, y_gnd + 0.72, z_mid + 0.25),
            children=[_quad_mesh("steer_rim", -1, size=0.28)],
        )
        cockpit = Kn5Node(
            node_class=1,
            name="COCKPIT_HR",
            children=[_quad_mesh("dash", -1, y=y_gnd + 0.65, size=0.5), steer],
        )
        root = Kn5Node(
            node_class=1,
            name="ROOT",
            children=[
                body_box,
                cockpit,
                _wheel_node("WHEEL_LF", +xf, zf),
                _wheel_node("WHEEL_RF", -xf, zf),
                _wheel_node("WHEEL_LR", +xr, zr),
                _wheel_node("WHEEL_RR", -xr, zr),
            ],
        )
        kn5 = Kn5File(version=6, textures=[], materials=[], root=root)
        kn5_lod1 = Kn5File(
            version=6, textures=[], materials=[],
            root=Kn5Node(node_class=1, name="ROOT_LOD1", children=[_box_mesh("LOD1_BODY", -0.95, 0.95, y_gnd + 0.08, y_gnd + 1.32, z_mid - 2.25, z_mid + 2.25)]),
        )

        with tempfile.TemporaryDirectory() as tmp:
            root_tmp = Path(tmp)
            car_dir = root_tmp / "gt3_offset_test"
            (car_dir / "data").mkdir(parents=True)
            (car_dir / "data" / "car.ini").write_text(
                f"[INFO]\nSCREEN_NAME=Offset GT3\n[BASIC]\nTOTALMASS=1260\n"
                f"[GRAPHICS]\nDRIVEREYES=0.35,{y_gnd + 0.98:.3f},{z_mid - 0.15:.3f}\n",
                encoding="utf-8",
            )
            (car_dir / "data" / "suspensions.ini").write_text(
                "[BASIC]\nWHEELBASE=2.800\nCG_LOCATION=0.47\n[FRONT]\nTRACK=1.62\n[REAR]\nTRACK=1.66\n",
                encoding="utf-8",
            )
            (car_dir / "gt3_offset_test.kn5").write_bytes(write_kn5_bytes(kn5))
            (car_dir / "gt3_offset_test_lod_b.kn5").write_bytes(write_kn5_bytes(kn5_lod1))

            out_dir = root_tmp / "out_gt3"
            rc = cli_main(["car", str(car_dir), "-o", str(out_dir)])
            self.assertEqual(rc, 0)

            doc, _ = _parse_glb_chunks((out_dir / "cars" / "gt3_offset_test.glb").read_bytes())
            nodes_by_name = {n["name"]: n for n in doc["nodes"]}
            # Steering wheel & body & lod1 must all be shifted by (0, +0.12, -0.35)
            steer_m = nodes_by_name["steering_wheel"]["matrix"]
            self.assertAlmostEqual(steer_m[13], 0.72, places=3)
            self.assertAlmostEqual(steer_m[14], 0.25, places=3)
            body_m = nodes_by_name["CHASSIS"]["matrix"]
            self.assertAlmostEqual(body_m[13], 0.12, places=3)
            self.assertAlmostEqual(body_m[14], -0.35, places=3)
            lod1_child = doc["nodes"][nodes_by_name["lod1"]["children"][0]]
            self.assertAlmostEqual(lod1_child["matrix"][13], 0.12, places=3)
            self.assertAlmostEqual(lod1_child["matrix"][14], -0.35, places=3)

            ini_text = (out_dir / "cars" / "gt3_offset_test.ini").read_text(encoding="utf-8")
            self.assertIn("wheelbase_mm = 2800", ini_text)
            self.assertIn("front_track_mm = 1620", ini_text)
            self.assertIn("rear_track_mm = 1660", ini_text)
            self.assertIn("front_weight_pct = 47", ini_text)
            self.assertIn("length_mm = 4500", ini_text)
            self.assertIn("width_mm = 1900", ini_text)
            self.assertIn("height_mm = 1320", ini_text)
            self.assertIn("ride_height_mm = 80", ini_text)
            # Seat shifted by (0, +0.12, -0.35) -> (0.350, 0.980, -0.150)
            self.assertIn("seat = 0.350, 0.980, -0.150", ini_text)

    def test_car_cockpit_strip_belts_lr_vetri_and_seat_clearance(self) -> None:
        from tools.ac2gt4.acd_parser import CarData

        def _vertical_quad_z(name: str, z: float, x0: float, x1: float, y0: float, y1: float, mat_id: int = 0) -> Kn5Node:
            return Kn5Node(
                node_class=2, name=name, material_id=mat_id,
                positions=[(x0, y0, z), (x1, y0, z), (x1, y1, z), (x0, y1, z)],
                normals=[(0.0, 0.0, 1.0)] * 4,
                uvs=[(0.0, 0.0), (1.0, 0.0), (1.0, 1.0), (0.0, 1.0)],
                indices=[0, 1, 2, 0, 2, 3],
            )

        mat_opaque = Kn5Material("carbon", "ksPerPixel", 0, False, 0)
        mat_vetri = Kn5Material("VETRI_EXT", "ksPerPixelReflection", 1, False, 0)

        # Backrest at z = -0.23 (only 0.03 m behind seat at z = -0.20!)
        # Nose/cowling wall at z = +0.80 covering y in [0.50, 0.72] (blocks seat at y = 0.67!)
        cockpit_hr = Kn5Node(
            node_class=1,
            name="COCKPIT_HR",
            children=[
                _vertical_quad_z("SEAT_BACK", z=-0.23, x0=-0.3, x1=0.3, y0=0.3, y1=1.0, mat_id=0),
                _quad_mesh("CINTURE_ON_0", 0, y=0.6, size=0.3),
                _quad_mesh("GEO_CINTURE_ON_1", 0, y=0.6, size=0.3),
                _quad_mesh("BELT_ON_L", 0, y=0.6, size=0.3),
            ],
        )
        root = Kn5Node(
            node_class=1,
            name="ROOT",
            children=[
                _vertical_quad_z("NOSE_CONE", z=0.80, x0=-0.25, x1=0.25, y0=0.50, y1=0.72, mat_id=0),
                _quad_mesh("WINDSCREEN_VETRI", 1, y=1.0, size=1.0),
                _quad_mesh("ALFA_CPITPARTS_LR_SUB0", 0, y=0.5, size=0.5),
                cockpit_hr,
            ],
        )
        kn5 = Kn5File(version=6, textures=[], materials=[mat_opaque, mat_vetri], root=root)
        cd = CarData(folder_name="f1_cockpit_test", driver_eyes=(0.0, 0.67, -0.20))

        with tempfile.TemporaryDirectory() as tmp:
            glb_path = Path(tmp) / "cockpit.glb"
            rep = convert_car_kn5_to_glb(kn5, glb_path, car_data=cd)
            doc, _ = _parse_glb_chunks(glb_path.read_bytes())
            names = {n["name"] for n in doc["nodes"]}

            # Floating belts and duplicate CPITPARTS_LR stripped
            self.assertNotIn("CINTURE_ON_0", names)
            self.assertNotIn("GEO_CINTURE_ON_1", names)
            self.assertNotIn("BELT_ON_L", names)
            self.assertNotIn("ALFA_CPITPARTS_LR_SUB0", names)

            # "vetri" recognized as glass + doubleSided
            vetri_mat = next(m for m in doc["materials"] if m["name"].startswith("VETRI_EXT"))
            self.assertTrue(vetri_mat["name"].endswith("_glass"))
            self.assertTrue(vetri_mat.get("doubleSided"))

            # Seat automatically nudged forward (>= 0.18 m from backrest at z=-0.23 -> z >= -0.05)
            # AND lifted above nose at y=0.72 -> y > 0.72!
            self.assertIsNotNone(rep.car_geometry)
            assert rep.car_geometry is not None and rep.car_geometry.adjusted_seat is not None
            sx, sy, sz = rep.car_geometry.adjusted_seat
            self.assertGreaterEqual(sz - (-0.23), 0.179, f"Expected >= 0.18m backrest clearance, got z={sz}")
            self.assertGreater(sy, 0.72, f"Expected seat lifted above nose y=0.72, got y={sy}")

    def test_track_no_grass_bridges_wall_collider_pruning_and_multilayer_bake(self) -> None:
        # 1) Road strip along X in [0..40], Z in [-6..+6] at y=0.0,
        #    with a bridging COL_GRASS triangle spanning across Z=-10..+10 at y=+0.25 (ABOVE asphalt!)
        #    and a valid off-track COL_GRASS quad at Z=[+12..+24] at y=-0.02.
        road = Kn5Node(
            node_class=2, name="1ROAD_MAIN", material_id=0,
            positions=[(0.0, 0.0, -6.0), (40.0, 0.0, -6.0), (40.0, 0.0, 6.0), (0.0, 0.0, 6.0)],
            normals=[(0.0, 1.0, 0.0)] * 4, uvs=[(0.0, 0.0), (1.0, 0.0), (1.0, 1.0), (0.0, 1.0)],
            indices=[0, 2, 1, 0, 3, 2],
        )
        grass_bridge = Kn5Node(
            node_class=2, name="1GRASS_BRIDGE", material_id=-1, is_visible=False, is_renderable=False,
            positions=[(5.0, 0.25, -10.0), (35.0, 0.25, -10.0), (20.0, 0.25, 10.0)],
            normals=[(0.0, 1.0, 0.0)] * 3, uvs=[(0.0, 0.0)] * 3,
            indices=[0, 2, 1],
        )
        grass_safe = Kn5Node(
            node_class=2, name="1GRASS_SIDE", material_id=-1, is_visible=False, is_renderable=False,
            positions=[(0.0, -0.02, 12.0), (40.0, -0.02, 12.0), (40.0, -0.02, 24.0), (0.0, -0.02, 24.0)],
            normals=[(0.0, 1.0, 0.0)] * 4, uvs=[(0.0, 0.0)] * 4,
            indices=[0, 2, 1, 0, 3, 2],
        )

        # 2) ksMultilayer_fresnel_nm material: flat gray txDiffuse, split R/G txMask, textured txDetailR & txDetailG
        diff_im = Image.new("RGB", (64, 64), (160, 160, 160))
        mask_im = Image.new("RGBA", (64, 64), (255, 0, 0, 0))
        for y in range(64):
            for x in range(32, 64):
                mask_im.putpixel((x, y), (0, 255, 0, 0))
        det_r_im = Image.new("RGB", (32, 32), (220, 40, 40))
        det_g_im = Image.new("RGB", (32, 32), (40, 220, 40))
        for y in range(32):
            for x in range(32):
                if (x + y) % 2 == 0:
                    det_r_im.putpixel((x, y), (140, 20, 20))
                    det_g_im.putpixel((x, y), (20, 140, 20))

        def _im_bytes(im: Image.Image) -> bytes:
            b = io.BytesIO()
            im.save(b, format="PNG")
            return b.getvalue()

        mat_ml = Kn5Material(
            name="ROADA",
            shader="ksMultilayer_fresnel_nm",
            blend_mode=0,
            alpha_tested=False,
            depth_mode=0,
            properties=[
                Kn5MaterialProperty("multR", 2.0, (0, 0), (0, 0, 0), (0, 0, 0, 0)),
                Kn5MaterialProperty("multG", 2.0, (0, 0), (0, 0, 0), (0, 0, 0, 0)),
                Kn5MaterialProperty("magicMult", 1.5, (0, 0), (0, 0, 0), (0, 0, 0, 0)),
            ],
            textures=[
                Kn5TextureMapping("txDiffuse", 0, "road_macro.png"),
                Kn5TextureMapping("txMask", 1, "road_mask.png"),
                Kn5TextureMapping("txDetailR", 2, "det_r.png"),
                Kn5TextureMapping("txDetailG", 3, "det_g.png"),
            ],
        )
        mat_bb = Kn5Material(name="bbGrass_mat", shader="ksGrass", blend_mode=0, alpha_tested=True, depth_mode=0)
        mat_plain = Kn5Material(name="props", shader="ksPerPixel", blend_mode=0, alpha_tested=False, depth_mode=0)

        # 3) Dedicated wall collider (6 tris) vs heavy visual wall (should prefer dedicated collider!)
        ded_wall = Kn5Node(
            node_class=2, name="1WALL_COLLIDER_00", is_visible=False, is_renderable=False,
            positions=[(float(i), 0.0, 8.0) for i in range(8)] + [(float(i), 1.0, 8.0) for i in range(8)],
            normals=[(0.0, 0.0, -1.0)] * 16, uvs=[(0.0, 0.0)] * 16,
            indices=[0, 1, 9, 0, 9, 8,  1, 2, 10, 1, 10, 9,  2, 3, 11, 2, 11, 10],
        )
        vis_wall = _quad_mesh("1WALL_TYRES_VIS", 2, y=0.5, size=10.0)

        # 4) Scenery clutter to prune + ext_config HIDE mesh
        kslayer4 = Kn5Node(node_class=1, name="KSLAYER4", children=[_quad_mesh("TINY_CONE", 2, size=1.0)])
        hide_pats = parse_ext_config_hide_patterns(
            "[MODEL_REPLACEMENT_0]\nHIDE = DUP_SIGN_*\n"
            "[MESH_ADJUSTMENT_0]\nMESHES = OLD_POLE\nIS_ACTIVE = 0\n"
        )
        root = Kn5Node(
            node_class=1,
            name="ROOT",
            children=[
                road,
                grass_bridge,
                grass_safe,
                ded_wall,
                vis_wall,
                kslayer4,
                _quad_mesh("GRASS_CARDS", 1, size=2.0),
                _quad_mesh("heli_red_SUB0", 2, y=50.0, size=5.0),
                _quad_mesh("MB_Sprinter_2014", 2, size=4.0),
                _quad_mesh("DUP_SIGN_01", 2, size=2.0),
                _quad_mesh("OLD_POLE", 2, size=1.0),
                _quad_mesh("MAIN_GRANDSTAND", 2, y=3.0, size=15.0),
            ],
        )
        kn5 = Kn5File(
            version=5,
            textures=[
                Kn5Texture("road_macro.png", 1, _im_bytes(diff_im)),
                Kn5Texture("road_mask.png", 1, _im_bytes(mask_im)),
                Kn5Texture("det_r.png", 1, _im_bytes(det_r_im)),
                Kn5Texture("det_g.png", 1, _im_bytes(det_g_im)),
            ],
            materials=[mat_ml, mat_bb, mat_plain],
            root=root,
        )

        with tempfile.TemporaryDirectory() as tmp:
            glb_pruned = Path(tmp) / "track_pruned.glb"
            rep = convert_track_kn5_to_glb(kn5, glb_pruned, prune_scenery=True, hidden_mesh_patterns=hide_pats)
            doc, bin_chunk = _parse_glb_chunks(glb_pruned.read_bytes())
            names = {n["name"] for n in doc["nodes"]}

            # Grass bridge over asphalt removed (only 2 safe grass tris survive, not 3!)
            self.assertEqual(rep.col_triangles_after, 4)  # 2 road + 2 safe grass
            self.assertIn("COL_ASPHALT", names)
            self.assertIn("COL_GRASS", names)

            # Dedicated wall collider chosen over visual wall
            self.assertIn("WALL_1WALL_COLLIDER_00", names)

            # Pruned clutter & ext_config HIDE removed; grandstand kept
            self.assertGreaterEqual(rep.scenery_nodes_pruned, 6)
            for gone in ("TINY_CONE", "GRASS_CARDS", "heli_red_SUB0", "MB_Sprinter_2014", "DUP_SIGN_01", "OLD_POLE"):
                self.assertNotIn(gone, names)

            # ksMultilayer_fresnel_nm baked distinct red-left vs green-right textured grain!
            ml_mat = next(m for m in doc["materials"] if m["name"] == "ROADA")
            ml_tex = ml_mat["pbrMetallicRoughness"]["baseColorTexture"]["index"]
            ml_img = doc["images"][doc["textures"][ml_tex]["source"]]
            self.assertTrue(ml_img["name"].endswith("__ml.png"))
            bv = doc["bufferViews"][ml_img["bufferView"]]
            with Image.open(io.BytesIO(bin_chunk[bv["byteOffset"] : bv["byteOffset"] + bv["byteLength"]])) as im:
                left_px = im.getpixel((10, 10))
                right_px = im.getpixel((50, 10))
                self.assertGreater(left_px[0], left_px[1] + 50, f"Left half should be red-tinted: {left_px}")
                self.assertGreater(right_px[1], right_px[0] + 50, f"Right half should be green-tinted: {right_px}")

            # With --no-prune-scenery (prune_scenery=False), clutter is kept (ext_config HIDE still respected)
            glb_full = Path(tmp) / "track_full.glb"
            rep_full = convert_track_kn5_to_glb(kn5, glb_full, prune_scenery=False, hidden_mesh_patterns=hide_pats)
            self.assertEqual(rep_full.scenery_nodes_pruned, 2)  # only the 2 ext_config HIDE meshes


if __name__ == "__main__":
    unittest.main()
