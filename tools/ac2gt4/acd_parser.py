"""Unpacker for Assetto Corsa data.acd archives and data/ car folders."""

from __future__ import annotations

import json
import math
import struct
from dataclasses import dataclass, field
from pathlib import Path
from typing import Dict, List, Optional, Tuple


class AcdError(Exception):
    """Raised when data.acd or data/ cannot be parsed."""


def _c_div(a: int, b: int) -> int:
    """C-style integer division truncating toward zero."""
    if b == 0:
        return 0
    return int(a / b)


def _c_mod(a: int, b: int) -> int:
    """C-style remainder matching C % operator."""
    if b == 0:
        return 0
    return a - _c_div(a, b) * b


def derive_acd_key(folder_name: str) -> str:
    """Derive the 8-octet Assetto Corsa data.acd key from the car folder name."""
    b = folder_name.lower().encode("latin-1", errors="ignore")
    n = len(b)
    if n == 0:
        raise AcdError("Cannot derive ACD key from empty folder name")

    # Octet 1
    k1 = sum(b) & 0xFF

    # Octet 2
    v = 0
    for i in range(0, n - 1, 2):
        v = (v * b[i]) - b[i + 1]
    k2 = v & 0xFF

    # Octet 3
    v = 0
    for i in range(1, n - 3, 3):
        v = _c_div(v * b[i], b[i + 1] + 0x1B) + (-0x1B - b[i - 1])
    k3 = v & 0xFF

    # Octet 4
    v = 0x1683
    for i in range(1, n):
        v -= b[i]
    k4 = v & 0xFF

    # Octet 5
    v = 0x42
    for i in range(1, n - 4, 4):
        v = (b[i] + 0x0F) * v * (b[i - 1] + 0x0F) + 0x16
    k5 = v & 0xFF

    # Octet 6
    v = 0x65
    for i in range(0, n - 2, 2):
        v -= b[i]
    k6 = v & 0xFF

    # Octet 7
    v = 0xAB
    for i in range(0, n - 2, 2):
        v = _c_mod(v, b[i]) if b[i] else v
    k7 = v & 0xFF

    # Octet 8
    v = 0xAB
    for i in range(0, n - 1):
        v = (_c_div(v, b[i]) if b[i] else v) + b[i + 1]
    k8 = v & 0xFF

    return f"{k1}-{k2}-{k3}-{k4}-{k5}-{k6}-{k7}-{k8}"


def unpack_acd_bytes(raw: bytes, folder_name: str) -> Dict[str, bytes]:
    """Unpack a binary data.acd buffer into {filename: bytes}."""
    key_str = derive_acd_key(folder_name)
    key = key_str.encode("ascii")
    key_len = len(key)

    pos = 0
    size = len(raw)
    if size >= 8:
        first_i32 = struct.unpack_from("<i", raw, 0)[0]
        if first_i32 == -1111:
            pos = 8

    files: Dict[str, bytes] = {}
    while pos + 4 <= size:
        name_len = struct.unpack_from("<i", raw, pos)[0]
        pos += 4
        if name_len <= 0 or name_len > 1024 or pos + name_len + 4 > size:
            raise AcdError(f"Corrupt data.acd entry header at offset {pos - 4}")
        name = raw[pos : pos + name_len].decode("utf-8", errors="replace")
        pos += name_len

        data_len = struct.unpack_from("<i", raw, pos)[0]
        pos += 4
        if data_len < 0 or pos + data_len * 4 > size:
            raise AcdError(f"Corrupt data.acd payload length {data_len} for '{name}'")

        out = bytearray(data_len)
        for i in range(data_len):
            packed_val = struct.unpack_from("<i", raw, pos + i * 4)[0]
            out[i] = (packed_val - key[i % key_len]) & 0xFF
        pos += data_len * 4
        files[name.lower()] = bytes(out)

    return files


