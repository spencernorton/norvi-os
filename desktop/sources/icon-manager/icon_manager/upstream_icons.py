"""Notice when an application ships a new icon underneath a custom one.

A managed override points ``Icon=`` at Icon Manager's own copy, so a package
that redraws its icon under the same ``Icon=`` name changes nothing the
launcher-text checks can see: the custom icon simply keeps covering the new
one.  This module keeps a small picture of each overridden application's own
icon, taken while the custom icon is in place, and compares it on every
maintenance pass.  The comparison is visual (a 32 px RGBA thumbnail), so a
rebuild that re-encodes the same artwork is not a change; a redraw is.

Baselines live in a sidecar (``upstream-icons.json``) beside the state file,
like history and sets: the schema v4 state document is untouched, and losing
the sidecar only means the next pass takes fresh baselines.

GTK-free on purpose: maintenance runs from a systemd user unit.
"""
from __future__ import annotations

import base64
import hashlib
import io
import json
import os
import re
import shutil
import subprocess
from collections.abc import Mapping, Sequence
from dataclasses import dataclass
from pathlib import Path
from typing import Any

from .images import ImageValidationError, prepare_image_bytes, read_image_source

SIDECAR_NAME = "upstream-icons.json"
SIDECAR_VERSION = 1
THUMBNAIL = 32
# Mean absolute difference per premultiplied RGBA channel, on a 0-255 scale.
# Re-encoding or re-rasterizing identical artwork measures well under 1; a
# recolour or redraw of the kind that makes a dock icon look different
# measures in the tens. 6 leaves room for resampling noise on both sides.
VISIBLE_CHANGE = 6.0
# The spec's extension order within a directory: PNG, then SVG, then XPM.
_SUFFIXES = (".png", ".svg", ".xpm")
_SIZE_RE = re.compile(r"^(\d+)(?:x\d+)?(?:@(\d+)x?)?$")
# The size the lookup aims for, as the shell does for the size it is asked to
# draw: XDock prepares dock textures up to its magnified peak, ~128 px at
# scale 2. Distance from it, not "largest wins", picks the directory.
TARGET_SIZE = 128


@dataclass(frozen=True)
class Baseline:
    managed_image_sha256: str
    # When the override was (re)applied. Re-applying the same image is a new
    # choice made against whatever the application ships by then, so a
    # baseline from an earlier application of it must not judge it.
    override_updated_at: str
    icon: str
    signature: bytes
    # The file the picture came from. When it moves while Icon= stays the
    # same, what changed is the desktop's lookup (another icon theme, a size
    # added or removed), not the application's artwork.
    source: str
    source_sha256: str = ""

    def to_mapping(self) -> dict[str, str]:
        return {
            "managed_image_sha256": self.managed_image_sha256,
            "override_updated_at": self.override_updated_at,
            "icon": self.icon,
            "source": self.source,
            "source_sha256": self.source_sha256,
            "signature": base64.b64encode(self.signature).decode("ascii"),
        }


class BaselineStore:
    """Sidecar of upstream-icon baselines keyed by desktop ID."""

    def __init__(self, data_dir: Path):
        self.path = data_dir / SIDECAR_NAME

    def load(self) -> dict[str, Baseline]:
        try:
            raw = json.loads(self.path.read_text(encoding="utf-8"))
        except FileNotFoundError:
            return {}
        except (OSError, ValueError):
            # Advisory data: a damaged sidecar costs one pass of re-baselining,
            # never a wrong adoption, so it is rebuilt rather than surfaced.
            return {}
        if not isinstance(raw, Mapping) or raw.get("version") != SIDECAR_VERSION:
            return {}
        items = raw.get("items")
        result: dict[str, Baseline] = {}
        if not isinstance(items, Mapping):
            return result
        for desktop_id, item in items.items():
            try:
                signature = base64.b64decode(item["signature"], validate=True)
                if len(signature) != THUMBNAIL * THUMBNAIL * 4:
                    continue
                result[str(desktop_id)] = Baseline(
                    str(item["managed_image_sha256"]),
                    str(item["override_updated_at"]),
                    str(item["icon"]),
                    signature,
                    str(item["source"]),
                    str(item.get("source_sha256", "")),
                )
            except (KeyError, TypeError, ValueError):
                continue
        return result

    def save(self, baselines: Mapping[str, Baseline]) -> None:
        self.path.parent.mkdir(parents=True, exist_ok=True)
        document = {
            "version": SIDECAR_VERSION,
            "items": {
                key: baselines[key].to_mapping() for key in sorted(baselines)
            },
        }
        temporary = self.path.with_suffix(".json.tmp")
        temporary.write_text(
            json.dumps(document, indent=2, sort_keys=True) + "\n", encoding="utf-8"
        )
        temporary.chmod(0o600)
        temporary.replace(self.path)


