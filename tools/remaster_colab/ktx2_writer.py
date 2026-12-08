"""Minimal, spec-compliant KTX2 v2 writer for ASTC 4x4 and 6x6 textures with mipmaps.

Contract aligned 1:1 with gt3r's native KTX2/ASTC loader (`engine/gt3r/src/formats/ktx2.{h,cpp}`):
- KTX2 v2 magic: b"\\xABKTX 20\\xBB\\r\\n\\x1A\\n"
- vkFormat:
    - 157: VK_FORMAT_ASTC_4x4_UNORM_BLOCK (default for UI/HUD/cars)
    - 158: VK_FORMAT_ASTC_4x4_SRGB_BLOCK
    - 165: VK_FORMAT_ASTC_6x6_UNORM_BLOCK (default for tracks/asphalt/sky)
    - 166: VK_FORMAT_ASTC_6x6_SRGB_BLOCK
- supercompressionScheme: 0 (none, zero external decoder dependencies on Quest 3)
- typeSize: 1, pixelDepth: 0, layerCount: 0, faceCount: 1
- Full mipmap chain (level 0 = base resolution, down to 1x1), stored smallest-to-largest
  on disk with 16-byte alignment per Khronos KTX2 v2 specification.
"""

from __future__ import annotations

import math
import shutil
import struct
import subprocess
import tempfile
from dataclasses import dataclass
from pathlib import Path
from typing import Iterable, Sequence

import numpy as np
from PIL import Image

KTX2_MAGIC = b"\xABKTX 20\xBB\r\n\x1A\n"
KTX2_HEADER_SIZE = 80
KTX2_LEVEL_ENTRY_SIZE = 24
KTX2_SUPERCOMPRESSION_NONE = 0
KTX2_MAX_DIMENSION = 4096

VK_FORMAT_ASTC_4x4_UNORM_BLOCK = 157
VK_FORMAT_ASTC_4x4_SRGB_BLOCK = 158
VK_FORMAT_ASTC_6x6_UNORM_BLOCK = 165
VK_FORMAT_ASTC_6x6_SRGB_BLOCK = 166

ASTC_FILE_MAGIC = b"\x13\xAB\xA1\x5C"
ASTC_FILE_HEADER_SIZE = 16
ASTC_BLOCK_BYTES = 16

# Khronos Data Format Specification v1.3 constants for ASTC DFD.
KHR_DF_VENDORID_KHRONOS = 0
KHR_DF_KHR_DESCRIPTORTYPE_BASICFORMAT = 0
KHR_DF_VERSION_NUMBER = 2
KHR_DF_MODEL_ASTC = 162
KHR_DF_PRIMARIES_BT709 = 1
KHR_DF_TRANSFER_LINEAR = 1
KHR_DF_TRANSFER_SRGB = 2
KHR_DF_FLAG_ALPHA_STRAIGHT = 0


@dataclass(frozen=True)
class AstcFormatSpec:
    name: str
    vk_format: int
    block_w: int
    block_h: int
    srgb: bool


ASTC_FORMATS: dict[tuple[str, bool], AstcFormatSpec] = {
    ("4x4", False): AstcFormatSpec("4x4", VK_FORMAT_ASTC_4x4_UNORM_BLOCK, 4, 4, False),
    ("4x4", True): AstcFormatSpec("4x4", VK_FORMAT_ASTC_4x4_SRGB_BLOCK, 4, 4, True),
    ("6x6", False): AstcFormatSpec("6x6", VK_FORMAT_ASTC_6x6_UNORM_BLOCK, 6, 6, False),
    ("6x6", True): AstcFormatSpec("6x6", VK_FORMAT_ASTC_6x6_SRGB_BLOCK, 6, 6, True),
}

VK_FORMAT_TO_SPEC: dict[int, AstcFormatSpec] = {
    spec.vk_format: spec for spec in ASTC_FORMATS.values()
}

ASTCENC_CANDIDATES = (
    "astcenc",
    "astcenc-avx2",
    "astcenc-sse4.1",
    "astcenc-sse2",
    "astcenc-neon",
    "astcenc-none",
)