def pack_acd_bytes(files: Dict[str, bytes], folder_name: str) -> bytes:
    """Pack {filename: bytes} into Assetto Corsa data.acd format (used by tests)."""
    key = derive_acd_key(folder_name).encode("ascii")
    key_len = len(key)
    out = bytearray()
    out.extend(struct.pack("<ii", -1111, 0))
    for name, payload in files.items():
        name_b = name.encode("utf-8")
        out.extend(struct.pack("<i", len(name_b)))
        out.extend(name_b)
        out.extend(struct.pack("<i", len(payload)))
        for i, byte_val in enumerate(payload):
            out.extend(struct.pack("<i", (byte_val + key[i % key_len]) & 0xFF))
    return bytes(out)


def parse_ac_ini(text: str) -> Dict[str, Dict[str, str]]:
    """Parse an Assetto Corsa .ini file (case-insensitive sections and keys)."""
    sections: Dict[str, Dict[str, str]] = {}
    cur = ""
    for raw_line in text.splitlines():
        line = raw_line.strip()
        if not line or line.startswith(";") or line.startswith("#") or line.startswith("//"):
            continue
        if line.startswith("[") and "]" in line:
            cur = line[1 : line.index("]")].strip().lower()
            sections.setdefault(cur, {})
            continue
        if "=" not in line:
            continue
        k, v = line.split("=", 1)
        # Strip inline comments (; or //)
        for marker in (";", "//"):
            if marker in v:
                v = v.split(marker, 1)[0]
        sections.setdefault(cur, {})[k.strip().lower()] = v.strip()
    return sections


def parse_lut(text: str) -> List[Tuple[float, float]]:
    """Parse an Assetto Corsa .lut file (x|y pairs)."""
    points: List[Tuple[float, float]] = []
    for raw_line in text.splitlines():
        line = raw_line.split(";", 1)[0].split("//", 1)[0].strip()
        if not line or "|" not in line:
            continue
        parts = line.split("|", 1)
        try:
            points.append((float(parts[0].strip()), float(parts[1].strip())))
        except ValueError:
            continue
    return points


def _float(sec: Dict[str, str], key: str, default: Optional[float] = None) -> Optional[float]:
    val = sec.get(key)
    if val is None:
        return default
    try:
        return float(val.split(",")[0].strip())
    except ValueError:
        return default


def _vec3(sec: Dict[str, str], key: str) -> Optional[Tuple[float, float, float]]:
    val = sec.get(key)
    if not val:
        return None
    parts = [p.strip() for p in val.split(",")]
    if len(parts) < 3:
        return None
    try:
        return (float(parts[0]), float(parts[1]), float(parts[2]))
    except ValueError:
        return None


@dataclass
class CarData:
    folder_name: str
    name: str = ""
    brand: str = ""
    year: Optional[int] = None
    description: str = ""
    weight_kg: Optional[float] = None
    inertia: Optional[Tuple[float, float, float]] = None
    drive_type: str = "MR"  # FR, FF, AWD, MR, RR
    gears: List[float] = field(default_factory=list)
    final_drive: Optional[float] = None
    reverse_gear: Optional[float] = None
    idle_rpm: Optional[float] = None
    max_rpm: Optional[float] = None
    power_curve: List[Tuple[float, float]] = field(default_factory=list)  # (rpm, torque_Nm)
    front_tire: Optional[str] = None  # e.g. "245/40R18"
    rear_tire: Optional[str] = None
    cd: Optional[float] = None
    driver_eyes: Optional[Tuple[float, float, float]] = None
    raw_files: Dict[str, str] = field(default_factory=dict)


def _format_tire_size(width_m: Optional[float], radius_m: Optional[float], rim_radius_m: Optional[float]) -> Optional[str]:
    """Convert AC tyre dimensions (meters) to GT4 mod_cars.cpp format (width/aspect in multiples of 5)."""
    if not width_m or not radius_m or not rim_radius_m:
        return None
    width_mm = int(round((width_m * 1000.0) / 5.0)) * 5
    width_mm = max(100, min(1275, width_mm))
    sidewall_m = max(0.02, radius_m - rim_radius_m)
    aspect_raw = (sidewall_m / width_m) * 100.0
    aspect = int(round(aspect_raw / 5.0)) * 5
    aspect = max(20, min(85, aspect))
    rim_in = round((rim_radius_m * 2.0) / 0.0254)
    rim_in = max(10, min(25, rim_in))
    return f"{width_mm}/{aspect}R{rim_in}"


