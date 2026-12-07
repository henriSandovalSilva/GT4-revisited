#!/usr/bin/env python3
"""Offline GGX pre-filtered IBL cubemap probe generator (KTX2 ASTC 4x4, 6 faces, 7 mips).

Generates three physically-inspired sky/track environment cubemaps compatible 1:1 with
gt3r's Wave 11 cubemap KTX2 parser (`engine/gt3r/src/formats/ktx2.cpp`, `faceCount == 6`):
  - `probe_noon.ktx2`         : Clear midday sky + crisp horizon + neutral tarmac bounce
  - `probe_golden_hour.ktx2`  : Warm golden-hour sunset + amber horizon glow + low sun lobe
  - `probe_overcast.ktx2`     : Classic Spa-Francorchamps overcast cloud deck + damp slate bounce

Format details:
  - 128x128 per face, 6 faces (+X, -X, +Y, -Y, +Z, -Z in standard Vulkan/KTX2 order)
  - 7 GGX pre-filtered mip levels (128, 64, 32, 16, 8, 4, 2) mapped from roughness 0.0 -> 1.0
  - Clean ASTC 4x4 UNORM (vkFormat=157) or SRGB (vkFormat=158), zero RGBM encoding artifacts
  - Uses PyTorch CUDA on Colab GPUs when available, with a deterministic NumPy CPU fallback

Examples:
    # Generate all 3 probes on Colab GPU with astcenc
    python tools/remaster_colab/bake_ibl_probes.py -o assets/probes

    # Generate with sRGB ASTC format and higher GGX sample count
    python tools/remaster_colab/bake_ibl_probes.py -o assets/probes --srgb --samples 256
"""

from __future__ import annotations

import argparse
from dataclasses import dataclass
import math
from pathlib import Path
import struct
import sys
from typing import Sequence

import numpy as np
from PIL import Image

TOOL_DIR = Path(__file__).resolve().parent
if str(TOOL_DIR) not in sys.path:
    sys.path.insert(0, str(TOOL_DIR))

import ktx2_writer  # noqa: E402

CUBEMAP_FACE_COUNT = 6
DEFAULT_PROBE_SIZE = 128
DEFAULT_MIP_COUNT = 7

# Standard Vulkan / OpenGL / KTX2 cubemap face order.
CUBEMAP_FACES = ("+X", "-X", "+Y", "-Y", "+Z", "-Z")


@dataclass(frozen=True)
class SkyProbePreset:
    name: str
    filename: str
    zenith_color: tuple[float, float, float]
    mid_sky_color: tuple[float, float, float]
    horizon_color: tuple[float, float, float]
    ground_horizon_color: tuple[float, float, float]
    ground_nadir_color: tuple[float, float, float]
    sun_dir: tuple[float, float, float]
    sun_color: tuple[float, float, float]
    sun_sharpness: float
    sun_halo_strength: float
    sun_halo_power: float
    exposure: float = 1.0


PROBE_PRESETS: dict[str, SkyProbePreset] = {
    "noon": SkyProbePreset(
        name="noon",
        filename="probe_noon.ktx2",
        zenith_color=(0.14, 0.36, 0.82),
        mid_sky_color=(0.38, 0.62, 0.94),
        horizon_color=(0.76, 0.86, 0.96),
        ground_horizon_color=(0.28, 0.29, 0.28),
        ground_nadir_color=(0.10, 0.11, 0.11),
        sun_dir=(0.32, 0.84, 0.44),
        sun_color=(3.20, 3.05, 2.75),
        sun_sharpness=280.0,
        sun_halo_strength=0.45,
        sun_halo_power=10.0,
        exposure=1.05,
    ),
    "golden_hour": SkyProbePreset(
        name="golden_hour",
        filename="probe_golden_hour.ktx2",
        zenith_color=(0.09, 0.16, 0.38),
        mid_sky_color=(0.48, 0.32, 0.34),
        horizon_color=(1.15, 0.56, 0.24),
        ground_horizon_color=(0.26, 0.18, 0.13),
        ground_nadir_color=(0.08, 0.07, 0.07),
        sun_dir=(0.78, 0.24, 0.58),
        sun_color=(3.80, 1.85, 0.72),
        sun_sharpness=140.0,
        sun_halo_strength=0.85,
        sun_halo_power=6.0,
        exposure=1.05,
    ),
    "overcast": SkyProbePreset(
        name="overcast",
        filename="probe_overcast.ktx2",
        zenith_color=(0.42, 0.46, 0.52),
        mid_sky_color=(0.56, 0.60, 0.65),
        horizon_color=(0.68, 0.72, 0.76),
        ground_horizon_color=(0.22, 0.23, 0.24),
        ground_nadir_color=(0.09, 0.10, 0.11),
        sun_dir=(0.25, 0.78, 0.57),
        sun_color=(0.45, 0.47, 0.50),
        sun_sharpness=18.0,
        sun_halo_strength=0.22,
        sun_halo_power=3.0,
        exposure=1.00,
    ),
}


