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
from tools.ac2gt4.acd_parser import apply_turbo_boost, load_car_data, pack_acd_bytes, unpack_acd_bytes
from tools.ac2gt4.ini_gen import DEFAULT_CAR_DONOR, normalize_car_donor
from tools.ac2gt4.ai_parser import (
    AiPoint,
    generate_checkpoints_from_ai_line,
    parse_fast_lane_bytes,
    write_ai_line_csv,
    write_fast_lane_bytes,
)
from tools.ac2gt4.glb_writer import (
    MAX_COL_VERTICES,
    convert_car_kn5_to_glb,
    convert_track_kn5_to_glb,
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
            mat = Kn5Material(
                name="asphalt",
                shader="ksPerPixel",
                blend_mode=0,
                alpha_tested=False,
                depth_mode=0,
                textures=[Kn5TextureMapping("txDiffuse", 0, "road.png")],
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
                    _quad_mesh("GRANDSTAND_01", 0, y=2.0, size=30.0),
                    Kn5Node(node_class=1, name="AC_START_0", matrix=_translation_mat4(200.0, 0.0, 0.0)),
                    Kn5Node(node_class=1, name="AC_START_1", matrix=_translation_mat4(196.0, 0.0, -8.0)),
                    # Only 1 AC_TIME gate (< 3) -> should trigger synthetic CP_* from fast_lane.ai
                    Kn5Node(node_class=1, name="AC_TIME_0_L", matrix=_translation_mat4(192.0, 0.0, 0.0)),
                    Kn5Node(node_class=1, name="AC_TIME_0_R", matrix=_translation_mat4(208.0, 0.0, 0.0)),
                ],
            )
            kn5 = Kn5File(version=5, textures=[Kn5Texture("road.png", 1, tex_png)], materials=[mat], root=root)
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
            self.assertIn("VIS_1ROAD_01", names)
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
        # Build a continuous 120x120 flat road grid = 28,800 non-degenerate triangles (> 21,845 ceiling)
        nx, nz = 120, 120
        positions: List[Tuple[float, float, float]] = []
        for iz in range(nz + 1):
            for ix in range(nx + 1):
                positions.append((float(ix), 0.0, float(iz)))
        indices: List[int] = []
        stride = nx + 1
        for iz in range(nz):
            for ix in range(nx):
                v0 = iz * stride + ix
                v1 = v0 + 1
                v2 = v0 + stride
                v3 = v2 + 1
                indices.extend((v0, v2, v1, v1, v2, v3))

        heavy_road = Kn5Node(
            node_class=2,
            name="1ROAD_HEAVY",
            is_visible=False,
            is_renderable=False,
            positions=positions,
            normals=[(0.0, 1.0, 0.0)] * len(positions),
            uvs=[(0.0, 0.0)] * len(positions),
            indices=indices,
        )
        root = Kn5Node(
            node_class=1,
            name="ROOT",
            children=[heavy_road, _quad_mesh("VIS_BUILDING", -1)],
        )
        kn5 = Kn5File(version=5, textures=[], materials=[], root=root)
        with tempfile.TemporaryDirectory() as tmp:
            glb_path = Path(tmp) / "heavy.glb"
            rep = convert_track_kn5_to_glb(kn5, glb_path)
            self.assertTrue(rep.col_decimated)
            self.assertGreater(rep.col_triangles_after, 1000)
            self.assertLessEqual(rep.col_triangles_after * 3, MAX_COL_VERTICES)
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

            def _hit_xz(px: float, pz: float) -> bool:
                for (ax, az), (bx, bz), (cx, cz) in tris:
                    d1 = (px - bx) * (az - bz) - (ax - bx) * (pz - bz)
                    d2 = (px - cx) * (bz - cz) - (bx - cx) * (pz - cz)
                    d3 = (px - ax) * (cz - az) - (cx - ax) * (pz - az)
                    has_neg = (d1 < -1e-4) or (d2 < -1e-4) or (d3 < -1e-4)
                    has_pos = (d1 > 1e-4) or (d2 > 1e-4) or (d3 > 1e-4)
                    if not (has_neg and has_pos):
                        return True
                return False

            hits = 0
            total = 0
            for gx in range(5, 116, 10):
                for gz in range(5, 116, 10):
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


if __name__ == "__main__":
    unittest.main()
