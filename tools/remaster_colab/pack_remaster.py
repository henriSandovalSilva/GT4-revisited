"""Offline GT4 texture remaster & KTX2 ASTC packer for Meta Quest 3.

Pipeline per extracted texture (`gt4tool textures <disc> <dir>`):
1. Filter out animated CLUT textures (`*-anim-*.png`) so track lights/signs keep animating.
2. Separate RGB and Alpha, bleeding opaque edge colors into transparent pixels (inpaint)
   so AI upscalers (Real-ESRGAN / 4x-UltraSharp) never create dark/colored halos.
3. Run optional AI upscaler callback on clean RGB and upscale Alpha cleanly, then recombine.
4. Apply smart resolution cap (aspect-ratio preserving, premultiplied-alpha Lanczos downscale):
   - UI / HUD / cars: ASTC 4x4 (default cap 2048px)
   - Tracks / asphalt / sky: ASTC 6x6 (default cap 1024px)
5. Encode full mipmap chain into KTX2 v2 ASTC (`vkFormat` 157 / 165, `supercompressionScheme` 0)
   and package into a Quest 3 ready mod `.zip` with `mod.ini`.
"""

from __future__ import annotations

import argparse
import concurrent.futures
import json
import re
import sys
import zipfile
from dataclasses import dataclass, field
from pathlib import Path
from typing import Callable

import numpy as np
from PIL import Image

try:
    from .ktx2_writer import (
        downscale_rgba_premultiplied,
        find_astcenc,
        image_to_ktx2,
    )
except ImportError:
    from ktx2_writer import (
        downscale_rgba_premultiplied,
        find_astcenc,
        image_to_ktx2,
    )

# Mirrors gt3r::texture_pack::key_in_file_name:
# "<16 hex digits>.png" or "<prefix><sep><16 hex digits>.png" where sep in "-_. "
_KEY_RE = re.compile(r"(?:^|[-_. ])([0-9a-fA-F]{16})\.(?:png|ktx2)$", re.IGNORECASE)
# Matches Dump::add_file animated marker: "<set>-<tex>[-paintN]-anim-<16hex>.png"
_ANIM_RE = re.compile(r"(?:^|[-_./\\])anim-[0-9a-fA-F]{16}\.(?:png|ktx2)$", re.IGNORECASE)

_UI_CAR_HINTS = (
    "car/",
    "cars/",
    "wheel/",
    "wheels/",
    "rim/",
    "driver/",
    "figure/",
    "projects/",
    "menu/",
    "hud/",
    "font/",
    "race_display/",
    "loading/",
    "ui/",
    "piece/",
    "icon/",
)

_WORLD_TRACK_HINTS = (
    "crs/",
    "course/",
    "courses/",
    "track/",
    "tracks/",
    "sky/",
    "env/",
    "stage/",
    "pit/",
    "replay/",
    "bg/",
)


@dataclass(frozen=True)
class TextureProfile:
    category: str       # "ui_car" | "world"
    block_size: str     # "4x4" | "6x6"
    max_side: int       # e.g. 2048 or 1024


@dataclass
class PackConfig:
    mod_name: str = "GT4 Quest 3 AI Remaster (ASTC)"
    mod_version: str = "1.0.0"
    mod_author: str = "gt4-revisited remaster pipeline"
    mod_description: str = "AI-upscaled textures compressed in KTX2 ASTC 4x4/6x6 with pre-generated mipmaps."
    mod_priority: int = 10
    max_side_4x4: int = 2048
    max_side_6x6: int = 1024
    astc_quality: str = "medium"
    srgb: bool = False
    keep_png_fallback: bool = False
    inpaint_iterations: int = 8
    astcenc_bin: str | Path | None = None
    allow_fallback: bool = False
    workers: int = 1
    resume: bool = True