def _align_up(value: int, alignment: int) -> int:
    return (value + alignment - 1) & ~(alignment - 1)


def _normalize_vec3(v: tuple[float, float, float]) -> np.ndarray:
    arr = np.array(v, dtype=np.float32)
    n = float(np.linalg.norm(arr))
    return arr / max(n, 1e-8)


def cubemap_face_directions(face_idx: int, width: int, height: int) -> np.ndarray:
    """Return unit 3D direction vectors (H, W, 3) for Vulkan/KTX2 cubemap face `face_idx`."""
    u = (np.arange(width, dtype=np.float32) + 0.5) / float(width) * 2.0 - 1.0
    v = (np.arange(height, dtype=np.float32) + 0.5) / float(height) * 2.0 - 1.0
    uu, vv = np.meshgrid(u, v)

    if face_idx == 0:  # +X
        x, y, z = np.ones_like(uu), -vv, -uu
    elif face_idx == 1:  # -X
        x, y, z = -np.ones_like(uu), -vv, uu
    elif face_idx == 2:  # +Y
        x, y, z = uu, np.ones_like(uu), vv
    elif face_idx == 3:  # -Y
        x, y, z = uu, -np.ones_like(uu), -vv
    elif face_idx == 4:  # +Z
        x, y, z = uu, -vv, np.ones_like(uu)
    elif face_idx == 5:  # -Z
        x, y, z = -uu, -vv, -np.ones_like(uu)
    else:
        raise ValueError(f"Invalid cubemap face index {face_idx}; expected 0..5")

    dirs = np.stack([x, y, z], axis=-1)
    dirs /= np.maximum(np.linalg.norm(dirs, axis=-1, keepdims=True), 1e-8)
    return dirs.astype(np.float32)


def _radical_inverse_vdc(bits: np.ndarray) -> np.ndarray:
    b = bits.astype(np.uint32)
    b = (b << 16) | (b >> 16)
    b = ((b & 0x55555555) << 1) | ((b & 0xAAAAAAAA) >> 1)
    b = ((b & 0x33333333) << 2) | ((b & 0xCCCCCCCC) >> 2)
    b = ((b & 0x0F0F0F0F) << 4) | ((b & 0xF0F0F0F0) >> 4)
    b = ((b & 0x00FF00FF) << 8) | ((b & 0xFF00FF00) >> 8)
    return b.astype(np.float32) * np.float32(2.3283064365386963e-10)


def _hammersley_2d(num_samples: int) -> tuple[np.ndarray, np.ndarray]:
    i = np.arange(num_samples, dtype=np.uint32)
    xi1 = (i.astype(np.float32) + 0.5) / float(max(1, num_samples))
    xi2 = _radical_inverse_vdc(i)
    return xi1, xi2