def active_icon_theme(timeout: float = 5.0) -> str:
    """The desktop's icon theme name, or "" when it cannot be read headlessly."""

    executable = shutil.which("gsettings")
    if executable is None:
        return ""
    try:
        completed = subprocess.run(
            [executable, "get", "org.gnome.desktop.interface", "icon-theme"],
            capture_output=True,
            text=True,
            timeout=timeout,
            check=False,
        )
    except (OSError, subprocess.TimeoutExpired):
        return ""
    if completed.returncode != 0:
        return ""
    return completed.stdout.strip().strip("'\"")


def _icon_roots(env: Mapping[str, str]) -> list[Path]:
    data_home = Path(
        env.get("XDG_DATA_HOME") or Path(env.get("HOME") or Path.home()) / ".local/share"
    )
    raw_system = env.get("XDG_DATA_DIRS") or "/usr/local/share:/usr/share"
    roots = [data_home / "icons", Path(env.get("HOME") or Path.home()) / ".icons"]
    roots.extend(Path(raw) / "icons" for raw in raw_system.split(":") if raw)
    return roots


def _size_distance(first: str, second: str) -> int | None:
    """How far a theme directory is from TARGET_SIZE; None if not a size dir."""

    distances = []
    for part in (first, second):
        if part == "scalable":
            distances.append(0)
            continue
        match = _SIZE_RE.match(part)
        if match:
            size = int(match.group(1)) * int(match.group(2) or 1)
            distances.append(abs(size - TARGET_SIZE))
    return min(distances) if distances else None


_INDEX_CACHE: dict[tuple[str, tuple[str, ...]], tuple[tuple[Any, ...], Any]] = {}


def _index_stamp(theme: str, roots: Sequence[Path]) -> tuple[Any, ...]:
    stamp: list[tuple[Any, ...]] = []
    for root in roots:
        try:
            info = os.stat(root / theme / "index.theme")
            stamp.append((str(root), info.st_mtime_ns, info.st_size, info.st_ino))
        except OSError:
            stamp.append((str(root), None))
    return tuple(stamp)


def _index_sections(theme: str, roots: Sequence[Path]) -> dict[str, dict[str, str]] | None:
    """The theme's index.theme as {section: {key: value}}, from the first base
    directory that has one (as the spec reads it), or None if none does.

    Parsed results are reused while every candidate index.theme keeps its
    size, inode and modification time, so per-application lookups during a
    catalog scan do not re-read large theme indexes."""

    key = (theme, tuple(str(root) for root in roots))
    stamp = _index_stamp(theme, roots)
    cached = _INDEX_CACHE.get(key)
    if cached is not None and cached[0] == stamp:
        return cached[1]
    sections = _read_index_sections(theme, roots)
    if len(_INDEX_CACHE) > 256:
        _INDEX_CACHE.clear()
    _INDEX_CACHE[key] = (stamp, sections)
    return sections


def _read_index_sections(theme: str, roots: Sequence[Path]) -> dict[str, dict[str, str]] | None:
    for root in roots:
        try:
            text = (root / theme / "index.theme").read_text(
                encoding="utf-8", errors="replace"
            )
        except OSError:
            continue
        sections: dict[str, dict[str, str]] = {}
        current: dict[str, str] | None = None
        for line in text.splitlines():
            stripped = line.strip()
            if stripped.startswith("[") and stripped.endswith("]"):
                current = sections.setdefault(stripped[1:-1], {})
            elif current is not None and "=" in stripped and not stripped.startswith("#"):
                key, _, value = stripped.partition("=")
                current.setdefault(key.strip(), value.strip())
        return sections
    return None


