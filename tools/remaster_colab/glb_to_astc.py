#!/usr/bin/env python3
"""Convert embedded PNG/JPEG textures inside a binary glTF 2.0 (.glb) to KTX2 ASTC with mipmaps.

Preserves 100% of geometry, accessors, nodes, materials, samplers, and non-image buffer views
while replacing embedded PNG/JPEG images with GPU-compressed KTX2 ASTC 4x4 (cars/UI) or
ASTC 6x6 (tracks) encoded via `astcenc` with full mipmap chains.

Aligned 1:1 with gt3r/gt4r's native GLB KTX2 loaders:
  - engine/gt3r/src/formats/model/gltf.cpp
  - src/gt4r/formats/course/gltf_course.cpp
  - engine/gt3r/src/formats/ktx2.{h,cpp}

Examples:
    # Track (ASTC 6x6, ~89% VRAM reduction on Quest 3)
    python tools/remaster_colab/glb_to_astc.py interlagos.glb -o interlagos_astc.glb --profile track

    # Car (ASTC 4x4, higher detail)
    python tools/remaster_colab/glb_to_astc.py renault_f1_team_r26.glb -o renault_astc.glb --profile car

    # Dual Quest 3 (KTX2) + Desktop (PNG fallback via KHR_texture_basisu)
    python tools/remaster_colab/glb_to_astc.py spa.glb -o spa_dual.glb --profile track --keep-png-fallback
"""

from __future__ import annotations

import argparse
import base64
from concurrent.futures import ThreadPoolExecutor
from dataclasses import dataclass
import io
import json
import os
from pathlib import Path
import struct
import sys
import tempfile
from typing import Any

from PIL import Image

TOOL_DIR = Path(__file__).resolve().parent
if str(TOOL_DIR) not in sys.path:
    sys.path.insert(0, str(TOOL_DIR))

import ktx2_writer  # noqa: E402

GLB_MAGIC = b"glTF"
GLB_VERSION = 2
CHUNK_JSON = 0x4E4F534A
CHUNK_BIN = 0x004E4942

PROFILE_BLOCK_SIZES = {
    "track": "6x6",
    "car": "4x4",
    "ui": "4x4",
}


@dataclass
class ConversionStats:
    total_images: int = 0
    converted_images: int = 0
    kept_ktx2_images: int = 0
    skipped_images: int = 0
    input_bytes: int = 0
    output_bytes: int = 0
    vram_before_bytes: int = 0
    vram_after_bytes: int = 0


def _align_up(value: int, alignment: int) -> int:
    return (value + alignment - 1) & ~(alignment - 1)


def parse_glb(data: bytes) -> tuple[dict[str, Any], bytes]:
    if len(data) < 20 or data[:4] != GLB_MAGIC:
        raise ValueError("Not a valid binary glTF (.glb) file")
    version, total_length = struct.unpack_from("<II", data, 4)
    if version != GLB_VERSION:
        raise ValueError(f"Unsupported glTF version {version} (expected 2)")
    if total_length > len(data):
        raise ValueError(f"Truncated GLB: header says {total_length} bytes, got {len(data)}")

    doc: dict[str, Any] | None = None
    bin_chunk = b""
    offset = 12
    while offset + 8 <= total_length:
        chunk_len, chunk_type = struct.unpack_from("<II", data, offset)
        offset += 8
        if offset + chunk_len > total_length:
            raise ValueError("Truncated GLB chunk")
        chunk_body = data[offset : offset + chunk_len]
        if chunk_type == CHUNK_JSON and doc is None:
            doc = json.loads(chunk_body.decode("utf-8"))
        elif chunk_type == CHUNK_BIN and not bin_chunk:
            bin_chunk = chunk_body
        offset += _align_up(chunk_len, 4)

    if not isinstance(doc, dict):
        raise ValueError("GLB is missing a valid JSON chunk")
    return doc, bin_chunk


