"""Texture decoder & optimizer for Meta Quest 3 (DDS/PNG/JPG/TGA -> capped PNG)."""

from __future__ import annotations

import io
from typing import Optional, Tuple

from PIL import Image


def optimize_texture_to_png(
    raw_bytes: bytes,
    max_dim: int = 1024,
    name: str = "",
) -> Tuple[bytes, int, int]:
    """Decode DDS/PNG/JPG/TGA texture bytes and re-encode as capped RGBA/RGB PNG.

    Returns (png_bytes, width, height).
    Falls back to a 1x1 white PNG if the source bytes are empty or unsupported.
    """
    if not raw_bytes:
        return _make_fallback_png()

    try:
        with Image.open(io.BytesIO(raw_bytes)) as img:
            img.load()
            w, h = img.size
            if w <= 0 or h <= 0:
                return _make_fallback_png()

            # Preserve alpha only if present and actually used
            has_alpha = img.mode in ("RGBA", "LA", "PA") or (
                img.mode == "P" and "transparency" in img.info
            )
            converted = img.convert("RGBA" if has_alpha else "RGB")

            if max_dim > 0 and (w > max_dim or h > max_dim):
                scale = max_dim / float(max(w, h))
                new_w = max(1, int(round(w * scale)))
                new_h = max(1, int(round(h * scale)))
                converted = converted.resize((new_w, new_h), Image.Resampling.LANCZOS)
                w, h = new_w, new_h

            out = io.BytesIO()
            converted.save(out, format="PNG", optimize=True)
            return out.getvalue(), w, h
    except Exception:
        return _make_fallback_png()


def _make_fallback_png(color: Tuple[int, int, int, int] = (200, 200, 200, 255)) -> Tuple[bytes, int, int]:
    img = Image.new("RGBA", (1, 1), color)
    out = io.BytesIO()
    img.save(out, format="PNG")
    return out.getvalue(), 1, 1