def apply_turbo_boost(
    power_curve: List[Tuple[float, float]],
    engine_ini: Dict[str, Dict[str, str]],
) -> List[Tuple[float, float]]:
    """Apply AC [TURBO_0..N] boost multipliers to the naturally aspirated power.lut curve.

    Assetto Corsa computes each turbo stage at a given RPM as:
        boost_i(rpm) = ((rpm / REFERENCE_RPM) ** GAMMA) * MAX_BOOST
        if WASTEGATE > 0: boost_i = min(boost_i, WASTEGATE)
    and multiplies base torque by (1.0 + sum(boost_i)).
    """
    if not power_curve or not engine_ini:
        return power_curve

    turbos: List[Tuple[float, float, float, float]] = []
    for sec_name, sec in engine_ini.items():
        if not sec_name.startswith("turbo_"):
            continue
        suffix = sec_name[6:]
        if not suffix.isdigit():
            continue
        max_boost = _float(sec, "max_boost", 0.0) or 0.0
        wastegate = _float(sec, "wastegate", 0.0) or 0.0
        ref_rpm = _float(sec, "reference_rpm", 0.0) or 0.0
        gamma = _float(sec, "gamma", 1.0)
        if gamma is None:
            gamma = 1.0
        if max_boost > 0.0 and ref_rpm > 0.0:
            turbos.append((max_boost, wastegate, ref_rpm, gamma))

    if not turbos:
        return power_curve

    boosted: List[Tuple[float, float]] = []
    for rpm, torque in power_curve:
        total_boost = 0.0
        if rpm > 0.0:
            for max_boost, wastegate, ref_rpm, gamma in turbos:
                ratio = rpm / ref_rpm
                try:
                    b = max_boost * (ratio ** gamma)
                except OverflowError:
                    b = wastegate if wastegate > 0.0 else max_boost
                cap = wastegate if wastegate > 0.0 else max_boost
                if b > cap:
                    b = cap
                if b > 0.0:
                    total_boost += b
        boosted.append((rpm, torque * (1.0 + total_boost)))
    return boosted