QUALITY_FLAGS = {
    "fastest": "-fastest",
    "fast": "-fast",
    "medium": "-medium",
    "thorough": "-thorough",
    "verythorough": "-verythorough",
    "exhaustive": "-exhaustive",
}


def get_astc_spec(block_size: str, *, srgb: bool = False) -> AstcFormatSpec:
    key = (block_size.strip().lower(), bool(srgb))
    if key not in ASTC_FORMATS:
        raise ValueError(f"Unsupported ASTC block_size={block_size!r} srgb={srgb!r}; expected '4x4' or '6x6'")
    return ASTC_FORMATS[key]


def expected_mip_count(width: int, height: int) -> int:
    if width <= 0 or height <= 0:
        raise ValueError(f"Invalid texture dimensions: {width}x{height}")
    return int(math.floor(math.log2(max(width, height)))) + 1


def mip_dimensions(width: int, height: int, level: int) -> tuple[int, int]:
    return max(1, width >> level), max(1, height >> level)


def expected_astc_level_bytes(width: int, height: int, block_w: int, block_h: int) -> int:
    blocks_x = (width + block_w - 1) // block_w
    blocks_y = (height + block_h - 1) // block_h
    return blocks_x * blocks_y * ASTC_BLOCK_BYTES


def find_astcenc(explicit_bin: str | Path | None = None) -> str | None:
    if explicit_bin is not None:
        path = Path(explicit_bin)
        if path.is_file():
            return str(path)
        found = shutil.which(str(explicit_bin))
        if found:
            return found
        return None
    for candidate in ASTCENC_CANDIDATES:
        found = shutil.which(candidate)
        if found:
            return found
    return None


def _align_up(value: int, alignment: int) -> int:
    return (value + alignment - 1) & ~(alignment - 1)


def build_astc_dfd(spec: AstcFormatSpec) -> bytes:
    """Build a Khronos KTX2 Basic Data Format Descriptor (44 bytes) for ASTC LDR."""
    transfer = KHR_DF_TRANSFER_SRGB if spec.srgb else KHR_DF_TRANSFER_LINEAR
    descriptor_block_size = 40  # 24-byte header + 16-byte single ASTC sample
    total_size = 4 + descriptor_block_size

    # Header words (24 bytes):
    # word0: vendorId (17b) | descriptorType (15b)
    # word1: versionNumber (16b) | descriptorBlockSize (16b)
    # word2: colorModel (8b) | colorPrimaries (8b) | transferFunction (8b) | flags (8b)
    # word3: texelBlockDimension0..3 (4 x 8b, stored as dim - 1)
    # word4: bytesPlane0..3 (4 x 8b) -> bytesPlane0 = 16
    # word5: bytesPlane4..7 (4 x 8b) -> 0
    header = struct.pack(
        "<IIHHBBBBBBBBIIIIII",
        total_size,
        (KHR_DF_KHR_DESCRIPTORTYPE_BASICFORMAT << 17) | KHR_DF_VENDORID_KHRONOS,
        KHR_DF_VERSION_NUMBER,
        descriptor_block_size,
        KHR_DF_MODEL_ASTC,
        KHR_DF_PRIMARIES_BT709,
        transfer,
        KHR_DF_FLAG_ALPHA_STRAIGHT,
        spec.block_w - 1,
        spec.block_h - 1,
        0,
        0,
        ASTC_BLOCK_BYTES,  # bytesPlane0..3 (packed as uint32: 16 in low byte)
        0,                 # bytesPlane4..7
        # Single sample (16 bytes): bitOffset=0, bitLength=127, channelType=0 (RGBA),
        # samplePositions=0, lower=0, upper=0xFFFFFFFF.
        (127 << 16) | 0,
        0,
        0,
        0xFFFFFFFF,
    )
    assert len(header) == total_size
    return header