@dataclass
class PackStats:
    total_found: int = 0
    packed_4x4: int = 0
    packed_6x6: int = 0
    skipped_anim: int = 0
    skipped_non_keyed: int = 0
    skipped_existing: int = 0
    failed: int = 0
    ktx2_bytes: int = 0
    uncompressed_rgba_bytes: int = 0
    errors: list[str] = field(default_factory=list)

    @property
    def packed_total(self) -> int:
        return self.packed_4x4 + self.packed_6x6


UpscalerFn = Callable[[Image.Image], Image.Image]


def extract_texture_key(filename: str | Path) -> str | None:
    """Return the lowercase 16-hex texture key from a filename, or None if not keyed."""
    name = Path(filename).name
    match = _KEY_RE.search(name)
    return match.group(1).lower() if match else None


def should_skip_texture(path: str | Path) -> bool:
    """Return True if the texture is a CLUT-animated dump (`*-anim-<key>.png`).

    Replacing an animated CLUT texture freezes its runtime colour animation
    (track lights, animated signs, Pit/Start gantries).
    """
    name = Path(path).name
    return _ANIM_RE.search(name) is not None


def classify_texture(
    rel_path: str | Path,
    orig_size: tuple[int, int] | None = None,
    *,
    max_side_4x4: int = 2048,
    max_side_6x6: int = 1024,
) -> TextureProfile:
    """Choose ASTC block size (4x4 vs 6x6) and max resolution ceiling by asset category."""
    norm = Path(rel_path).as_posix().lower()
    name = Path(rel_path).name.lower()

    if any(hint in norm for hint in _UI_CAR_HINTS) or name.startswith("img"):
        return TextureProfile("ui_car", "4x4", max_side_4x4)
    if any(hint in norm for hint in _WORLD_TRACK_HINTS):
        return TextureProfile("world", "6x6", max_side_6x6)

    # Small untagged textures are typically decals/gauges/icons: keep sharp 4x4.
    if orig_size is not None and max(orig_size) <= 128:
        return TextureProfile("ui_car", "4x4", max_side_4x4)
    return TextureProfile("world", "6x6", max_side_6x6)


def inpaint_alpha_border(rgba: Image.Image, iterations: int = 8, alpha_threshold: int = 1) -> Image.Image:
    """Bleed opaque edge RGB colors into transparent pixels to prevent AI upscaler halos.

    Returns an RGB image whose opaque pixels are unchanged and whose transparent pixels
    carry the average RGB of their nearest opaque neighbors.
    """
    arr = np.asarray(rgba.convert("RGBA"), dtype=np.float32)
    rgb = arr[:, :, :3].copy()
    valid = arr[:, :, 3] >= alpha_threshold

    if np.all(valid) or not np.any(valid):
        return Image.fromarray(np.clip(np.rint(rgb), 0, 255).astype(np.uint8), mode="RGB")

    # Fast iterative 8-neighbor dilation averaging only already-valid neighbors.
    for _ in range(max(1, iterations)):
        missing = ~valid
        if not np.any(missing):
            break

        valid_f = valid.astype(np.float32)
        padded_rgb = np.pad(rgb * valid_f[:, :, None], ((1, 1), (1, 1), (0, 0)), mode="constant")
        padded_w = np.pad(valid_f, ((1, 1), (1, 1)), mode="constant")

        acc_rgb = np.zeros_like(rgb)
        acc_w = np.zeros_like(valid_f)
        h, w = valid.shape
        for dy in (0, 1, 2):
            for dx in (0, 1, 2):
                if dy == 1 and dx == 1:
                    continue
                acc_rgb += padded_rgb[dy : dy + h, dx : dx + w, :]
                acc_w += padded_w[dy : dy + h, dx : dx + w]

        fill_mask = missing & (acc_w > 0)
        if not np.any(fill_mask):
            break
        rgb[fill_mask] = acc_rgb[fill_mask] / acc_w[fill_mask, None]
        valid[fill_mask] = True

    # Any far-away transparent pixels still unfilled inherit global mean of opaque pixels.
    if not np.all(valid):
        mean_color = rgb[valid].mean(axis=0)
        rgb[~valid] = mean_color

    return Image.fromarray(np.clip(np.rint(rgb), 0, 255).astype(np.uint8), mode="RGB")