def eval_procedural_sky_numpy(dirs: np.ndarray, preset: SkyProbePreset) -> np.ndarray:
    """Evaluate linear HDR radiance for unit directions `dirs` (..., 3)."""
    y = np.clip(dirs[..., 1], -1.0, 1.0)
    up_mask = y >= 0.0

    zenith = np.array(preset.zenith_color, dtype=np.float32)
    mid_sky = np.array(preset.mid_sky_color, dtype=np.float32)
    horizon = np.array(preset.horizon_color, dtype=np.float32)
    g_horiz = np.array(preset.ground_horizon_color, dtype=np.float32)
    g_nadir = np.array(preset.ground_nadir_color, dtype=np.float32)
    sun_dir = _normalize_vec3(preset.sun_dir)
    sun_col = np.array(preset.sun_color, dtype=np.float32)

    # Smooth two-stage sky gradient (horizon -> mid-sky -> zenith).
    t_up = np.clip(y, 0.0, 1.0)
    t_low = np.power(t_up, 0.45)[..., None]
    t_high = np.power(t_up, 1.35)[..., None]
    sky_grad = horizon * (1.0 - t_low) + mid_sky * t_low
    sky_grad = sky_grad * (1.0 - t_high) + zenith * t_high

    # Ground hemisphere gradient (trackside horizon -> dark asphalt nadir).
    t_down = np.power(np.clip(-y, 0.0, 1.0), 0.65)[..., None]
    ground_grad = g_horiz * (1.0 - t_down) + g_nadir * t_down

    # Soft horizon blend across y in [-0.04, +0.04] to prevent harsh seam aliasing.
    blend = np.clip((y + 0.04) / 0.08, 0.0, 1.0)[..., None]
    radiance = ground_grad * (1.0 - blend) + sky_grad * blend

    # Add sun disc + Mie atmospheric halo on upper hemisphere.
    cos_sun = np.clip(np.sum(dirs * sun_dir, axis=-1), 0.0, 1.0)
    sun_disc = np.power(cos_sun, preset.sun_sharpness)
    sun_halo = preset.sun_halo_strength * np.power(cos_sun, preset.sun_halo_power)
    sun_term = (sun_disc + sun_halo)[..., None] * sun_col * np.where(up_mask[..., None], 1.0, 0.15)
    radiance = radiance + sun_term

    return np.maximum(radiance * np.float32(preset.exposure), 0.0).astype(np.float32)


def _tonemap_clean_ldr_numpy(linear_rgb: np.ndarray, *, encode_srgb: bool) -> np.ndarray:
    """Apply smooth neutral Reinhard/filmic shoulder without RGBM banding, returning uint8 RGBA."""
    # Soft Reinhard shoulder keeps bright sun reflections saturated without clipping flat white.
    mapped = linear_rgb / (1.0 + linear_rgb)
    mapped = np.clip(mapped, 0.0, 1.0)
    if encode_srgb:
        out = np.where(
            mapped <= 0.0031308,
            mapped * 12.92,
            1.055 * np.power(np.maximum(mapped, 1e-8), 1.0 / 2.4) - 0.055,
        )
    else:
        out = mapped

    rgb_u8 = np.clip(np.rint(out * 255.0), 0, 255).astype(np.uint8)
    alpha = np.full(rgb_u8.shape[:-1] + (1,), 255, dtype=np.uint8)
    return np.concatenate([rgb_u8, alpha], axis=-1)


def _prefilter_face_ggx_numpy(
    face_idx: int,
    width: int,
    height: int,
    roughness: float,
    preset: SkyProbePreset,
    num_samples: int,
) -> np.ndarray:
    """GGX importance-sampled pre-filtering of one cubemap face on CPU via NumPy."""
    normals = cubemap_face_directions(face_idx, width, height)  # (H, W, 3)
    if roughness <= 1e-4 or num_samples <= 1:
        return eval_procedural_sky_numpy(normals, preset)

    flat_n = normals.reshape((-1, 3))
    num_texels = len(flat_n)

    up = np.where(
        np.abs(flat_n[:, 1:2]) < 0.99,
        np.array([0.0, 1.0, 0.0], dtype=np.float32),
        np.array([1.0, 0.0, 0.0], dtype=np.float32),
    )
    tangent = np.cross(up, flat_n)
    tangent /= np.maximum(np.linalg.norm(tangent, axis=1, keepdims=True), 1e-8)
    bitangent = np.cross(flat_n, tangent)

    xi1, xi2 = _hammersley_2d(num_samples)
    a = roughness * roughness
    a2 = a * a
    phi = 2.0 * math.pi * xi1
    cos_theta = np.sqrt(np.clip((1.0 - xi2) / np.maximum(1.0 + (a2 - 1.0) * xi2, 1e-6), 0.0, 1.0))
    sin_theta = np.sqrt(np.maximum(0.0, 1.0 - cos_theta * cos_theta))

    hx = np.cos(phi) * sin_theta
    hy = np.sin(phi) * sin_theta
    hz = cos_theta

    accum = np.zeros((num_texels, 3), dtype=np.float32)
    weight_sum = np.zeros((num_texels, 1), dtype=np.float32)

    # Chunk over samples to keep peak memory small even at 128x128 with 256+ samples.
    sample_chunk = 32
    for s0 in range(0, num_samples, sample_chunk):
        s1 = min(num_samples, s0 + sample_chunk)
        chx = hx[s0:s1][None, :, None]
        chy = hy[s0:s1][None, :, None]
        chz = hz[s0:s1][None, :, None]

        # Halfway vector H in world space: (N, C, 3)
        h_world = (
            tangent[:, None, :] * chx
            + bitangent[:, None, :] * chy
            + flat_n[:, None, :] * chz
        )
        h_world /= np.maximum(np.linalg.norm(h_world, axis=-1, keepdims=True), 1e-8)

        # Split-sum approximation: V = N, so L = reflect(-N, H) = 2 * dot(N, H) * H - N
        ndoth = np.sum(flat_n[:, None, :] * h_world, axis=-1, keepdims=True)
        l_dir = 2.0 * ndoth * h_world - flat_n[:, None, :]
        ndotl = np.clip(np.sum(flat_n[:, None, :] * l_dir, axis=-1, keepdims=True), 0.0, 1.0)

        rad = eval_procedural_sky_numpy(l_dir, preset)
        accum += np.sum(rad * ndotl, axis=1)
        weight_sum += np.sum(ndotl, axis=1)

    filtered = accum / np.maximum(weight_sum, 1e-6)
    return filtered.reshape((height, width, 3)).astype(np.float32)