def encode_astc_void_extent_rgba(
    rgba_bytes: bytes,
    width: int,
    height: int,
    block_w: int,
    block_h: int,
) -> bytes:
    """Pure-Python fallback producing spec-valid 2D LDR ASTC void-extent blocks.

    Each block stores the average RGBA color of its texels as a valid ASTC LDR
    constant-color (void-extent) block:
      - bytes 0..7: 0xFC, 0xFD, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF
      - bytes 8..15: uint16le (R, G, B, A) in UNORM16 (c * 257).

    Intended for unit tests and environments without `astcenc`. For real remaster
    quality on Colab, always encode with `astcenc`.
    """
    expected_rgba = width * height * 4
    if len(rgba_bytes) != expected_rgba:
        raise ValueError(f"Expected {expected_rgba} RGBA bytes for {width}x{height}, got {len(rgba_bytes)}")

    arr = np.frombuffer(rgba_bytes, dtype=np.uint8).reshape((height, width, 4))
    blocks_x = (width + block_w - 1) // block_w
    blocks_y = (height + block_h - 1) // block_h

    pad_w = blocks_x * block_w - width
    pad_h = blocks_y * block_h - height
    if pad_w > 0 or pad_h > 0:
        arr = np.pad(arr, ((0, pad_h), (0, pad_w), (0, 0)), mode="edge")

    # Reshape into (blocks_y, blocks_x, block_h * block_w, 4) and average per block.
    blocks = arr.reshape(blocks_y, block_h, blocks_x, block_w, 4).transpose(0, 2, 1, 3, 4)
    mean_rgba = np.rint(blocks.mean(axis=(2, 3))).astype(np.uint16)
    unorm16 = (mean_rgba << 8) | mean_rgba  # exact 8-bit -> 16-bit UNORM expansion

    num_blocks = blocks_x * blocks_y
    out = np.empty((num_blocks, 16), dtype=np.uint8)
    # Void-extent 2D LDR header with all coords = 0x1FFF (no extent, constant color).
    out[:, 0] = 0xFC
    out[:, 1] = 0xFD
    out[:, 2:8] = 0xFF
    out[:, 8:16] = unorm16.reshape(num_blocks, 4).astype("<u2").view(np.uint8)
    return out.tobytes()


def encode_image_level_astc(
    image: Image.Image,
    block_size: str = "4x4",
    *,
    srgb: bool = False,
    quality: str = "medium",
    astcenc_bin: str | Path | None = None,
    allow_fallback: bool = False,
) -> bytes:
    """Encode a single RGBA PIL Image into raw ASTC blocks."""
    spec = get_astc_spec(block_size, srgb=srgb)
    rgba_img = image.convert("RGBA")
    width, height = rgba_img.size
    expected_len = expected_astc_level_bytes(width, height, spec.block_w, spec.block_h)

    binary = find_astcenc(astcenc_bin)
    if binary is None:
        if not allow_fallback:
            raise FileNotFoundError(
                "astcenc binary not found in PATH. Install ARM astc-encoder "
                "(e.g. from https://github.com/ARM-software/astc-encoder/releases) "
                "or pass allow_fallback=True for test-only void-extent blocks."
            )
        return encode_astc_void_extent_rgba(rgba_img.tobytes(), width, height, spec.block_w, spec.block_h)

    q_flag = QUALITY_FLAGS.get(quality.lower())
    if q_flag is None:
        raise ValueError(f"Unsupported astcenc quality {quality!r}; expected one of {sorted(QUALITY_FLAGS)}")

    mode_flag = "-cs" if spec.srgb else "-cl"
    with tempfile.TemporaryDirectory(prefix="gt4_astc_") as tmpdir:
        in_png = Path(tmpdir) / "in.png"
        out_astc = Path(tmpdir) / "out.astc"
        rgba_img.save(in_png, format="PNG")
        cmd = [binary, mode_flag, str(in_png), str(out_astc), spec.name, q_flag, "-silent"]
        proc = subprocess.run(cmd, capture_output=True, text=True, check=False)
        if proc.returncode != 0:
            raise RuntimeError(
                f"astcenc failed (exit {proc.returncode}): {proc.stderr.strip() or proc.stdout.strip()}"
            )
        raw = out_astc.read_bytes()

    if len(raw) < ASTC_FILE_HEADER_SIZE or raw[:4] != ASTC_FILE_MAGIC:
        raise RuntimeError("astcenc produced invalid .astc header")
    payload = raw[ASTC_FILE_HEADER_SIZE:]
    if len(payload) != expected_len:
        raise RuntimeError(
            f"astcenc payload mismatch for {width}x{height} {spec.name}: "
            f"expected {expected_len} bytes, got {len(payload)}"
        )
    return payload