def load_car_data(car_dir: Path | str) -> CarData:
    """Load Assetto Corsa car physics/metadata from data/ or data.acd + ui/ui_car.json."""
    root = Path(car_dir)
    folder_name = root.name
    raw_bytes: Dict[str, bytes] = {}

    data_folder = root / "data"
    acd_file = root / "data.acd"
    if data_folder.is_dir():
        for p in data_folder.iterdir():
            if p.is_file():
                raw_bytes[p.name.lower()] = p.read_bytes()
    elif acd_file.is_file():
        raw_bytes = unpack_acd_bytes(acd_file.read_bytes(), folder_name)

    raw_text: Dict[str, str] = {
        k: v.decode("utf-8", errors="replace") for k, v in raw_bytes.items()
    }
    cd = CarData(folder_name=folder_name, raw_files=raw_text)

    # ui/ui_car.json (optional metadata)
    ui_json = root / "ui" / "ui_car.json"
    if ui_json.is_file():
        try:
            meta = json.loads(ui_json.read_text(encoding="utf-8", errors="replace"))
            cd.name = str(meta.get("name") or "").strip()
            cd.brand = str(meta.get("brand") or "").strip()
            if meta.get("year"):
                try:
                    cd.year = int(meta["year"])
                except (ValueError, TypeError):
                    pass
            cd.description = str(meta.get("description") or "").strip()
        except json.JSONDecodeError:
            pass

    # car.ini
    if "car.ini" in raw_text:
        ini = parse_ac_ini(raw_text["car.ini"])
        if not cd.name:
            cd.name = ini.get("info", {}).get("screen_name", "") or ini.get("header", {}).get("screen_name", "")
        basic = ini.get("basic", {})
        cd.weight_kg = _float(basic, "totalmass")
        cd.inertia = _vec3(basic, "inertia")
        gfx = ini.get("graphics", {})
        eyes = _vec3(gfx, "drivereyes")
        if eyes:
            cd.driver_eyes = eyes

    # cameras.ini / driver3d.ini fallback for seat position
    if cd.driver_eyes is None and "driver3d.ini" in raw_text:
        d3d = parse_ac_ini(raw_text["driver3d.ini"])
        eyes = _vec3(d3d.get("model", {}), "position")
        if eyes:
            cd.driver_eyes = eyes
    if cd.driver_eyes is None and "cameras.ini" in raw_text:
        cams = parse_ac_ini(raw_text["cameras.ini"])
        eyes = _vec3(cams.get("camera_0", {}), "position")
        if eyes:
            cd.driver_eyes = eyes

    # engine.ini & power.lut
    eini: Dict[str, Dict[str, str]] = {}
    if "engine.ini" in raw_text:
        eini = parse_ac_ini(raw_text["engine.ini"])
        ed = eini.get("engine_data", {})
        cd.idle_rpm = _float(ed, "minimum")
        cd.max_rpm = _float(ed, "limiter")

    if "power.lut" in raw_text:
        base_curve = parse_lut(raw_text["power.lut"])
        cd.power_curve = apply_turbo_boost(base_curve, eini)

    # drivetrain.ini
    if "drivetrain.ini" in raw_text:
        dini = parse_ac_ini(raw_text["drivetrain.ini"])
        traction = dini.get("traction", {}).get("type", "").upper()
        if traction in ("FWD", "FF"):
            cd.drive_type = "FF"
        elif traction in ("AWD", "AWD2", "4WD"):
            cd.drive_type = "AWD"
        elif traction in ("RWD",):
            cg_loc = None
            if "suspensions.ini" in raw_text:
                sini = parse_ac_ini(raw_text["suspensions.ini"])
                cg_loc = _float(sini.get("basic", {}), "cg_location")
            if cg_loc is not None and 0.05 < cg_loc < 0.47:
                cd.drive_type = "MR"
            elif any(tok in folder_name.lower() for tok in ("f1", "formula", "f200", "248f1", "r26", "458", "720s", "r8", "huayra", "zonda")):
                cd.drive_type = "MR"
            else:
                cd.drive_type = "FR"

        gears_sec = dini.get("gears", {})
        count = int(_float(gears_sec, "count", 0) or 0)
        cd.gears = []
        for idx in range(1, min(count, 11) + 1):
            ratio = _float(gears_sec, f"gear_{idx}")
            if ratio and ratio > 0:
                cd.gears.append(ratio)
        cd.final_drive = _float(gears_sec, "final")
        rev = _float(gears_sec, "gear_r")
        if rev is not None:
            cd.reverse_gear = abs(rev)

    # tyres.ini
    if "tyres.ini" in raw_text:
        tini = parse_ac_ini(raw_text["tyres.ini"])
        front = tini.get("front", {})
        rear = tini.get("rear", {})
        cd.front_tire = _format_tire_size(
            _float(front, "width"),
            _float(front, "radius"),
            _float(front, "rim_radius"),
        )
        cd.rear_tire = _format_tire_size(
            _float(rear, "width"),
            _float(rear, "radius"),
            _float(rear, "rim_radius"),
        )

    # aero.ini (prefer WING_0 body CD_GAIN * LUT_AOA_CD(0) when LUT exists, else raw CD_GAIN)
    if "aero.ini" in raw_text:
        aini = parse_ac_ini(raw_text["aero.ini"])
        w0 = aini.get("wing_0", {})
        cd_gain = _float(w0, "cd_gain")
        if cd_gain is not None:
            lut_name = w0.get("lut_aoa_cd", "").strip().lower()
            cd_val = cd_gain
            if lut_name and lut_name in raw_text:
                pts = parse_lut(raw_text[lut_name])
                if pts:
                    # Pick value closest to 0 degrees AoA
                    _, base_cd = min(pts, key=lambda pair: abs(pair[0]))
                    cd_val = cd_gain * base_cd
            if 0.1 <= cd_val <= 2.5:
                cd.cd = cd_val

    if not cd.name:
        cd.name = folder_name.replace("_", " ").title()

    return cd