def upscale_rgba_clean(
    image: Image.Image,
    upscaler: UpscalerFn | None = None,
    *,
    inpaint_iterations: int = 8,
) -> Image.Image:
    """Upscale an RGBA texture without dark/color halos on transparent edges."""
    rgba = image.convert("RGBA")
    if upscaler is None:
        return rgba

    alpha_band = rgba.getchannel("A")
    alpha_extrema = alpha_band.getextrema()
    has_transparency = alpha_extrema[0] < 255

    if not has_transparency:
        up_rgb = upscaler(rgba.convert("RGB")).convert("RGB")
        full_alpha = Image.new("L", up_rgb.size, 255)
        return Image.merge("RGBA", (*up_rgb.split(), full_alpha))

    bled_rgb = inpaint_alpha_border(rgba, iterations=inpaint_iterations)
    up_rgb = upscaler(bled_rgb).convert("RGB")
    up_alpha = alpha_band.resize(up_rgb.size, Image.Resampling.LANCZOS)
    return Image.merge("RGBA", (*up_rgb.split(), up_alpha))


def apply_resolution_cap(image: Image.Image, max_side: int) -> Image.Image:
    """Downscale `image` if max(w, h) > max_side, preserving aspect ratio and clean alpha."""
    if max_side <= 0:
        return image.convert("RGBA")
    rgba = image.convert("RGBA")
    w, h = rgba.size
    longest = max(w, h)
    if longest <= max_side:
        return rgba
    scale = max_side / float(longest)
    dst_w = max(1, int(round(w * scale)))
    dst_h = max(1, int(round(h * scale)))
    return downscale_rgba_premultiplied(rgba, dst_w, dst_h)


def build_mod_ini(config: PackConfig) -> str:
    return (
        "[mod]\n"
        f"name = {config.mod_name}\n"
        f"version = {config.mod_version}\n"
        f"author = {config.mod_author}\n"
        f"description = {config.mod_description}\n"
        f"priority = {config.mod_priority}\n"
    )


def _process_one_texture(
    src_path: Path,
    rel_path: Path,
    textures_out_dir: Path,
    config: PackConfig,
    upscaler: UpscalerFn | None,
) -> tuple[str, int, int]:
    """Process one PNG and write `<rel_path>.ktx2`. Returns (block_size, ktx2_bytes, rgba_bytes)."""
    with Image.open(src_path) as opened:
        orig_rgba = opened.convert("RGBA")
        orig_size = orig_rgba.size

    profile = classify_texture(
        rel_path,
        orig_size=orig_size,
        max_side_4x4=config.max_side_4x4,
        max_side_6x6=config.max_side_6x6,
    )

    dst_ktx2 = textures_out_dir / rel_path.with_suffix(".ktx2")
    if config.resume and dst_ktx2.is_file() and dst_ktx2.stat().st_size > 80:
        return ("skipped_existing", dst_ktx2.stat().st_size, 0)

    upscaled = upscale_rgba_clean(
        orig_rgba,
        upscaler=upscaler,
        inpaint_iterations=config.inpaint_iterations,
    )
    final_img = apply_resolution_cap(upscaled, profile.max_side)

    ktx2_bytes = image_to_ktx2(
        final_img,
        block_size=profile.block_size,
        srgb=config.srgb,
        quality=config.astc_quality,
        astcenc_bin=config.astcenc_bin,
        allow_fallback=config.allow_fallback,
        generate_mipmaps=True,
    )
    dst_ktx2.parent.mkdir(parents=True, exist_ok=True)
    dst_ktx2.write_bytes(ktx2_bytes)

    if config.keep_png_fallback:
        dst_png = textures_out_dir / rel_path.with_suffix(".png")
        final_img.save(dst_png, format="PNG", optimize=True)

    rgba_bytes = final_img.width * final_img.height * 4
    return (profile.block_size, len(ktx2_bytes), rgba_bytes)


