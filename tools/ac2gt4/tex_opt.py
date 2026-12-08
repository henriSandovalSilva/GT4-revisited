"""Texture decoder & optimizer for Meta Quest 3 (DDS/DX10/BC7/PNG/JPG/TGA -> capped PNG)."""

from __future__ import annotations

import io
import shutil
import struct
import subprocess
from typing import List, Optional, Tuple

import numpy as np
from PIL import Image


# Pillow's DdsImagePlugin supports BC1/BC2/BC3/BC4/BC5/BC6H/BC7 UNORM variants natively,
# but raises NotImplementedError for DX10 *_SRGB and *_TYPELESS DXGI format codes whose
# compressed block layout is bit-identical to the corresponding UNORM format.
_DX10_FORMAT_FALLBACKS = {
    27: 28,  # R8G8B8A8_TYPELESS -> R8G8B8A8_UNORM
    29: 28,  # R8G8B8A8_UNORM_SRGB -> R8G8B8A8_UNORM
    70: 71,  # BC1_TYPELESS -> BC1_UNORM
    72: 71,  # BC1_UNORM_SRGB -> BC1_UNORM
    73: 74,  # BC2_TYPELESS -> BC2_UNORM
    75: 74,  # BC2_UNORM_SRGB -> BC2_UNORM
    76: 77,  # BC3_TYPELESS -> BC3_UNORM
    78: 77,  # BC3_UNORM_SRGB -> BC3_UNORM
    79: 80,  # BC4_TYPELESS -> BC4_UNORM
    82: 83,  # BC5_TYPELESS -> BC5_UNORM
    90: 87,  # B8G8R8A8_TYPELESS -> B8G8R8A8_UNORM
    91: 87,  # B8G8R8A8_UNORM_SRGB -> B8G8R8A8_UNORM
    92: 88,  # B8G8R8X8_TYPELESS -> B8G8R8X8_UNORM
    93: 88,  # B8G8R8X8_UNORM_SRGB -> B8G8R8X8_UNORM
    94: 95,  # BC6H_TYPELESS -> BC6H_UF16
    97: 98,  # BC7_TYPELESS -> BC7_UNORM
    99: 98,  # BC7_UNORM_SRGB -> BC7_UNORM
}


def _patch_dds_dx10_header(raw_bytes: bytes) -> bytes:
    """Remap DX10 sRGB/TYPELESS DXGI codes to bit-identical UNORM equivalents for Pillow."""
    if len(raw_bytes) < 148 or raw_bytes[:4] != b"DDS " or raw_bytes[84:88] != b"DX10":
        return raw_bytes
    dxgi_fmt = struct.unpack_from("<I", raw_bytes, 128)[0]
    mapped = _DX10_FORMAT_FALLBACKS.get(dxgi_fmt)
    if mapped is None or mapped == dxgi_fmt:
        return raw_bytes
    patched = bytearray(raw_bytes)
    struct.pack_into("<I", patched, 128, mapped)
    return bytes(patched)


def _decode_uncompressed_dx10_dds(raw_bytes: bytes) -> Optional[Image.Image]:
    """Decode common uncompressed DX10 DDS formats (BGRA/BGRX/RGBA/R8) that Pillow may skip."""
    if len(raw_bytes) < 148 or raw_bytes[:4] != b"DDS " or raw_bytes[84:88] != b"DX10":
        return None
    h, w = struct.unpack_from("<II", raw_bytes, 12)
    if w <= 0 or h <= 0 or w > 16384 or h > 16384:
        return None
    dxgi = struct.unpack_from("<I", raw_bytes, 128)[0]
    dxgi = _DX10_FORMAT_FALLBACKS.get(dxgi, dxgi)
    payload = raw_bytes[148:]
    if dxgi == 28 and len(payload) >= w * h * 4:  # R8G8B8A8_UNORM
        return Image.frombytes("RGBA", (w, h), payload[: w * h * 4])
    if dxgi == 87 and len(payload) >= w * h * 4:  # B8G8R8A8_UNORM
        arr = np.frombuffer(payload[: w * h * 4], dtype=np.uint8).reshape(h, w, 4)
        rgba = np.ascontiguousarray(arr[..., [2, 1, 0, 3]])
        return Image.fromarray(rgba, mode="RGBA")
    if dxgi == 88 and len(payload) >= w * h * 4:  # B8G8R8X8_UNORM
        arr = np.frombuffer(payload[: w * h * 4], dtype=np.uint8).reshape(h, w, 4)
        rgb = np.ascontiguousarray(arr[..., [2, 1, 0]])
        return Image.fromarray(rgb, mode="RGB")
    if dxgi in (61, 65) and len(payload) >= w * h:  # R8_UNORM / A8_UNORM
        return Image.frombytes("L", (w, h), payload[: w * h])
    return None