def _try_init_torch(backend: str):
    if backend == "numpy":
        return None, "numpy"
    try:
        import torch  # type: ignore[import-not-found]
    except Exception:
        if backend == "torch":
            raise RuntimeError("PyTorch was requested via --backend torch but is not installed.")
        return None, "numpy"

    if torch.cuda.is_available():
        return torch, "cuda"
    if backend == "torch":
        return torch, "cpu"
    return None, "numpy"


def _eval_procedural_sky_torch(torch_mod, dirs, preset: SkyProbePreset, device):
    y = torch_mod.clamp(dirs[..., 1], -1.0, 1.0)
    up_mask = (y >= 0.0).unsqueeze(-1)

    zenith = torch_mod.tensor(preset.zenith_color, dtype=torch_mod.float32, device=device)
    mid_sky = torch_mod.tensor(preset.mid_sky_color, dtype=torch_mod.float32, device=device)
    horizon = torch_mod.tensor(preset.horizon_color, dtype=torch_mod.float32, device=device)
    g_horiz = torch_mod.tensor(preset.ground_horizon_color, dtype=torch_mod.float32, device=device)
    g_nadir = torch_mod.tensor(preset.ground_nadir_color, dtype=torch_mod.float32, device=device)
    sun_dir = torch_mod.tensor(_normalize_vec3(preset.sun_dir), dtype=torch_mod.float32, device=device)
    sun_col = torch_mod.tensor(preset.sun_color, dtype=torch_mod.float32, device=device)

    t_up = torch_mod.clamp(y, 0.0, 1.0)
    t_low = torch_mod.pow(t_up, 0.45).unsqueeze(-1)
    t_high = torch_mod.pow(t_up, 1.35).unsqueeze(-1)
    sky_grad = horizon * (1.0 - t_low) + mid_sky * t_low
    sky_grad = sky_grad * (1.0 - t_high) + zenith * t_high

    t_down = torch_mod.pow(torch_mod.clamp(-y, 0.0, 1.0), 0.65).unsqueeze(-1)
    ground_grad = g_horiz * (1.0 - t_down) + g_nadir * t_down

    blend = torch_mod.clamp((y + 0.04) / 0.08, 0.0, 1.0).unsqueeze(-1)
    radiance = ground_grad * (1.0 - blend) + sky_grad * blend

    cos_sun = torch_mod.clamp(torch_mod.sum(dirs * sun_dir, dim=-1), 0.0, 1.0)
    sun_disc = torch_mod.pow(cos_sun, preset.sun_sharpness)
    sun_halo = preset.sun_halo_strength * torch_mod.pow(cos_sun, preset.sun_halo_power)
    sun_mask = torch_mod.where(up_mask, 1.0, 0.15)
    radiance = radiance + (sun_disc + sun_halo).unsqueeze(-1) * sun_col * sun_mask
    return torch_mod.clamp(radiance * preset.exposure, min=0.0)