def pack_directory(
    input_dir: str | Path,
    output_mod_dir: str | Path,
    config: PackConfig | None = None,
    *,
    upscaler: UpscalerFn | None = None,
    progress_cb: Callable[[int, int, Path], None] | None = None,
) -> PackStats:
    """Process an extracted GT4 texture directory into a Quest 3 KTX2/ASTC mod folder."""
    cfg = config or PackConfig()
    in_root = Path(input_dir)
    out_root = Path(output_mod_dir)
    textures_out = out_root / "textures"
    textures_out.mkdir(parents=True, exist_ok=True)

    if not cfg.allow_fallback and find_astcenc(cfg.astcenc_bin) is None:
        raise FileNotFoundError(
            "astcenc not found. Install ARM astc-encoder or set allow_fallback=True for testing."
        )

    stats = PackStats()
    work_items: list[tuple[Path, Path]] = []

    for png in sorted(in_root.rglob("*.png")):
        stats.total_found += 1
        rel = png.relative_to(in_root)
        if should_skip_texture(png):
            stats.skipped_anim += 1
            continue
        if extract_texture_key(png) is None:
            stats.skipped_non_keyed += 1
            continue
        work_items.append((png, rel))

    # GPU upscalers are typically single-stream; serialize when upscaler is provided,
    # parallelize CPU astcenc encoding when workers > 1 and no GPU upscaler is passed.
    use_threads = cfg.workers > 1 and upscaler is None
    total_work = len(work_items)

    def _record_result(rel: Path, result: tuple[str, int, int]) -> None:
        kind, k_bytes, r_bytes = result
        if kind == "skipped_existing":
            stats.skipped_existing += 1
        elif kind == "4x4":
            stats.packed_4x4 += 1
        elif kind == "6x6":
            stats.packed_6x6 += 1
        stats.ktx2_bytes += k_bytes
        stats.uncompressed_rgba_bytes += r_bytes

    if use_threads:
        with concurrent.futures.ThreadPoolExecutor(max_workers=cfg.workers) as pool:
            futs = {
                pool.submit(_process_one_texture, src, rel, textures_out, cfg, None): rel
                for src, rel in work_items
            }
            for done_idx, fut in enumerate(concurrent.futures.as_completed(futs), start=1):
                rel = futs[fut]
                try:
                    _record_result(rel, fut.result())
                except Exception as exc:
                    stats.failed += 1
                    stats.errors.append(f"{rel.as_posix()}: {exc}")
                if progress_cb:
                    progress_cb(done_idx, total_work, rel)
    else:
        for idx, (src, rel) in enumerate(work_items, start=1):
            try:
                _record_result(rel, _process_one_texture(src, rel, textures_out, cfg, upscaler))
            except Exception as exc:
                stats.failed += 1
                stats.errors.append(f"{rel.as_posix()}: {exc}")
            if progress_cb:
                progress_cb(idx, total_work, rel)

    (out_root / "mod.ini").write_text(build_mod_ini(cfg), encoding="utf-8")
    manifest = {
        "mod_name": cfg.mod_name,
        "max_side_4x4": cfg.max_side_4x4,
        "max_side_6x6": cfg.max_side_6x6,
        "astc_quality": cfg.astc_quality,
        "srgb": cfg.srgb,
        "keep_png_fallback": cfg.keep_png_fallback,
        "total_found": stats.total_found,
        "packed_4x4": stats.packed_4x4,
        "packed_6x6": stats.packed_6x6,
        "skipped_anim": stats.skipped_anim,
        "skipped_non_keyed": stats.skipped_non_keyed,
        "skipped_existing": stats.skipped_existing,
        "failed": stats.failed,
        "ktx2_bytes": stats.ktx2_bytes,
        "uncompressed_rgba_bytes": stats.uncompressed_rgba_bytes,
    }
    (out_root / "manifest.json").write_text(json.dumps(manifest, indent=2), encoding="utf-8")
    return stats


