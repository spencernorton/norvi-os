"""Strict image decoding and normalization for managed icons."""
from __future__ import annotations

import io
import math
import re
import subprocess
import xml.etree.ElementTree as ET
from dataclasses import dataclass
from pathlib import Path
from typing import TYPE_CHECKING

if TYPE_CHECKING:
    from PIL import Image as PILImage

MAX_SOURCE_BYTES = 64 * 1024 * 1024
MAX_DIMENSION = 16_384
MAX_PIXELS = 100_000_000
CANONICAL_RASTER_SIZE = 512
_SVG_LENGTH_RE = re.compile(r"^\s*([0-9]+(?:\.[0-9]+)?)(?:px)?\s*$")
_XML_DECLARATION_RE = re.compile(r"^\s*<\?xml\s+[^?]*\?>", re.IGNORECASE)
_CSS_URL_RE = re.compile(
    r"url\s*\(\s*(['\"]?)(.*?)\1\s*\)",
    re.IGNORECASE | re.DOTALL,
)


class ImageValidationError(ValueError):
    pass


def _has_external_css_resource(value: str) -> bool:
    # CSS escapes can spell resource-loading functions without a literal
    # ``url`` token (for example u\72l). The supported icon subset has no need
    # for escapes, so reject them rather than implement a partial CSS parser.
    if "\\" in value:
        return True
    for match in _CSS_URL_RE.finditer(value):
        target = match.group(2).strip().casefold()
        if not target.startswith("#"):
            return True
    return False


@dataclass(frozen=True)
class ImageAdvisory:
    code: str
    message: str


@dataclass(frozen=True)
class PreparedImage:
    data: bytes
    suffix: str
    width: int
    height: int
    preview_png: bytes
    advisories: tuple[ImageAdvisory, ...] = ()


def _quality_advisories(
    image: PILImage.Image,
    source_width: int,
    source_height: int,
    *,
    warn_low_resolution: bool = True,
) -> tuple[ImageAdvisory, ...]:
    """Return objective preparation warnings without pretending to score taste."""

    advisories: list[ImageAdvisory] = []
    if warn_low_resolution and min(source_width, source_height) < 128:
        advisories.append(
            ImageAdvisory(
                "low-resolution",
                "The source is smaller than 128 px and may look soft when enlarged.",
            )
        )
    ratio = source_width / source_height
    if not 0.95 <= ratio <= 1.05:
        advisories.append(
            ImageAdvisory(
                "non-square",
                "The source is not square; GNOME will fit it inside a square icon slot.",
            )
        )

    alpha = image.getchannel("A")
    bounds = alpha.getbbox()
    if bounds is None:
        raise ImageValidationError("image is fully transparent")
    bounds_width = bounds[2] - bounds[0]
    bounds_height = bounds[3] - bounds[1]
    if max(bounds_width / image.width, bounds_height / image.height) < 0.65:
        advisories.append(
            ImageAdvisory(
                "excessive-padding",
                "The visible artwork uses less than 65% of its canvas and may look too small.",
            )
        )
    if alpha.getextrema() == (255, 255):
        advisories.append(
            ImageAdvisory(
                "opaque-background",
                "The source has no transparency; its square background will remain visible.",
            )
        )
    return tuple(advisories)


def _canonicalize_raster(
    image: PILImage.Image,
    source_width: int,
    source_height: int,
    *,
    warn_low_resolution: bool = True,
    fast_encode: bool = False,
) -> tuple[bytes, tuple[ImageAdvisory, ...]]:
    """Fit the complete canvas into a deterministic metadata-free 512 px PNG.

    ``fast_encode`` skips PNG optimisation for transient previews; it was
    over 90% of preview rendering time. Applied artwork stays optimised."""

    from PIL import Image

    rgba = image.convert("RGBA")
    advisories = _quality_advisories(
        rgba,
        source_width,
        source_height,
        warn_low_resolution=warn_low_resolution,
    )
    alpha = rgba.getchannel("A")
    bounds = alpha.getbbox()
    assert bounds is not None  # rejected by _quality_advisories

    # Preserve the artist's complete canvas and composition. GNOME does not
    # define one universal safe-area ratio for every icon shape; the real-size
    # preview and padding advisory let the user judge visual weight explicitly.
    scale = min(
        CANONICAL_RASTER_SIZE / rgba.width,
        CANONICAL_RASTER_SIZE / rgba.height,
    )
    fitted = (
        max(1, round(rgba.width * scale)),
        max(1, round(rgba.height * scale)),
    )
    if rgba.size != fitted:
        rgba = rgba.resize(fitted, Image.Resampling.LANCZOS)
    canvas = Image.new(
        "RGBA", (CANONICAL_RASTER_SIZE, CANONICAL_RASTER_SIZE), (0, 0, 0, 0)
    )
    offset = (
        (CANONICAL_RASTER_SIZE - rgba.width) // 2,
        (CANONICAL_RASTER_SIZE - rgba.height) // 2,
    )
    canvas.alpha_composite(rgba, offset)
    output = io.BytesIO()
    if fast_encode:
        canvas.save(output, format="PNG", compress_level=1)
    else:
        canvas.save(output, format="PNG", optimize=True)
    return output.getvalue(), advisories