def build_glb(doc: dict[str, Any], bin_data: bytes) -> bytes:
    json_bytes = json.dumps(doc, separators=(",", ":"), ensure_ascii=False).encode("utf-8")
    json_pad = (-len(json_bytes)) % 4
    if json_pad:
        json_bytes += b" " * json_pad

    bin_pad = (-len(bin_data)) % 4
    if bin_pad:
        bin_data = bin_data + (b"\x00" * bin_pad)

    total_len = 12 + 8 + len(json_bytes) + (8 + len(bin_data) if bin_data else 0)
    parts = [
        struct.pack("<4sII", GLB_MAGIC, GLB_VERSION, total_len),
        struct.pack("<II", len(json_bytes), CHUNK_JSON),
        json_bytes,
    ]
    if bin_data:
        parts.append(struct.pack("<II", len(bin_data), CHUNK_BIN))
        parts.append(bin_data)
    return b"".join(parts)


def _extract_image_bytes(
    image_def: dict[str, Any],
    buffer_views: list[dict[str, Any]],
    bin_data: bytes,
) -> bytes | None:
    if "bufferView" in image_def:
        bv_idx = int(image_def["bufferView"])
        if bv_idx < 0 or bv_idx >= len(buffer_views):
            raise ValueError(f"Image references invalid bufferView {bv_idx}")
        bv = buffer_views[bv_idx]
        if int(bv.get("buffer", 0)) != 0:
            return None
        off = int(bv.get("byteOffset", 0))
        length = int(bv["byteLength"])
        return bin_data[off : off + length]

    uri = image_def.get("uri", "")
    if isinstance(uri, str) and uri.startswith("data:") and ";base64," in uri:
        return base64.b64decode(uri.split(";base64,", 1)[1])
    return None


def _rgba_vram_with_mips(width: int, height: int) -> int:
    total = 0
    for lw, lh in ktx2_writer.iter_expected_mip_sizes(width, height):
        total += lw * lh * 4
    return total


def _ktx2_vram_bytes(ktx2_bytes: bytes) -> int:
    info = ktx2_writer.parse_ktx2_header(ktx2_bytes)
    return sum(lv["byteLength"] for lv in info["levels"])


def _cap_dimensions(img: Image.Image, max_dim: int) -> Image.Image:
    if max_dim <= 0:
        return img
    w, h = img.size
    longest = max(w, h)
    if longest <= max_dim:
        return img
    scale = max_dim / float(longest)
    dst_w = max(1, int(round(w * scale)))
    dst_h = max(1, int(round(h * scale)))
    return ktx2_writer.downscale_rgba_premultiplied(img, dst_w, dst_h)