def _prefilter_face_ggx_torch(
    torch_mod,
    device,
    face_idx: int,
    width: int,
    height: int,
    roughness: float,
    preset: SkyProbePreset,
    num_samples: int,
) -> np.ndarray:
    """GGX importance-sampled pre-filtering of one cubemap face via PyTorch CUDA/CPU."""
    with torch_mod.no_grad():
        normals_np = cubemap_face_directions(face_idx, width, height)
        normals = torch_mod.from_numpy(normals_np).to(device=device, dtype=torch_mod.float32)
        if roughness <= 1e-4 or num_samples <= 1:
            return _eval_procedural_sky_torch(torch_mod, normals, preset, device).cpu().numpy()

        flat_n = normals.reshape((-1, 3))
        up_y = torch_mod.tensor([0.0, 1.0, 0.0], dtype=torch_mod.float32, device=device)
        up_x = torch_mod.tensor([1.0, 0.0, 0.0], dtype=torch_mod.float32, device=device)
        up = torch_mod.where(torch_mod.abs(flat_n[:, 1:2]) < 0.99, up_y, up_x)
        tangent = torch_mod.linalg.cross(up, flat_n, dim=-1)
        tangent = tangent / torch_mod.clamp(torch_mod.linalg.norm(tangent, dim=-1, keepdim=True), min=1e-8)
        bitangent = torch_mod.linalg.cross(flat_n, tangent, dim=-1)

        xi1_np, xi2_np = _hammersley_2d(num_samples)
        xi1 = torch_mod.from_numpy(xi1_np).to(device=device)
        xi2 = torch_mod.from_numpy(xi2_np).to(device=device)

        a = roughness * roughness
        a2 = a * a
        phi = 2.0 * math.pi * xi1
        cos_theta = torch_mod.sqrt(torch_mod.clamp((1.0 - xi2) / torch_mod.clamp(1.0 + (a2 - 1.0) * xi2, min=1e-6), 0.0, 1.0))
        sin_theta = torch_mod.sqrt(torch_mod.clamp(1.0 - cos_theta * cos_theta, min=0.0))

        hx = torch_mod.cos(phi) * sin_theta
        hy = torch_mod.sin(phi) * sin_theta
        hz = cos_theta

        accum = torch_mod.zeros_like(flat_n)
        weight_sum = torch_mod.zeros((flat_n.shape[0], 1), dtype=torch_mod.float32, device=device)

        sample_chunk = 64
        for s0 in range(0, num_samples, sample_chunk):
            s1 = min(num_samples, s0 + sample_chunk)
            h_world = (
                tangent[:, None, :] * hx[s0:s1][None, :, None]
                + bitangent[:, None, :] * hy[s0:s1][None, :, None]
                + flat_n[:, None, :] * hz[s0:s1][None, :, None]
            )
            h_world = h_world / torch_mod.clamp(torch_mod.linalg.norm(h_world, dim=-1, keepdim=True), min=1e-8)
            ndoth = torch_mod.sum(flat_n[:, None, :] * h_world, dim=-1, keepdim=True)
            l_dir = 2.0 * ndoth * h_world - flat_n[:, None, :]
            ndotl = torch_mod.clamp(torch_mod.sum(flat_n[:, None, :] * l_dir, dim=-1, keepdim=True), 0.0, 1.0)
            rad = _eval_procedural_sky_torch(torch_mod, l_dir, preset, device)
            accum += torch_mod.sum(rad * ndotl, dim=1)
            weight_sum += torch_mod.sum(ndotl, dim=1)

        filtered = accum / torch_mod.clamp(weight_sum, min=1e-6)
        return filtered.reshape((height, width, 3)).cpu().numpy().astype(np.float32)