def _validate_dimensions(width: int, height: int) -> None:
    if width <= 0 or height <= 0:
        raise ImageValidationError("image has invalid dimensions")
    if width > MAX_DIMENSION or height > MAX_DIMENSION or width * height > MAX_PIXELS:
        raise ImageValidationError(
            f"image dimensions {width}x{height} exceed the safety limit"
        )


def _rounded_svg_dimension(value: str) -> int:
    try:
        numeric = float(value)
    except (OverflowError, ValueError) as exc:
        raise ImageValidationError("SVG has an invalid dimension") from exc
    if not math.isfinite(numeric):
        raise ImageValidationError("SVG dimensions must be finite")
    try:
        return round(numeric)
    except OverflowError as exc:  # defensive for alternate Python float types
        raise ImageValidationError("SVG has an invalid dimension") from exc


def _prepare_svg(data: bytes, *, fast_encode: bool = False) -> PreparedImage:
    try:
        text = data.decode("utf-8-sig", errors="strict")
    except UnicodeError as exc:
        raise ImageValidationError("SVG must use UTF-8 encoding") from exc
    lowered = text.casefold()
    if "<!doctype" in lowered or "<!entity" in lowered:
        raise ImageValidationError("SVG document types and entities are not supported")
    without_declaration = _XML_DECLARATION_RE.sub("", text, count=1)
    if "<?" in without_declaration:
        raise ImageValidationError("SVG processing instructions are not supported")
    try:
        root = ET.fromstring(text)
    except ET.ParseError as exc:
        raise ImageValidationError(f"invalid SVG XML: {exc}") from exc
    if root.tag.rsplit("}", 1)[-1].casefold() != "svg":
        raise ImageValidationError("XML file is not an SVG image")
    for element in root.iter():
        local_tag = element.tag.rsplit("}", 1)[-1].casefold()
        if local_tag in {
            "script",
            "style",
            "foreignobject",
            "iframe",
            "animate",
            "animatemotion",
            "animatetransform",
            "set",
            "mpath",
        }:
            raise ImageValidationError(f"SVG {local_tag} content is not supported")
        for raw_name, raw_value in element.attrib.items():
            name = raw_name.rsplit("}", 1)[-1].casefold()
            value = raw_value.strip().casefold()
            if raw_name == "{http://www.w3.org/XML/1998/namespace}base":
                raise ImageValidationError("SVG xml:base is not supported")
            if name == "href" and value and not value.startswith("#"):
                raise ImageValidationError("SVG external references are not supported")
            if _has_external_css_resource(value) or "file:" in value:
                raise ImageValidationError("SVG external resources are not supported")
        text_content = (element.text or "").casefold()
        if (
            "@import" in text_content
            or "file:" in text_content
            or _has_external_css_resource(text_content)
        ):
            raise ImageValidationError("SVG external resources are not supported")

    width_match = _SVG_LENGTH_RE.match(root.attrib.get("width", ""))
    height_match = _SVG_LENGTH_RE.match(root.attrib.get("height", ""))
    if width_match and height_match:
        width = _rounded_svg_dimension(width_match.group(1))
        height = _rounded_svg_dimension(height_match.group(1))
    else:
        view_box = root.attrib.get("viewBox", "").replace(",", " ").split()
        try:
            width = _rounded_svg_dimension(view_box[2])
            height = _rounded_svg_dimension(view_box[3])
        except (IndexError, ImageValidationError) as exc:
            raise ImageValidationError(
                "SVG must declare finite pixel dimensions or a viewBox"
            ) from exc
    _validate_dimensions(width, height)
    scale = min(512 / width, 512 / height)
    render_width = max(1, round(width * scale))
    render_height = max(1, round(height * scale))
    try:
        result = subprocess.run(
            [
                "rsvg-convert",
                "--format=png",
                f"--width={render_width}",
                f"--height={render_height}",
                "--keep-aspect-ratio",
            ],
            input=data,
            check=False,
            capture_output=True,
            timeout=10,
        )
    except FileNotFoundError as exc:
        raise ImageValidationError(
            "SVG rendering requires rsvg-convert (librsvg2-bin)"
        ) from exc
    except subprocess.TimeoutExpired as exc:
        raise ImageValidationError("SVG rendering timed out") from exc
    if result.returncode or not result.stdout:
        raise ImageValidationError("SVG could not be rendered by rsvg-convert")
    rendered_png = result.stdout
    try:
        from PIL import Image

        with Image.open(io.BytesIO(rendered_png)) as rendered:
            rendered.load()
            payload, advisories = _canonicalize_raster(
                rendered,
                width,
                height,
                warn_low_resolution=False,
                fast_encode=fast_encode,
            )
    except (OSError, ValueError) as exc:
        raise ImageValidationError("SVG preview is not a decodable image") from exc
    if len(payload) > MAX_SOURCE_BYTES:
        raise ImageValidationError("normalized SVG exceeds the 64 MiB safety limit")
    return PreparedImage(
        data=payload,
        suffix=".png",
        width=width,
        height=height,
        preview_png=payload,
        advisories=advisories,
    )