def convert_glb_bytes(
    glb_bytes: bytes,
    *,
    block_size: str = "6x6",
    srgb: bool = False,
    quality: str = "medium",
    max_dim: int = ktx2_writer.KTX2_MAX_DIMENSION,
    generate_mipmaps: bool = True,
    keep_png_fallback: bool = False,
    astcenc_bin: str | Path | None = None,
    allow_fallback: bool = False,
    workers: int = 1,
) -> tuple[bytes, ConversionStats]:
    """Convert embedded images in a GLB byte buffer to KTX2 ASTC, keeping geometry 100% intact."""
    doc, bin_data = parse_glb(glb_bytes)
    stats = ConversionStats(input_bytes=len(glb_bytes))

    images: list[dict[str, Any]] = doc.get("images") or []
    buffer_views: list[dict[str, Any]] = doc.get("bufferViews") or []
    accessors: list[dict[str, Any]] = doc.get("accessors") or []
    textures: list[dict[str, Any]] = doc.get("textures") or []
    stats.total_images = len(images)

    if not images:
        stats.output_bytes = len(glb_bytes)
        return glb_bytes, stats

    # Find which bufferViews are strictly non-image (geometry/accessors/animations/skins)
    # so we never drop or alter any geometry data even if a malformed GLB shares views.
    image_views: set[int] = {
        int(im["bufferView"]) for im in images if "bufferView" in im
    }
    protected_views: set[int] = {
        int(ac["bufferView"]) for ac in accessors if "bufferView" in ac
    }
    for ac in accessors:
        sparse = ac.get("sparse")
        if isinstance(sparse, dict):
            for sub in ("indices", "values"):
                if isinstance(sparse.get(sub), dict) and "bufferView" in sparse[sub]:
                    protected_views.add(int(sparse[sub]["bufferView"]))

    # Decode & encode images (optionally in parallel when astcenc runs per image).
    @dataclass
    class ImageResult:
        index: int
        status: str  # "converted" | "kept_ktx2" | "skipped"
        ktx2_bytes: bytes | None = None
        fallback_png: bytes | None = None
        vram_before: int = 0
        vram_after: int = 0

    def process_one(idx: int) -> ImageResult:
        im = images[idx]
        raw = _extract_image_bytes(im, buffer_views, bin_data)
        if raw is None:
            return ImageResult(idx, "skipped")

        if raw.startswith(ktx2_writer.KTX2_MAGIC):
            vram = _ktx2_vram_bytes(raw)
            return ImageResult(idx, "kept_ktx2", ktx2_bytes=raw, vram_before=vram, vram_after=vram)

        pil_img = Image.open(io.BytesIO(raw)).convert("RGBA")
        orig_w, orig_h = pil_img.size
        vram_before = _rgba_vram_with_mips(orig_w, orig_h)

        capped = _cap_dimensions(pil_img, max_dim)
        ktx2_bytes = ktx2_writer.image_to_ktx2(
            capped,
            block_size=block_size,
            srgb=srgb,
            quality=quality,
            astcenc_bin=astcenc_bin,
            allow_fallback=allow_fallback,
            generate_mipmaps=generate_mipmaps,
        )
        vram_after = _ktx2_vram_bytes(ktx2_bytes)

        fallback_png: bytes | None = None
        if keep_png_fallback:
            buf = io.BytesIO()
            capped.save(buf, format="PNG")
            fallback_png = buf.getvalue()

        return ImageResult(
            idx,
            "converted",
            ktx2_bytes=ktx2_bytes,
            fallback_png=fallback_png,
            vram_before=vram_before,
            vram_after=vram_after,
        )

    max_workers = max(1, int(workers))
    if max_workers > 1 and len(images) > 1:
        with ThreadPoolExecutor(max_workers=max_workers) as pool:
            results = list(pool.map(process_one, range(len(images))))
    else:
        results = [process_one(i) for i in range(len(images))]

    # Rebuild BIN buffer: keep all non-image (and protected) bufferViews verbatim first,
    # then append the new KTX2 (and optional PNG fallback) payloads with clean alignment.
    new_bin = bytearray()
    old_to_new_bv: dict[int, int] = {}
    new_buffer_views: list[dict[str, Any]] = []

    def append_blob(payload: bytes, align: int = 4, extra_fields: dict[str, Any] | None = None) -> int:
        pad = _align_up(len(new_bin), align) - len(new_bin)
        if pad:
            new_bin.extend(b"\x00" * pad)
        off = len(new_bin)
        new_bin.extend(payload)
        bv_entry: dict[str, Any] = {
            "buffer": 0,
            "byteOffset": off,
            "byteLength": len(payload),
        }
        if extra_fields:
            for k, v in extra_fields.items():
                if k not in ("buffer", "byteOffset", "byteLength"):
                    bv_entry[k] = v
        idx = len(new_buffer_views)
        new_buffer_views.append(bv_entry)
        return idx

    for bv_idx, bv in enumerate(buffer_views):
        # Preserve every bufferView that isn't exclusively a replaced image.
        if bv_idx in image_views and bv_idx not in protected_views:
            # Check if every image referencing this view was converted/kept.
            ref_indices = [i for i, im in enumerate(images) if im.get("bufferView") == bv_idx]
            if all(results[i].status in ("converted", "kept_ktx2") for i in ref_indices):
                continue
        if int(bv.get("buffer", 0)) != 0:
            old_to_new_bv[bv_idx] = len(new_buffer_views)
            new_buffer_views.append(dict(bv))
            continue
        off = int(bv.get("byteOffset", 0))
        length = int(bv["byteLength"])
        old_to_new_bv[bv_idx] = append_blob(bin_data[off : off + length], align=4, extra_fields=bv)

    # Remap all accessor (and sparse) bufferView indices to the compacted bufferViews list.
    for ac in accessors:
        if "bufferView" in ac:
            ac["bufferView"] = old_to_new_bv[int(ac["bufferView"])]
        sparse = ac.get("sparse")
        if isinstance(sparse, dict):
            for sub in ("indices", "values"):
                if isinstance(sparse.get(sub), dict) and "bufferView" in sparse[sub]:
                    sparse[sub]["bufferView"] = old_to_new_bv[int(sparse[sub]["bufferView"])]

    # Remap skipped images whose bufferViews were kept.
    for res in results:
        if res.status == "skipped":
            stats.skipped_images += 1
            im = images[res.index]
            if "bufferView" in im and int(im["bufferView"]) in old_to_new_bv:
                im["bufferView"] = old_to_new_bv[int(im["bufferView"])]

    # Write KTX2 images (and optional PNG fallbacks for KHR_texture_basisu).
    ktx2_image_for_orig: dict[int, int] = {}
    any_ktx2 = False

    for res in results:
        if res.status not in ("converted", "kept_ktx2") or res.ktx2_bytes is None:
            continue
        any_ktx2 = True
        stats.vram_before_bytes += res.vram_before
        stats.vram_after_bytes += res.vram_after
        if res.status == "converted":
            stats.converted_images += 1
        else:
            stats.kept_ktx2_images += 1

        orig_im = images[res.index]
        ktx_bv = append_blob(res.ktx2_bytes, align=16)

        if keep_png_fallback and res.fallback_png is not None:
            # Keep original image slot as PNG fallback, append new image slot for KTX2.
            png_bv = append_blob(res.fallback_png, align=4)
            orig_im.pop("uri", None)
            orig_im["bufferView"] = png_bv
            orig_im["mimeType"] = "image/png"

            ktx_im: dict[str, Any] = {
                "bufferView": ktx_bv,
                "mimeType": "image/ktx2",
            }
            if "name" in orig_im:
                ktx_im["name"] = f"{orig_im['name']}_ktx2"
            ktx_img_idx = len(images)
            images.append(ktx_im)
            ktx2_image_for_orig[res.index] = ktx_img_idx
        else:
            # Replace image slot in-place with KTX2.
            orig_im.pop("uri", None)
            orig_im["bufferView"] = ktx_bv
            orig_im["mimeType"] = "image/ktx2"
            ktx2_image_for_orig[res.index] = res.index

    # Wire KHR_texture_basisu on textures referencing converted KTX2 images.
    if any_ktx2:
        for tex in textures:
            src_idx = tex.get("source")
            if src_idx is None:
                ext = tex.get("extensions") or {}
                basisu = ext.get("KHR_texture_basisu") or {}
                src_idx = basisu.get("source")
            if src_idx is None:
                continue
            src_idx = int(src_idx)
            if src_idx not in ktx2_image_for_orig:
                continue
            ktx_idx = ktx2_image_for_orig[src_idx]
            ext = tex.setdefault("extensions", {})
            ext["KHR_texture_basisu"] = {"source": ktx_idx}

        ext_used = doc.setdefault("extensionsUsed", [])
        if "KHR_texture_basisu" not in ext_used:
            ext_used.append("KHR_texture_basisu")

    doc["bufferViews"] = new_buffer_views
    doc["images"] = images
    if new_bin:
        while len(new_bin) % 4:
            new_bin.append(0)
        buffers = doc.get("buffers") or []
        if buffers:
            buffers[0] = {"byteLength": len(new_bin)}
        else:
            doc["buffers"] = [{"byteLength": len(new_bin)}]

    out_bytes = build_glb(doc, bytes(new_bin))
    stats.output_bytes = len(out_bytes)
    return out_bytes, stats