def _spec_distance(params: Mapping[str, str]) -> int | None:
    """DirectorySizeDistance from the icon theme spec, at TARGET_SIZE, scale 1."""

    try:
        size = int(params["Size"])
        scale = int(params.get("Scale", "1"))
        kind = params.get("Type", "Threshold")
        target = TARGET_SIZE
        if kind == "Fixed":
            return abs(size * scale - target)
        if kind == "Scalable":
            low = int(params.get("MinSize", str(size))) * scale
            high = int(params.get("MaxSize", str(size))) * scale
        else:
            threshold = int(params.get("Threshold", "2"))
            low, high = (size - threshold) * scale, (size + threshold) * scale
    except (KeyError, ValueError):
        return None
    if target < low:
        return low - target
    if target > high:
        return target - high
    return 0


def _theme_directories(
    theme: str, roots: Sequence[Path]
) -> dict[str, tuple[int, int]] | None:
    """{subdir: (distance, declared position)} for the directories index.theme
    declares, or None when the theme has no index.theme (then directory names
    are the guide)."""

    sections = _index_sections(theme, roots)
    if sections is None:
        return None
    main = sections.get("Icon Theme", {})
    declared = [
        d.strip()
        for key in ("Directories", "ScaledDirectories")
        for d in main.get(key, "").split(",")
        if d.strip()
    ]
    result: dict[str, tuple[int, int]] = {}
    for position, directory in enumerate(declared):
        distance = _spec_distance(sections.get(directory, {}))
        if distance is not None and directory not in result:
            result[directory] = (distance, position)
    return result


def _inherits(theme: str, roots: Sequence[Path]) -> list[str]:
    sections = _index_sections(theme, roots)
    if sections is None:
        return []
    value = sections.get("Icon Theme", {}).get("Inherits", "")
    return [t.strip() for t in value.split(",") if t.strip()]


def theme_chain(theme: str, roots: Sequence[Path], limit: int = 16) -> list[str]:
    """The theme, its parents depth-first in listed order, then hicolor."""

    chain: list[str] = []

    def visit(name: str) -> None:
        if not name or name in chain or len(chain) >= limit or "/" in name:
            return
        chain.append(name)
        for parent in _inherits(name, roots):
            visit(parent)

    visit(theme)
    if "hicolor" in chain:
        chain.remove("hicolor")
    chain.append("hicolor")
    return chain


def resolve_icon_file(
    icon: str,
    *,
    env: Mapping[str, str] | None = None,
    theme: str | None = None,
) -> Path | None:
    """The file a launcher's ``Icon=`` most plausibly shows, or None.

    Lookup follows the shape of the freedesktop icon theme spec closely
    enough to pick the same artwork the shell does for an application icon:
    the active theme and the themes it inherits from, then ``hicolor``, then
    flat ``pixmaps``.  Within a theme the directory nearest the target size
    wins, measured as the spec's DirectorySizeDistance over the directories
    ``index.theme`` declares (directory names stand in only for a theme
    without one); on a tie the earlier base directory
    wins, so ``XDG_DATA_HOME`` and the configured ``XDG_DATA_DIRS`` order
    keep their precedence.  Only two directory levels are
    probed per theme (size/context and context/size layouts), so a pass costs
    a handful of ``stat`` calls rather than a theme-tree walk.
    """

    value = icon.strip()
    if not value:
        return None
    if os.path.isabs(value):
        path = Path(value)
        return path if path.is_file() else None
    values = os.environ if env is None else env
    name = value
    for suffix in _SUFFIXES:
        if name.casefold().endswith(suffix):
            name = name[: -len(suffix)]
            break
    if not name or "/" in name:
        return None
    roots = _icon_roots(values)
    active = theme if theme is not None else active_icon_theme()
    for theme_name in theme_chain(active, roots):
        declared = _theme_directories(theme_name, roots)
        # (distance, declared position, base-directory position, path): the
        # spec takes the first exact match in declared-directory order, base
        # directories inner, and otherwise the closest, ties in that order.
        found: list[tuple[int, int, int, str, Path]] = []
        for root_index, root in enumerate(roots):
            theme_dir = root / theme_name
            if not theme_dir.is_dir():
                continue
            try:
                outer = sorted(theme_dir.iterdir())
            except OSError:
                continue
            for first in outer:
                # Themes link size directories to one another (Yaru's @2x sets);
                # the walk is a fixed two levels deep, so following a link
                # cannot loop.
                if not first.is_dir():
                    continue
                try:
                    inner = sorted(first.iterdir())
                except OSError:
                    continue
                for second in inner:
                    if not second.is_dir():
                        continue
                    if declared is not None:
                        # The spec searches only what index.theme declares,
                        # at the size range it declares (a scalable set can
                        # be limited to 256-512 px, say).
                        entry = declared.get(f"{first.name}/{second.name}")
                        if entry is None:
                            continue
                        distance, position = entry
                    else:
                        guessed = _size_distance(first.name, second.name)
                        if guessed is None:
                            continue
                        distance, position = guessed, 0
                    for suffix in _SUFFIXES:
                        candidate = second / f"{name}{suffix}"
                        if candidate.is_file():
                            found.append(
                                (
                                    distance,
                                    position,
                                    root_index,
                                    candidate.as_posix(),
                                    candidate,
                                )
                            )
                            break
        if found:
            found.sort(key=lambda item: item[:4])
            return found[0][4]
    raw_system = values.get("XDG_DATA_DIRS") or "/usr/local/share:/usr/share"
    for raw in raw_system.split(":"):
        if not raw:
            continue
        for suffix in _SUFFIXES:
            candidate = Path(raw) / "pixmaps" / f"{name}{suffix}"
            if candidate.is_file():
                return candidate
    return None