def prepare_image(path: Path, *, fast_encode: bool = False) -> PreparedImage:
    """Fully decode an image and normalize raster formats to a PNG payload.

    ``fast_encode`` is for transient previews only (see _canonicalize_raster)."""

    return prepare_image_bytes(path, read_image_source(path), fast_encode=fast_encode)


def read_image_source(path: Path) -> bytes:
    """Read one bounded snapshot, shared by hashing and image validation."""

    if not path.is_file():
        raise FileNotFoundError(path)
    size = path.stat().st_size
    if size <= 0:
        raise ImageValidationError("image file is empty")
    if size > MAX_SOURCE_BYTES:
        raise ImageValidationError("image file exceeds the 64 MiB safety limit")
    with path.open("rb") as stream:
        data = stream.read(MAX_SOURCE_BYTES + 1)
    if len(data) > MAX_SOURCE_BYTES:
        raise ImageValidationError("image file exceeds the 64 MiB safety limit")
    return data


def prepare_image_bytes(path: Path, data: bytes, *, fast_encode: bool = False) -> PreparedImage:
    """Decode the exact source bytes returned by read_image_source."""

    stripped = data.lstrip()
    if path.suffix.casefold() == ".svg" or stripped.startswith(b"<"):
        return _prepare_svg(data, fast_encode=fast_encode)

    try:
        from PIL import Image, ImageOps, UnidentifiedImageError
    except ImportError as exc:  # pragma: no cover - packaging guarantees Pillow
        raise ImageValidationError(
            "raster validation requires Pillow (python3-pil)"
        ) from exc
    try:
        with Image.open(io.BytesIO(data)) as image:
            width, height = image.size
            _validate_dimensions(width, height)
            image.seek(0)
            image.load()  # force complete decode; headers alone are insufficient
            oriented = ImageOps.exif_transpose(image)
            width, height = oriented.size
            payload, advisories = _canonicalize_raster(
                oriented, width, height, fast_encode=fast_encode
            )
    except (UnidentifiedImageError, OSError, ValueError) as exc:
        raise ImageValidationError(f"file is not a decodable image: {exc}") from exc
    if len(payload) > MAX_SOURCE_BYTES:
        raise ImageValidationError("normalized image exceeds the 64 MiB safety limit")
    return PreparedImage(
        payload,
        ".png",
        width,
        height,
        preview_png=payload,
        advisories=advisories,
    )


def render_preview(
    prepared: PreparedImage, size: int, background: tuple[int, int, int] | None
) -> bytes:
    """Render the prepared PNG at a real icon size.

    With a background the preview is flattened onto it; without one it keeps
    its transparency, so a native host can show it on its own surface.
    """

    if size <= 0:
        raise ValueError("preview size must be positive")
    try:
        from PIL import Image

        with Image.open(io.BytesIO(prepared.preview_png)) as source:
            source.load()
            icon = source.convert("RGBA")
        icon.thumbnail((size, size), Image.Resampling.LANCZOS)
        fill = (*background, 255) if background is not None else (0, 0, 0, 0)
        canvas = Image.new("RGBA", (size, size), fill)
        canvas.alpha_composite(icon, ((size - icon.width) // 2, (size - icon.height) // 2))
        output = io.BytesIO()
        rendered = canvas.convert("RGB") if background is not None else canvas
        rendered.save(output, format="PNG", compress_level=1)
        return output.getvalue()
    except (OSError, ValueError) as exc:
        raise ImageValidationError("prepared preview could not be rendered") from exc
