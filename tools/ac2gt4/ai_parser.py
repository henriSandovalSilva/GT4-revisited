"""Parser for Assetto Corsa fast_lane.ai -> GT4 Revisited ai_line.csv + synthetic CP_* gates."""

from __future__ import annotations

import math
import struct
from dataclasses import dataclass
from pathlib import Path
from typing import List, Optional, Sequence, Tuple


class AiLineError(Exception):
    """Raised when fast_lane.ai cannot be parsed."""


@dataclass
class AiPoint:
    x: float
    y: float
    z: float
    left_w: float
    right_w: float
    speed_mps: float
    dist: float = 0.0


@dataclass
class SyntheticCheckpoint:
    index: int
    middle: Tuple[float, float, float]
    right_axis: Tuple[float, float, float]  # unit vector in XZ
    half_width: float


def _finite_pos(val: float, default: float, hi: float = 100.0) -> float:
    if not math.isfinite(val) or val <= 0.05 or val > hi:
        return default
    return val


def parse_fast_lane_bytes(data: bytes) -> List[AiPoint]:
    """Parse Assetto Corsa binary fast_lane.ai (v7) into AiPoint list."""
    if len(data) < 16:
        raise AiLineError("fast_lane.ai too small (< 16 bytes)")

    header_ver, detail_count, _u1, _u2 = struct.unpack_from("<4i", data, 0)
    if detail_count < 3 or detail_count > 1_000_000:
        raise AiLineError(f"Invalid fast_lane.ai point count: {detail_count} (header v{header_ver})")

    pos = 16
    ideal_bytes = detail_count * 20
    if pos + ideal_bytes > len(data):
        raise AiLineError(f"Truncated fast_lane.ai ideal line (need {pos + ideal_bytes}, got {len(data)})")

    ideal: List[Tuple[float, float, float, float]] = []
    for i in range(detail_count):
        x, y, z, dist, _pid = struct.unpack_from("<4fi", data, pos + i * 20)
        ideal.append((x, y, z, dist))
    pos += ideal_bytes

    extras: List[Tuple[float, float, float]] = []  # (left_w, right_w, speed_mps)
    if pos + 4 <= len(data):
        extra_count = struct.unpack_from("<i", data, pos)[0]
        pos += 4
        if 0 < extra_count <= detail_count and pos + extra_count * 72 <= len(data):
            for i in range(extra_count):
                floats = struct.unpack_from("<18f", data, pos + i * 72)
                speed = floats[1] if math.isfinite(floats[1]) and 0.0 <= floats[1] <= 150.0 else 0.0
                wall_left = _finite_pos(floats[6], 3.5, 80.0)
                wall_right = _finite_pos(floats[7], 3.5, 80.0)
                extras.append((wall_left, wall_right, speed))

    points: List[AiPoint] = []
    for i, (x, y, z, dist) in enumerate(ideal):
        if i < len(extras):
            lw, rw, spd = extras[i]
        else:
            lw, rw, spd = 3.5, 3.5, 0.0
        points.append(AiPoint(x=x, y=y, z=z, left_w=lw, right_w=rw, speed_mps=spd, dist=dist))

    # Avoid duplicating the first point at the end (< 0.5m) per GT4 ai_line.csv contract
    if len(points) >= 2:
        dx = points[-1].x - points[0].x
        dy = points[-1].y - points[0].y
        dz = points[-1].z - points[0].z
        if math.sqrt(dx * dx + dy * dy + dz * dz) < 0.5:
            points.pop()

    return points


def parse_fast_lane(path: Path | str) -> List[AiPoint]:
    """Parse fast_lane.ai from disk."""
    return parse_fast_lane_bytes(Path(path).read_bytes())


def write_fast_lane_bytes(points: Sequence[AiPoint]) -> bytes:
    """Serialize AiPoint list into AC v7 fast_lane.ai binary format (used by tests)."""
    n = len(points)
    out = bytearray()
    out.extend(struct.pack("<4i", 7, n, 0, 0))
    cum = 0.0
    for i, p in enumerate(points):
        if i > 0:
            prev = points[i - 1]
            cum += math.sqrt((p.x - prev.x) ** 2 + (p.y - prev.y) ** 2 + (p.z - prev.z) ** 2)
        out.extend(struct.pack("<4fi", p.x, p.y, p.z, cum, i))
    out.extend(struct.pack("<i", n))
    for p in points:
        f18 = [0.0] * 18
        f18[1] = p.speed_mps
        f18[6] = p.left_w
        f18[7] = p.right_w
        out.extend(struct.pack("<18f", *f18))
    return bytes(out)


def write_ai_line_csv(points: Sequence[AiPoint], out_path: Path | str) -> int:
    """Export AiPoint sequence to GT4 Revisited ai_line.csv contract.

    Contract (from @wave4-tracks-ai):
      - UTF-8, LF
      - Header: x,y,z,left_w,right_w,speed_mps
      - Coordinates: glTF 2.0 / Runway (+Y up, meters, same frame as .glb)
      - Forward lap order without duplicating first point at end.
    """
    if len(points) < 8:
        raise AiLineError(f"AI line requires at least 8 points (got {len(points)})")

    lines = ["x,y,z,left_w,right_w,speed_mps"]
    for p in points:
        lines.append(f"{p.x:.4f},{p.y:.4f},{p.z:.4f},{p.left_w:.2f},{p.right_w:.2f},{p.speed_mps:.2f}")
    Path(out_path).write_text("\n".join(lines) + "\n", encoding="utf-8", newline="\n")
    return len(points)


def generate_checkpoints_from_ai_line(
    points: Sequence[AiPoint],
    target_spacing_m: float = 60.0,
    min_checkpoints: int = 8,
    max_checkpoints: int = 128,
) -> List[SyntheticCheckpoint]:
    """Sample CP_0..N gates along the AI spline when a track has < 3 AC_TIME_* markers.

    Guarantees continuous RoadGround::course_distance around curves with generous half_width.
    """
    n = len(points)
    if n < 3:
        return []

    # Compute cumulative arc lengths around the closed loop
    cum = [0.0] * (n + 1)
    for i in range(n):
        a = points[i]
        b = points[(i + 1) % n]
        cum[i + 1] = cum[i] + math.sqrt((b.x - a.x) ** 2 + (b.y - a.y) ** 2 + (b.z - a.z) ** 2)
    total_len = cum[n]
    if total_len < 1.0:
        return []

    count = max(min_checkpoints, min(max_checkpoints, int(round(total_len / max(10.0, target_spacing_m)))))
    count = min(count, n)

    checkpoints: List[SyntheticCheckpoint] = []
    step = total_len / float(count)
    idx = 0
    for cp_i in range(count):
        target_d = cp_i * step
        while idx + 1 < n and cum[idx + 1] < target_d:
            idx += 1
        cur = points[idx]
        nxt = points[(idx + 1) % n]
        fx = nxt.x - cur.x
        fz = nxt.z - cur.z
        fl = math.hypot(fx, fz)
        if fl < 1e-5:
            fx, fz = 0.0, 1.0
        else:
            fx /= fl
            fz /= fl
        # Right axis perpendicular to forward in XZ: up(0,1,0) x forward(fx,0,fz) = (fz, 0, -fx)
        rx, rz = -fz, fx
        half_w = max(25.0, max(cur.left_w, cur.right_w) + 8.0)
        checkpoints.append(
            SyntheticCheckpoint(
                index=cp_i,
                middle=(cur.x, cur.y, cur.z),
                right_axis=(rx, 0.0, rz),
                half_width=half_w,
            )
        )
    return checkpoints