def create_mod_zip(mod_dir: str | Path, output_zip: str | Path) -> Path:
    """Package `mod_dir` (`mod.ini` + `textures/...`) into a `.zip` ready for Quest 3."""
    src = Path(mod_dir)
    dst = Path(output_zip)
    dst.parent.mkdir(parents=True, exist_ok=True)
    with zipfile.ZipFile(dst, "w", compression=zipfile.ZIP_DEFLATED, compresslevel=6) as zf:
        for path in sorted(src.rglob("*")):
            if path.is_file():
                arcname = path.relative_to(src).as_posix()
                zf.write(path, arcname=arcname)
    return dst


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(
        description="Pack GT4 extracted/upscaled PNG textures into a Quest 3 KTX2 ASTC 4x4/6x6 mod."
    )
    parser.add_argument("input_dir", type=Path, help="Folder created by `gt4tool textures <disc> <dir>`")
    parser.add_argument("output_dir", type=Path, help="Destination mod folder (writes mod.ini + textures/)")
    parser.add_argument("--zip", dest="zip_path", type=Path, default=None, help="Optional output .zip path")
    parser.add_argument("--mod-name", default="GT4 Quest 3 AI Remaster (ASTC)")
    parser.add_argument("--max-side-4x4", type=int, default=2048, help="Max side in px for UI/HUD/cars (ASTC 4x4)")
    parser.add_argument("--max-side-6x6", type=int, default=1024, help="Max side in px for tracks/sky (ASTC 6x6)")
    parser.add_argument("--quality", default="medium", choices=("fastest", "fast", "medium", "thorough", "verythorough"))
    parser.add_argument("--srgb", action="store_true", help="Encode KTX2 with ASTC SRGB vkFormat (158/166) instead of UNORM (157/165)")
    parser.add_argument("--keep-png-fallback", action="store_true", help="Also write capped PNG alongside .ktx2 for desktop fallback")
    parser.add_argument("--astcenc", type=Path, default=None, help="Explicit path to astcenc binary")
    parser.add_argument("--allow-fallback", action="store_true", help="Allow test-only void-extent ASTC fallback if astcenc is absent")
    parser.add_argument("--workers", type=int, default=4, help="Parallel CPU threads for astcenc encoding")
    parser.add_argument("--no-resume", action="store_true", help="Re-encode existing .ktx2 files")

    args = parser.parse_args(argv)
    cfg = PackConfig(
        mod_name=args.mod_name,
        max_side_4x4=args.max_side_4x4,
        max_side_6x6=args.max_side_6x6,
        astc_quality=args.quality,
        srgb=args.srgb,
        keep_png_fallback=args.keep_png_fallback,
        astcenc_bin=args.astcenc,
        allow_fallback=args.allow_fallback,
        workers=max(1, args.workers),
        resume=not args.no_resume,
    )

    stats = pack_directory(args.input_dir, args.output_dir, cfg)
    ratio = (
        stats.uncompressed_rgba_bytes / stats.ktx2_bytes
        if stats.ktx2_bytes > 0
        else 0.0
    )
    print(
        f"Packed {stats.packed_total} textures "
        f"(4x4: {stats.packed_4x4}, 6x6: {stats.packed_6x6}, "
        f"skipped -anim-: {stats.skipped_anim}, skipped non-keyed: {stats.skipped_non_keyed}, "
        f"failed: {stats.failed}). "
        f"KTX2 size: {stats.ktx2_bytes / (1024 * 1024):.2f} MiB "
        f"({ratio:.1f}x smaller than uncompressed RGBA)."
    )
    if args.zip_path is not None:
        zip_out = create_mod_zip(args.output_dir, args.zip_path)
        print(f"Created mod zip: {zip_out} ({zip_out.stat().st_size / (1024 * 1024):.2f} MiB)")
    return 1 if stats.failed > 0 else 0


if __name__ == "__main__":
    raise SystemExit(main())