def write_ktx2_cubemap(
    levels_faces: Sequence[Sequence[bytes]],
    size: int,
    block_size: str = "4x4",
    *,
    srgb: bool = False,
) -> bytes:
    """Serialize pre-encoded ASTC cubemap mip levels (`levels[mip][face]`) into a KTX2 v2 buffer.

    Contract aligned 1:1 with `engine/gt3r/src/formats/ktx2.cpp` (`faceCount == 6`):
      - `pixelWidth == pixelHeight == size`
      - `faceCount == 6`, `layerCount == 0`, `pixelDepth == 0`, `supercompressionScheme == 0`
      - Each level stores all 6 faces contiguously (`+X, -X, +Y, -Y, +Z, -Z`)
      - Levels are stored smallest-to-largest on disk with 16-byte alignment
    """
    spec = ktx2_writer.get_astc_spec(block_size, srgb=srgb)
    if size <= 0 or size > ktx2_writer.KTX2_MAX_DIMENSION:
        raise ValueError(f"Invalid cubemap size {size} (must be 1..{ktx2_writer.KTX2_MAX_DIMENSION})")
    if not levels_faces:
        raise ValueError("levels_faces must contain at least mip level 0")
    max_levels = ktx2_writer.expected_mip_count(size, size)
    if len(levels_faces) > max_levels:
        raise ValueError(f"Too many mip levels ({len(levels_faces)}) for {size}x{size} (max {max_levels})")

    packed_levels: list[bytes] = []
    for mip_idx, faces in enumerate(levels_faces):
        if len(faces) != CUBEMAP_FACE_COUNT:
            raise ValueError(f"Mip {mip_idx}: expected {CUBEMAP_FACE_COUNT} faces, got {len(faces)}")
        mw, mh = ktx2_writer.mip_dimensions(size, size, mip_idx)
        expected_face_bytes = ktx2_writer.expected_astc_level_bytes(mw, mh, spec.block_w, spec.block_h)
        for face_idx, fdata in enumerate(faces):
            if len(fdata) != expected_face_bytes:
                raise ValueError(
                    f"Mip {mip_idx} face {face_idx} ({mw}x{mh}) byte length mismatch: "
                    f"expected {expected_face_bytes}, got {len(fdata)}"
                )
        packed_levels.append(b"".join(faces))

    level_count = len(packed_levels)
    dfd = ktx2_writer.build_astc_dfd(spec)
    dfd_offset = ktx2_writer.KTX2_HEADER_SIZE + level_count * ktx2_writer.KTX2_LEVEL_ENTRY_SIZE
    dfd_length = len(dfd)

    cursor = _align_up(dfd_offset + dfd_length, ktx2_writer.ASTC_BLOCK_BYTES)
    level_offsets = [0] * level_count
    level_chunks: list[tuple[int, bytes]] = []
    for i in range(level_count - 1, -1, -1):
        cursor = _align_up(cursor, ktx2_writer.ASTC_BLOCK_BYTES)
        level_offsets[i] = cursor
        level_chunks.append((cursor, packed_levels[i]))
        cursor += len(packed_levels[i])

    header = struct.pack(
        "<12sIIIIIIIIIIIIIQQ",
        ktx2_writer.KTX2_MAGIC,
        spec.vk_format,
        1,                                      # typeSize = 1 for ASTC block-compressed
        size,                                   # pixelWidth
        size,                                   # pixelHeight
        0,                                      # pixelDepth
        0,                                      # layerCount
        CUBEMAP_FACE_COUNT,                     # faceCount = 6
        level_count,                            # levelCount
        ktx2_writer.KTX2_SUPERCOMPRESSION_NONE, # supercompressionScheme = 0
        dfd_offset,
        dfd_length,
        0,                                      # kvdByteOffset
        0,                                      # kvdByteLength
        0,                                      # sgdByteOffset
        0,                                      # sgdByteLength
    )
    assert len(header) == ktx2_writer.KTX2_HEADER_SIZE

    out = bytearray(cursor)
    out[0 : ktx2_writer.KTX2_HEADER_SIZE] = header

    pos = ktx2_writer.KTX2_HEADER_SIZE
    for i in range(level_count):
        blen = len(packed_levels[i])
        struct.pack_into("<QQQ", out, pos, level_offsets[i], blen, blen)
        pos += ktx2_writer.KTX2_LEVEL_ENTRY_SIZE

    out[dfd_offset : dfd_offset + dfd_length] = dfd
    for off, chunk in level_chunks:
        out[off : off + len(chunk)] = chunk

    return bytes(out)