def downscale_rgba_premultiplied(image: Image.Image, dst_w: int, dst_h: int) -> Image.Image:
    """Resize RGBA using premultiplied alpha to avoid dark halos on transparent edges."""
    rgba = image.convert("RGBA")
    if rgba.size == (dst_w, dst_h):
        return rgba
    arr = np.asarray(rgba, dtype=np.float32)
    alpha = arr[:, :, 3:4] / 255.0
    if np.all(alpha >= 1.0):
        return rgba.resize((dst_w, dst_h), Image.Resampling.LANCZOS)

    premult = np.empty_like(arr)
    premult[:, :, :3] = arr[:, :, :3] * alpha
    premult[:, :, 3] = arr[:, :, 3]

    premult_img = Image.fromarray(np.clip(np.rint(premult), 0, 255).astype(np.uint8), mode="RGBA")
    resized = np.asarray(premult_img.resize((dst_w, dst_h), Image.Resampling.LANCZOS), dtype=np.float32)

    out_a = resized[:, :, 3:4]
    out_rgb = np.zeros_like(resized[:, :, :3])
    mask = out_a[:, :, 0] > 0.5
    out_rgb[mask] = np.clip((resized[:, :, :3][mask] * 255.0) / out_a[mask], 0.0, 255.0)

    out = np.empty((dst_h, dst_w, 4), dtype=np.uint8)
    out[:, :, :3] = np.rint(out_rgb).astype(np.uint8)
    out[:, :, 3] = np.clip(np.rint(resized[:, :, 3]), 0, 255).astype(np.uint8)
    return Image.fromarray(out, mode="RGBA")


_CASTANO_SUBSAMPLES = (0.125, 0.375, 0.625, 0.875)


def _bilinear_alpha_coverage(alpha_f: np.ndarray, alpha_cutoff: float) -> float:
    """Evaluate alpha-test coverage using Castaño's 4x4 bilinear sub-texel grid (matches GPU linear filtering)."""
    if alpha_f.size == 0:
        return 0.0
    if float(alpha_f.min()) >= alpha_cutoff:
        return 1.0
    if float(alpha_f.max()) < alpha_cutoff:
        return 0.0

    # Clamp-to-edge neighbor arrays for bilinear interpolation across texel centers.
    a00 = alpha_f
    a10 = np.empty_like(alpha_f)
    a10[:, :-1] = alpha_f[:, 1:]
    a10[:, -1] = alpha_f[:, -1]

    a01 = np.empty_like(alpha_f)
    a01[:-1, :] = alpha_f[1:, :]
    a01[-1, :] = alpha_f[-1, :]

    a11 = np.empty_like(alpha_f)
    a11[:-1, :-1] = alpha_f[1:, 1:]
    a11[:-1, -1] = alpha_f[1:, -1]
    a11[-1, :-1] = alpha_f[-1, 1:]
    a11[-1, -1] = alpha_f[-1, -1]

    hits = 0
    for u in _CASTANO_SUBSAMPLES:
        iu = 1.0 - u
        top = iu * a00 + u * a10
        bot = iu * a01 + u * a11
        for v in _CASTANO_SUBSAMPLES:
            hits += int(np.count_nonzero(((1.0 - v) * top + v * bot) >= alpha_cutoff))
    return hits / float(alpha_f.size * len(_CASTANO_SUBSAMPLES) * len(_CASTANO_SUBSAMPLES))


def alpha_coverage(image: Image.Image, alpha_cutoff: float = 0.5) -> float:
    """Return GPU-equivalent bilinear alpha-test coverage fraction at `alpha_cutoff`."""
    arr = np.asarray(image.convert("RGBA"), dtype=np.uint8)
    alpha_f = arr[:, :, 3].astype(np.float32) / 255.0
    return _bilinear_alpha_coverage(alpha_f, alpha_cutoff)