def _decode_with_ffmpeg(raw_bytes: bytes) -> Optional[Image.Image]:
    """Fallback decoder via ffmpeg CLI for exotic/legacy DDS variants unsupported by Pillow."""
    ffmpeg = shutil.which("ffmpeg")
    if not ffmpeg:
        return None
    try:
        proc = subprocess.run(
            [ffmpeg, "-hide_banner", "-loglevel", "error", "-i", "pipe:0", "-frames:v", "1", "-f", "image2pipe", "-vcodec", "png", "pipe:1"],
            input=raw_bytes,
            capture_output=True,
            timeout=30,
        )
        if proc.returncode == 0 and proc.stdout:
            with Image.open(io.BytesIO(proc.stdout)) as im:
                im.load()
                return im.copy()
    except (OSError, subprocess.SubprocessError, Exception):
        return None
    return None


def _describe_texture_header(raw_bytes: bytes) -> str:
    if len(raw_bytes) >= 128 and raw_bytes[:4] == b"DDS ":
        h, w = struct.unpack_from("<II", raw_bytes, 12)
        fourcc = raw_bytes[84:88]
        if fourcc == b"DX10" and len(raw_bytes) >= 148:
            dxgi = struct.unpack_from("<I", raw_bytes, 128)[0]
            return f"DDS {w}x{h} DX10(DXGI={dxgi})"
        return f"DDS {w}x{h} fourcc={fourcc!r}"
    return f"magic={raw_bytes[:4]!r} len={len(raw_bytes)}"


def decode_texture_image(
    raw_bytes: bytes,
    name: str = "",
) -> Tuple[Optional[Image.Image], Optional[str]]:
    """Decode DDS (DXT1/3/5, BC4/5/6H/7, DX10 sRGB/UNORM)/PNG/JPG/TGA/BMP into a PIL Image.

    Returns (image, error_message). Never silently fabricates a placeholder image.
    """
    if not raw_bytes:
        return (None, f"Texture '{name}': empty payload")

    patched = _patch_dds_dx10_header(raw_bytes)
    first_err: Optional[Exception] = None
    try:
        with Image.open(io.BytesIO(patched)) as img:
            img.load()
            if img.size[0] <= 0 or img.size[1] <= 0:
                return (None, f"Texture '{name}': invalid dimensions {img.size}")
            return (img.copy(), None)
    except Exception as exc:
        first_err = exc

    # Try direct uncompressed DX10 DDS reader before invoking external ffmpeg
    dx10_img = _decode_uncompressed_dx10_dds(raw_bytes)
    if dx10_img is not None:
        return (dx10_img, None)

    ff_img = _decode_with_ffmpeg(raw_bytes)
    if ff_img is not None:
        return (ff_img, None)

    hdr = _describe_texture_header(raw_bytes)
    return (None, f"Texture '{name}' ({hdr}) failed to decode: {type(first_err).__name__}: {first_err}")


def _has_meaningful_alpha(img: Image.Image) -> bool:
    """Return True only if the image has an alpha channel with at least one pixel < 255."""
    has_channel = img.mode in ("RGBA", "LA", "PA") or (
        img.mode == "P" and "transparency" in img.info
    )
    if not has_channel:
        return False
    rgba = img if img.mode == "RGBA" else img.convert("RGBA")
    extrema = rgba.getchannel("A").getextrema()
    return extrema[0] < 255