def parse_ktx2_cubemap_header(data: bytes) -> dict:
    """Parse and strictly validate a KTX2 v2 ASTC cubemap buffer (matches `ktx2.cpp` rules)."""
    if len(data) < ktx2_writer.KTX2_HEADER_SIZE:
        raise ValueError(f"KTX2 buffer too small ({len(data)} bytes)")

    fields = struct.unpack_from("<12sIIIIIIIIIIIIIQQ", data, 0)
    (
        magic,
        vk_format,
        type_size,
        pixel_width,
        pixel_height,
        pixel_depth,
        layer_count,
        face_count,
        level_count,
        supercompression,
        dfd_offset,
        dfd_length,
        kvd_offset,
        kvd_length,
        sgd_offset,
        sgd_length,
    ) = fields

    if magic != ktx2_writer.KTX2_MAGIC:
        raise ValueError(f"Invalid KTX2 magic: {magic!r}")
    if vk_format not in ktx2_writer.VK_FORMAT_TO_SPEC:
        raise ValueError(f"Unsupported vkFormat: {vk_format}")
    if type_size != 1:
        raise ValueError(f"Unsupported typeSize: {type_size}")
    if supercompression != ktx2_writer.KTX2_SUPERCOMPRESSION_NONE:
        raise ValueError(f"Unsupported supercompressionScheme: {supercompression}")
    if pixel_width == 0 or pixel_height == 0 or pixel_depth != 0 or layer_count != 0:
        raise ValueError("Invalid cubemap dimensions/layers")
    if face_count != CUBEMAP_FACE_COUNT:
        raise ValueError(f"Expected faceCount=6, got {face_count}")
    if pixel_width != pixel_height:
        raise ValueError(f"Cubemap faces must be square, got {pixel_width}x{pixel_height}")
    max_levels = ktx2_writer.expected_mip_count(pixel_width, pixel_height)
    if level_count == 0 or level_count > max_levels:
        raise ValueError(f"Invalid levelCount {level_count} (max {max_levels})")

    index_end = ktx2_writer.KTX2_HEADER_SIZE + level_count * ktx2_writer.KTX2_LEVEL_ENTRY_SIZE
    if len(data) < index_end:
        raise ValueError("Truncated KTX2 levelIndex")
    if dfd_offset + dfd_length > len(data):
        raise ValueError("DFD out of bounds")

    spec = ktx2_writer.VK_FORMAT_TO_SPEC[vk_format]
    levels: list[dict] = []
    for i in range(level_count):
        off, blen, ulen = struct.unpack_from(
            "<QQQ", data, ktx2_writer.KTX2_HEADER_SIZE + i * ktx2_writer.KTX2_LEVEL_ENTRY_SIZE
        )
        mw, mh = ktx2_writer.mip_dimensions(pixel_width, pixel_height, i)
        expected_face = ktx2_writer.expected_astc_level_bytes(mw, mh, spec.block_w, spec.block_h)
        expected_total = expected_face * CUBEMAP_FACE_COUNT
        if blen != expected_total or ulen != expected_total:
            raise ValueError(
                f"Mip {i} ({mw}x{mh}) length mismatch: got ({blen}, {ulen}), expected {expected_total}"
            )
        if off < index_end or off + blen > len(data):
            raise ValueError(f"Mip {i} out of bounds: {off}+{blen} > {len(data)}")
        levels.append(
            {
                "level": i,
                "width": mw,
                "height": mh,
                "faceByteLength": expected_face,
                "byteOffset": off,
                "byteLength": blen,
                "uncompressedByteLength": ulen,
            }
        )

    return {
        "vkFormat": vk_format,
        "formatName": spec.name,
        "srgb": spec.srgb,
        "typeSize": type_size,
        "pixelWidth": pixel_width,
        "pixelHeight": pixel_height,
        "pixelDepth": pixel_depth,
        "layerCount": layer_count,
        "faceCount": face_count,
        "levelCount": level_count,
        "supercompressionScheme": supercompression,
        "dfdByteOffset": dfd_offset,
        "dfdByteLength": dfd_length,
        "kvdByteOffset": kvd_offset,
        "kvdByteLength": kvd_length,
        "sgdByteOffset": sgd_offset,
        "sgdByteLength": sgd_length,
        "levels": levels,
    }


def generate_probe_ktx2(
    preset_name: str,
    *,
    size: int = DEFAULT_PROBE_SIZE,
    mip_count: int = DEFAULT_MIP_COUNT,
    samples: int = 128,
    srgb: bool = False,
    quality: str = "thorough",
    backend: str = "auto",
    astcenc_bin: str | Path | None = None,
    allow_fallback: bool = False,
) -> bytes:
    """Generate a pre-filtered GGX KTX2 ASTC 4x4 cubemap for `preset_name`."""
    if preset_name not in PROBE_PRESETS:
        raise ValueError(f"Unknown preset {preset_name!r}; expected one of {sorted(PROBE_PRESETS)}")
    preset = PROBE_PRESETS[preset_name]
    max_levels = ktx2_writer.expected_mip_count(size, size)
    if mip_count <= 0 or mip_count > max_levels:
        raise ValueError(f"Invalid mip_count={mip_count} for size={size} (max {max_levels})")

    torch_mod, torch_device = _try_init_torch(backend)
    levels_faces: list[list[bytes]] = []

    for mip in range(mip_count):
        mw, mh = ktx2_writer.mip_dimensions(size, size, mip)
        roughness = float(mip) / float(max(1, mip_count - 1))
        # Use fewer samples on mip 0 (mirror sharp) and full samples on rougher mips.
        mip_samples = 1 if mip == 0 else samples
        encoded_faces: list[bytes] = []

        for face_idx in range(CUBEMAP_FACE_COUNT):
            if torch_mod is not None:
                rad = _prefilter_face_ggx_torch(
                    torch_mod, torch_device, face_idx, mw, mh, roughness, preset, mip_samples
                )
            else:
                rad = _prefilter_face_ggx_numpy(face_idx, mw, mh, roughness, preset, mip_samples)

            rgba_u8 = _tonemap_clean_ldr_numpy(rad, encode_srgb=True)
            img = Image.fromarray(rgba_u8, mode="RGBA")
            astc_bytes = ktx2_writer.encode_image_level_astc(
                img,
                block_size="4x4",
                srgb=srgb,
                quality=quality,
                astcenc_bin=astcenc_bin,
                allow_fallback=allow_fallback,
            )
            encoded_faces.append(astc_bytes)

        levels_faces.append(encoded_faces)

    return write_ktx2_cubemap(levels_faces, size=size, block_size="4x4", srgb=srgb)