def preserve_alpha_coverage(
    mip_image: Image.Image,
    target_coverage: float,
    alpha_cutoff: float = 0.5,
    *,
    max_scale: float = 16.0,
    iterations: int = 16,
) -> Image.Image:
    """Scale mip alpha channel (Castaño method) so bilinear coverage at alpha_cutoff matches mip 0.

    Prevents alpha-tested MASK geometry (fences, foliage, trees) from thinning out and vanishing
    at distance when Lanczos downscaling averages thin opaque features with transparent neighbors.
    """
    if not (0.0 < alpha_cutoff < 1.0) or not (0.0 < target_coverage < 1.0):
        return mip_image

    rgba = mip_image.convert("RGBA")
    arr = np.asarray(rgba, dtype=np.uint8)
    alpha_u8 = arr[:, :, 3].astype(np.float32)
    if float(alpha_u8.max()) <= 0.0:
        return rgba

    cur_cov = _bilinear_alpha_coverage(alpha_u8 / 255.0, alpha_cutoff)
    if abs(cur_cov - target_coverage) <= 1e-4:
        return rgba

    if cur_cov < target_coverage:
        lo, hi = 1.0, max(1.0, float(max_scale))
    else:
        lo, hi = 0.0, 1.0

    best_scale = 1.0
    best_err = abs(cur_cov - target_coverage)

    for _ in range(iterations):
        mid = 0.5 * (lo + hi)
        scaled_f = np.clip(np.rint(alpha_u8 * mid), 0.0, 255.0) / 255.0
        cov = _bilinear_alpha_coverage(scaled_f, alpha_cutoff)
        err = abs(cov - target_coverage)
        if err < best_err - 1e-9 or (abs(err - best_err) <= 1e-9 and abs(mid - 1.0) < abs(best_scale - 1.0)):
            best_err = err
            best_scale = mid
        if cov < target_coverage:
            lo = mid
        else:
            hi = mid

    if abs(best_scale - 1.0) <= 1e-4:
        return rgba

    out = arr.copy()
    out[:, :, 3] = np.clip(np.rint(alpha_u8 * best_scale), 0.0, 255.0).astype(np.uint8)
    return Image.fromarray(out, mode="RGBA")


def is_alpha_cutout(image: Image.Image) -> bool:
    """Return True only for real cutouts (min_a == 0 and max_a >= 250).

    PS2/GT4 textures often carry partial alpha (max_a < 250) for reflectivity or soft foliage
    weights; running alpha-coverage rescaling on them blows up mip alpha and causes mip popping.
    """
    arr = np.asarray(image.convert("RGBA"), dtype=np.uint8)
    if arr.size == 0:
        return False
    alpha = arr[:, :, 3]
    return int(alpha.min()) == 0 and int(alpha.max()) >= 250


def build_mip_chain(
    image: Image.Image,
    *,
    alpha_cutoff: float | None = 0.5,
) -> list[Image.Image]:
    """Generate a full mipmap chain from base resolution down to 1x1.

    When `alpha_cutoff` is set (default 0.5) and mip 0 is a real cutout (`min_a == 0` and
    `max_a >= 250`) with partial coverage (0 < coverage < 1), each downscaled mip level applies
    Castaño alpha-coverage preservation while keeping the underlying premultiplied chain unscaled.
    """
    base = image.convert("RGBA")
    w, h = base.size
    levels = [base]

    target_cov: float | None = None
    if alpha_cutoff is not None and 0.0 < alpha_cutoff < 1.0 and is_alpha_cutout(base):
        cov0 = alpha_coverage(base, alpha_cutoff)
        if 0.0 < cov0 < 1.0:
            target_cov = cov0

    cur = base
    while w > 1 or h > 1:
        w = max(1, w >> 1)
        h = max(1, h >> 1)
        cur = downscale_rgba_premultiplied(cur, w, h)
        if target_cov is not None and alpha_cutoff is not None:
            levels.append(preserve_alpha_coverage(cur, target_cov, alpha_cutoff))
        else:
            levels.append(cur)
    return levels