def convert_glb_file(
    input_path: Path,
    output_path: Path,
    **kwargs: Any,
) -> ConversionStats:
    raw = input_path.read_bytes()
    out_bytes, stats = convert_glb_bytes(raw, **kwargs)
    output_path.parent.mkdir(parents=True, exist_ok=True)
    if input_path.resolve() == output_path.resolve():
        with tempfile.NamedTemporaryFile(dir=output_path.parent, delete=False, suffix=".glb.tmp") as tmp:
            tmp.write(out_bytes)
            tmp_path = Path(tmp.name)
        os.replace(tmp_path, output_path)
    else:
        output_path.write_bytes(out_bytes)
    return stats


def _format_mb(n_bytes: int) -> str:
    return f"{n_bytes / (1024 * 1024):.2f} MB"


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(
        description="Convert embedded PNG/JPEG textures inside a .glb to KTX2 ASTC 4x4/6x6 with mipmaps."
    )
    parser.add_argument("input", type=Path, help="Input .glb file")
    parser.add_argument("-o", "--output", type=Path, default=None, help="Output .glb path (default: <stem>_astc.glb)")
    parser.add_argument("--in-place", action="store_true", help="Overwrite the input .glb atomically")
    parser.add_argument(
        "--profile",
        choices=sorted(PROFILE_BLOCK_SIZES),
        default="track",
        help="Preset ASTC block size: track=6x6, car=4x4, ui=4x4 (default: track)",
    )
    parser.add_argument("--block", choices=("4x4", "6x6"), default=None, help="Explicit ASTC block size override")
    parser.add_argument(
        "--quality",
        choices=sorted(ktx2_writer.QUALITY_FLAGS),
        default="medium",
        help="astcenc quality preset (default: medium)",
    )
    parser.add_argument(
        "--max-dim",
        type=int,
        default=ktx2_writer.KTX2_MAX_DIMENSION,
        help=f"Maximum texture dimension in pixels (default: {ktx2_writer.KTX2_MAX_DIMENSION})",
    )
    parser.add_argument("--srgb", action="store_true", help="Encode ASTC as SRGB instead of UNORM")
    parser.add_argument("--no-mipmaps", action="store_true", help="Disable mipmap chain generation")
    parser.add_argument(
        "--keep-png-fallback",
        action="store_true",
        help="Keep PNG fallback in textures[].source alongside KHR_texture_basisu KTX2",
    )
    parser.add_argument("--astcenc", type=Path, default=None, help="Explicit path to astcenc binary")
    parser.add_argument(
        "--allow-fallback",
        action="store_true",
        help="Allow pure-Python void-extent ASTC fallback when astcenc is unavailable (tests only)",
    )
    parser.add_argument(
        "--workers",
        type=int,
        default=min(8, os.cpu_count() or 1),
        help="Parallel worker threads for astcenc encoding (default: min(8, cpu_count))",
    )
    args = parser.parse_args(argv)

    if args.in_place and args.output is not None:
        parser.error("Use either --output or --in-place, not both")

    output_path = args.input if args.in_place else (args.output or args.input.with_name(f"{args.input.stem}_astc.glb"))
    block_size = args.block or PROFILE_BLOCK_SIZES[args.profile]

    stats = convert_glb_file(
        args.input,
        output_path,
        block_size=block_size,
        srgb=args.srgb,
        quality=args.quality,
        max_dim=args.max_dim,
        generate_mipmaps=not args.no_mipmaps,
        keep_png_fallback=args.keep_png_fallback,
        astcenc_bin=args.astcenc,
        allow_fallback=args.allow_fallback,
        workers=args.workers,
    )

    vram_pct = (
        (1.0 - stats.vram_after_bytes / stats.vram_before_bytes) * 100.0
        if stats.vram_before_bytes > 0
        else 0.0
    )
    print(
        f"Converted {args.input.name} -> {output_path.name} (ASTC {block_size}, "
        f"images: {stats.converted_images} converted, {stats.kept_ktx2_images} already KTX2, "
        f"{stats.skipped_images} skipped)"
    )
    print(f"  GLB size : {_format_mb(stats.input_bytes)} -> {_format_mb(stats.output_bytes)}")
    print(
        f"  Est VRAM : {_format_mb(stats.vram_before_bytes)} -> {_format_mb(stats.vram_after_bytes)} "
        f"(-{vram_pct:.1f}%)"
    )
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