def generate_all_probes(
    output_dir: str | Path,
    *,
    probes: Sequence[str] | None = None,
    size: int = DEFAULT_PROBE_SIZE,
    mip_count: int = DEFAULT_MIP_COUNT,
    samples: int = 128,
    srgb: bool = False,
    quality: str = "thorough",
    backend: str = "auto",
    astcenc_bin: str | Path | None = None,
    allow_fallback: bool = False,
) -> dict[str, Path]:
    """Generate and save the requested IBL probes into `output_dir`."""
    out_dir = Path(output_dir)
    out_dir.mkdir(parents=True, exist_ok=True)
    selected = list(probes) if probes else list(PROBE_PRESETS.keys())
    written: dict[str, Path] = {}

    for name in selected:
        preset = PROBE_PRESETS[name]
        payload = generate_probe_ktx2(
            name,
            size=size,
            mip_count=mip_count,
            samples=samples,
            srgb=srgb,
            quality=quality,
            backend=backend,
            astcenc_bin=astcenc_bin,
            allow_fallback=allow_fallback,
        )
        dst = out_dir / preset.filename
        dst.write_bytes(payload)
        written[name] = dst
    return written


def _build_arg_parser() -> argparse.ArgumentParser:
    p = argparse.ArgumentParser(
        description="Generate 3 pre-filtered GGX IBL cubemap probes (KTX2 ASTC 4x4, 128x128, 6 faces, 7 mips)."
    )
    p.add_argument("-o", "--output-dir", required=True, help="Directory to write probe_*.ktx2 files")
    p.add_argument(
        "--probes",
        nargs="+",
        choices=("all", "noon", "golden_hour", "overcast"),
        default=["all"],
        help="Which probes to generate (default: all)",
    )
    p.add_argument("--size", type=int, default=DEFAULT_PROBE_SIZE, help="Face resolution (default: 128)")
    p.add_argument("--mips", type=int, default=DEFAULT_MIP_COUNT, help="Number of GGX mip levels (default: 7)")
    p.add_argument("--samples", type=int, default=128, help="GGX importance samples per texel (default: 128)")
    p.add_argument("--srgb", action="store_true", help="Emit VK_FORMAT_ASTC_4x4_SRGB_BLOCK (158) instead of UNORM (157)")
    p.add_argument("--quality", default="thorough", help="astcenc quality preset (default: thorough)")
    p.add_argument("--backend", choices=("auto", "torch", "numpy"), default="auto", help="GGX filter backend (default: auto)")
    p.add_argument("--astcenc", default=None, help="Explicit path to astcenc binary")
    p.add_argument("--allow-fallback", action="store_true", help="Allow void-extent ASTC fallback if astcenc is absent")
    return p


def main(argv: list[str] | None = None) -> int:
    args = _build_arg_parser().parse_args(argv)
    probe_names = list(PROBE_PRESETS.keys()) if "all" in args.probes else list(dict.fromkeys(args.probes))
    written = generate_all_probes(
        args.output_dir,
        probes=probe_names,
        size=args.size,
        mip_count=args.mips,
        samples=args.samples,
        srgb=args.srgb,
        quality=args.quality,
        backend=args.backend,
        astcenc_bin=args.astcenc,
        allow_fallback=args.allow_fallback,
    )
    for name, path in written.items():
        print(f"[bake_ibl_probes] wrote {name}: {path} ({path.stat().st_size} bytes)")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