def write_ktx2(
    levels: Sequence[bytes],
    width: int,
    height: int,
    block_size: str = "4x4",
    *,
    srgb: bool = False,
) -> bytes:
    """Serialize pre-encoded ASTC mip levels (level 0 = base) into a KTX2 v2 byte buffer."""
    spec = get_astc_spec(block_size, srgb=srgb)
    if width <= 0 or height <= 0 or width > KTX2_MAX_DIMENSION or height > KTX2_MAX_DIMENSION:
        raise ValueError(f"Invalid dimensions: {width}x{height} (must be 1..{KTX2_MAX_DIMENSION})")
    if not levels:
        raise ValueError("levels must contain at least level 0")
    max_levels = expected_mip_count(width, height)
    if len(levels) > max_levels:
        raise ValueError(f"Too many mip levels ({len(levels)}) for {width}x{height} (max {max_levels})")

    for i, data in enumerate(levels):
        lw, lh = mip_dimensions(width, height, i)
        expected = expected_astc_level_bytes(lw, lh, spec.block_w, spec.block_h)
        if len(data) != expected:
            raise ValueError(
                f"Mip level {i} ({lw}x{lh}) byte length mismatch: expected {expected}, got {len(data)}"
            )

    level_count = len(levels)
    dfd = build_astc_dfd(spec)
    dfd_offset = KTX2_HEADER_SIZE + level_count * KTX2_LEVEL_ENTRY_SIZE
    dfd_length = len(dfd)

    # KTX2 spec: mip levels are stored smallest-to-largest in the file, each aligned to
    # lcm(texelBlockSize=16, 4) = 16 bytes. levelIndex[i] points to mip level i.
    cursor = _align_up(dfd_offset + dfd_length, ASTC_BLOCK_BYTES)
    level_offsets = [0] * level_count
    level_chunks: list[tuple[int, bytes]] = []
    for i in range(level_count - 1, -1, -1):
        cursor = _align_up(cursor, ASTC_BLOCK_BYTES)
        level_offsets[i] = cursor
        level_chunks.append((cursor, levels[i]))
        cursor += len(levels[i])

    header = struct.pack(
        "<12sIIIIIIIIIIIIIQQ",
        KTX2_MAGIC,
        spec.vk_format,
        1,                          # typeSize = 1 for block-compressed formats
        width,
        height,
        0,                          # pixelDepth (2D texture)
        0,                          # layerCount (non-array)
        1,                          # faceCount (2D, non-cubemap)
        level_count,
        KTX2_SUPERCOMPRESSION_NONE, # supercompressionScheme = 0
        dfd_offset,
        dfd_length,
        0,                          # kvdByteOffset
        0,                          # kvdByteLength
        0,                          # sgdByteOffset
        0,                          # sgdByteLength
    )
    assert len(header) == KTX2_HEADER_SIZE

    out = bytearray(cursor)
    out[0:KTX2_HEADER_SIZE] = header

    pos = KTX2_HEADER_SIZE
    for i in range(level_count):
        blen = len(levels[i])
        struct.pack_into("<QQQ", out, pos, level_offsets[i], blen, blen)
        pos += KTX2_LEVEL_ENTRY_SIZE

    out[dfd_offset : dfd_offset + dfd_length] = dfd
    for off, chunk in level_chunks:
        out[off : off + len(chunk)] = chunk

    return bytes(out)


def image_to_ktx2(
    image: Image.Image,
    block_size: str = "4x4",
    *,
    srgb: bool = False,
    quality: str = "medium",
    astcenc_bin: str | Path | None = None,
    allow_fallback: bool = False,
    generate_mipmaps: bool = True,
    alpha_cutoff: float | None = 0.5,
) -> bytes:
    """Convert a PIL Image to a complete KTX2 v2 ASTC 4x4/6x6 byte payload with mipmaps."""
    base = image.convert("RGBA")
    effective_block_size = block_size
    effective_quality = quality
    if is_alpha_cutout(base):
        effective_block_size = "4x4"
        if effective_quality.lower() in ("fastest", "fast"):
            effective_quality = "medium"
    mip_images = build_mip_chain(base, alpha_cutoff=alpha_cutoff) if generate_mipmaps else [base]
    encoded = [
        encode_image_level_astc(
            mip,
            block_size=effective_block_size,
            srgb=srgb,
            quality=effective_quality,
            astcenc_bin=astcenc_bin,
            allow_fallback=allow_fallback,
        )
        for mip in mip_images
    ]
    return write_ktx2(encoded, base.width, base.height, block_size=effective_block_size, srgb=srgb)