def picture_signature(path: Path, data: bytes | None = None) -> bytes:
    """A 32 px premultiplied RGBA thumbnail of an icon file, centred."""

    from PIL import Image

    prepared = prepare_image_bytes(path, read_image_source(path) if data is None else data,
                                   fast_encode=True)
    with Image.open(io.BytesIO(prepared.preview_png)) as source:
        source.load()
        icon = source.convert("RGBA")
    icon.thumbnail((THUMBNAIL, THUMBNAIL), Image.Resampling.LANCZOS)
    canvas = Image.new("RGBA", (THUMBNAIL, THUMBNAIL), (0, 0, 0, 0))
    canvas.alpha_composite(
        icon, ((THUMBNAIL - icon.width) // 2, (THUMBNAIL - icon.height) // 2)
    )
    raw = canvas.tobytes()
    out = bytearray(len(raw))
    for i in range(0, len(raw), 4):
        alpha = raw[i + 3]
        out[i] = raw[i] * alpha // 255
        out[i + 1] = raw[i + 1] * alpha // 255
        out[i + 2] = raw[i + 2] * alpha // 255
        out[i + 3] = alpha
    return bytes(out)


def visual_difference(first: bytes, second: bytes) -> float:
    if len(first) != len(second) or not first:
        return float("inf")
    return sum(abs(a - b) for a, b in zip(first, second, strict=True)) / len(first)


def visibly_changed(baseline: bytes, current: bytes) -> bool:
    return visual_difference(baseline, current) > VISIBLE_CHANGE


@dataclass(frozen=True)
class IconObservation:
    desktop_id: str
    icon: str
    path: Path
    signature: bytes
    source_sha256: str


def observe(
    desktop_id: str, icon: str, *, theme: str, env: Mapping[str, str] | None = None,
    baseline: Baseline | None = None,
) -> IconObservation | None:
    """The application's own icon right now, or None if it cannot be read."""

    path = resolve_icon_file(icon, env=env, theme=theme)
    if path is None:
        return None
    try:
        data = read_image_source(path)
        digest = hashlib.sha256(data).hexdigest()
        if (baseline is not None and baseline.source == str(path)
                and baseline.icon == icon and baseline.source_sha256 == digest):
            signature = baseline.signature
        else:
            signature = picture_signature(path, data)
    except (ImageValidationError, OSError, ValueError):
        return None
    return IconObservation(desktop_id, icon, path, signature, digest)


def describe(items: Sequence[Mapping[str, Any]]) -> str:
    names = [str(item.get("name") or item.get("desktop_id")) for item in items]
    if len(names) == 1:
        return f"{names[0]} has a new icon, so your custom one was retired."
    listed = f"{', '.join(names[:-1])} and {names[-1]}"
    return f"{listed} have new icons, so your custom ones were retired."