def _resize_image(img: Image.Image, new_w: int, new_h: int) -> Image.Image:
    """Resize RGB directly or RGBA in premultiplied float space to prevent dark alpha halos."""
    if img.size == (new_w, new_h):
        return img
    if img.mode != "RGBA":
        return img.resize((new_w, new_h), Image.Resampling.LANCZOS)

    arr = np.asarray(img, dtype=np.float32)
    alpha = arr[..., 3] / 255.0
    if float(alpha.min()) >= 1.0 - 1e-4:
        return img.resize((new_w, new_h), Image.Resampling.LANCZOS)

    # Premultiply RGB by alpha, resize each float channel with LANCZOS, then unpremultiply.
    ch_pre = [
        Image.fromarray(arr[..., 0] * alpha, mode="F").resize((new_w, new_h), Image.Resampling.LANCZOS),
        Image.fromarray(arr[..., 1] * alpha, mode="F").resize((new_w, new_h), Image.Resampling.LANCZOS),
        Image.fromarray(arr[..., 2] * alpha, mode="F").resize((new_w, new_h), Image.Resampling.LANCZOS),
        Image.fromarray(alpha, mode="F").resize((new_w, new_h), Image.Resampling.LANCZOS),
    ]
    out_a = np.clip(np.asarray(ch_pre[3], dtype=np.float32), 0.0, 1.0)
    safe_a = np.where(out_a > 1e-4, out_a, 1.0)
    out = np.empty((new_h, new_w, 4), dtype=np.uint8)
    for c in range(3):
        pm = np.asarray(ch_pre[c], dtype=np.float32)
        rgb = np.where(out_a > 1e-4, pm / safe_a, 0.0)
        out[..., c] = np.clip(np.rint(rgb), 0.0, 255.0).astype(np.uint8)
    out[..., 3] = np.clip(np.rint(out_a * 255.0), 0.0, 255.0).astype(np.uint8)
    return Image.fromarray(out, mode="RGBA")


def encode_image_to_png(
    img: Image.Image,
    max_dim: int = 1024,
    keep_alpha: bool = True,
) -> Tuple[bytes, int, int]:
    """Convert a PIL Image to capped RGB/RGBA PNG bytes."""
    use_alpha = keep_alpha and _has_meaningful_alpha(img)
    converted = img.convert("RGBA" if use_alpha else "RGB")
    w, h = converted.size

    if max_dim > 0 and (w > max_dim or h > max_dim):
        scale = max_dim / float(max(w, h))
        new_w = max(1, int(round(w * scale)))
        new_h = max(1, int(round(h * scale)))
        converted = _resize_image(converted, new_w, new_h)
        w, h = new_w, new_h

    out = io.BytesIO()
    converted.save(out, format="PNG", optimize=True)
    return out.getvalue(), w, h


def optimize_texture_to_png(
    raw_bytes: bytes,
    max_dim: int = 1024,
    name: str = "",
    keep_alpha: bool = True,
    warnings_out: Optional[List[str]] = None,
) -> Tuple[bytes, int, int]:
    """Decode DDS/PNG/JPG/TGA texture bytes and re-encode as capped RGBA/RGB PNG.

    Returns (png_bytes, width, height).
    Falls back to a 1x1 gray PNG only on decode failure, and records the failure in warnings_out.
    """
    img, err = decode_texture_image(raw_bytes, name=name)
    if img is None:
        if warnings_out is not None and err:
            warnings_out.append(err)
        return _make_fallback_png()
    return encode_image_to_png(img, max_dim=max_dim, keep_alpha=keep_alpha)


def _make_fallback_png(color: Tuple[int, int, int, int] = (200, 200, 200, 255)) -> Tuple[bytes, int, int]:
    img = Image.new("RGBA", (1, 1), color)
    out = io.BytesIO()
    img.save(out, format="PNG")
    return out.getvalue(), 1, 1


def make_car_thumbnail_png(
    raw_bytes: bytes,
    target_size: Tuple[int, int] = (250, 150),
    name: str = "",
) -> Tuple[Optional[bytes], Optional[str]]:
    """Decode an AC car preview image and center-crop/resize to crisp 5:3 PNG (default 250x150)."""
    img, err = decode_texture_image(raw_bytes, name=name)
    if img is None:
        return (None, err)

    target_w, target_h = target_size
    if target_w <= 0 or target_h <= 0:
        return (None, f"Invalid thumbnail target size: {target_size}")

    rgb = img.convert("RGB")
    w, h = rgb.size
    target_ratio = float(target_w) / float(target_h)
    src_ratio = float(w) / float(h)

    if src_ratio > target_ratio + 1e-4:
        crop_w = max(1, int(round(h * target_ratio)))
        left = max(0, (w - crop_w) // 2)
        rgb = rgb.crop((left, 0, min(w, left + crop_w), h))
    elif src_ratio < target_ratio - 1e-4:
        crop_h = max(1, int(round(w / target_ratio)))
        top = max(0, (h - crop_h) // 2)
        rgb = rgb.crop((0, top, w, min(h, top + crop_h)))

    if rgb.size != (target_w, target_h):
        rgb = rgb.resize((target_w, target_h), Image.Resampling.LANCZOS)

    out = io.BytesIO()
    rgb.save(out, format="PNG", optimize=True)
    return (out.getvalue(), None)