def parse_ktx2_header(data: bytes) -> dict:
    """Parse and strictly validate a KTX2 v2 ASTC buffer (used for verification & tests)."""
    if len(data) < KTX2_HEADER_SIZE:
        raise ValueError(f"KTX2 buffer too small ({len(data)} bytes)")

    fields = struct.unpack_from("<12sIIIIIIIIIIIIIQQ", data, 0)
    magic = fields[0]
    if magic != KTX2_MAGIC:
        raise ValueError(f"Invalid KTX2 magic: {magic!r}")

    (
        _magic,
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

    if vk_format not in VK_FORMAT_TO_SPEC:
        raise ValueError(f"Unsupported vkFormat: {vk_format}")
    if supercompression != KTX2_SUPERCOMPRESSION_NONE:
        raise ValueError(f"Unsupported supercompressionScheme: {supercompression}")
    if (
        pixel_width == 0
        or pixel_height == 0
        or pixel_width > KTX2_MAX_DIMENSION
        or pixel_height > KTX2_MAX_DIMENSION
        or pixel_depth != 0
    ):
        raise ValueError(f"Invalid 2D dimensions: {pixel_width}x{pixel_height}x{pixel_depth}")
    if layer_count != 0 or face_count != 1:
        raise ValueError(f"Expected non-array 2D texture (layerCount=0, faceCount=1), got {layer_count}, {face_count}")
    if level_count == 0 or level_count > expected_mip_count(pixel_width, pixel_height):
        raise ValueError(f"Invalid levelCount: {level_count}")

    level_index_end = KTX2_HEADER_SIZE + level_count * KTX2_LEVEL_ENTRY_SIZE
    if len(data) < level_index_end:
        raise ValueError("Truncated KTX2 levelIndex")
    if dfd_offset + dfd_length > len(data):
        raise ValueError("DFD out of bounds")

    spec = VK_FORMAT_TO_SPEC[vk_format]
    levels: list[dict] = []
    for i in range(level_count):
        off, blen, ulen = struct.unpack_from("<QQQ", data, KTX2_HEADER_SIZE + i * KTX2_LEVEL_ENTRY_SIZE)
        lw, lh = mip_dimensions(pixel_width, pixel_height, i)
        expected = expected_astc_level_bytes(lw, lh, spec.block_w, spec.block_h)
        if blen != expected or ulen != expected:
            raise ValueError(
                f"Mip {i} ({lw}x{lh}) length mismatch: got ({blen}, {ulen}), expected {expected}"
            )
        if off + blen > len(data):
            raise ValueError(f"Mip {i} data out of bounds: {off}+{blen} > {len(data)}")
        levels.append(
            {
                "level": i,
                "width": lw,
                "height": lh,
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


def write_ktx2_file(
    output_path: str | Path,
    image: Image.Image,
    block_size: str = "4x4",
    *,
    srgb: bool = False,
    quality: str = "medium",
    astcenc_bin: str | Path | None = None,
    allow_fallback: bool = False,
    generate_mipmaps: bool = True,
    alpha_cutoff: float | None = 0.5,
) -> int:
    """Encode `image` to KTX2 ASTC and write to `output_path`. Returns bytes written."""
    payload = image_to_ktx2(
        image,
        block_size=block_size,
        srgb=srgb,
        quality=quality,
        astcenc_bin=astcenc_bin,
        allow_fallback=allow_fallback,
        generate_mipmaps=generate_mipmaps,
        alpha_cutoff=alpha_cutoff,
    )
    out = Path(output_path)
    out.parent.mkdir(parents=True, exist_ok=True)
    out.write_bytes(payload)
    return len(payload)


def iter_expected_mip_sizes(width: int, height: int) -> Iterable[tuple[int, int]]:
    for i in range(expected_mip_count(width, height)):
        yield mip_dimensions(width, height, i)
