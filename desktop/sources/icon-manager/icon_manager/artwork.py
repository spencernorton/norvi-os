"""Reusable artwork: installed-theme browsing and a favorites library.

Selection today is one file at a time. This module adds the other two
sources users expect — the icons already installed in themes, and the
artwork Icon Manager has seen before (currently managed icons, retained
history, and explicit favorites) — without building a second store:
theme icons are read from disk on demand, and favorites reuse the same
content-addressed sidecar pattern as history, so the live state schema
stays at v4.

Everything here is headless. The Settings service feeds chosen files or
clipboard bytes through its existing prepare/preview path; the CLI applies through
the ordinary transaction, which validates the image and captures the
superseded icon into history. No network access is involved: an online
catalog was assessed and deliberately not made a core dependency (see
docs/COMPATIBILITY.md).
"""
from __future__ import annotations

import json
import os
import re
import tempfile
from collections.abc import Iterable, Mapping, Sequence
from dataclasses import dataclass
from pathlib import Path
from typing import Any, TextIO

from .entries import Entry, scan_all, xdg_data_home
from .history import HistoryError, HistoryStore, history_warnings, sha256_bytes
from .overrides import OverrideManager
from .safe_files import read_regular_file_no_follow
from .state import (
    OverrideRecord,
    StateError,
    StateStore,
    atomic_write,
    durable_unlink,
    utc_now,
)

MAX_ARTWORK_BYTES = 64 * 1024 * 1024
MAX_THEME_SCAN = 60_000
_ICON_SUFFIXES = {".png", ".svg"}
_SIZE_RE = re.compile(r"^\d+x\d+$")
_FILENAME_RE = re.compile(r"^[0-9a-f]{64}\.png$")
_SHA_RE = re.compile(r"^[0-9a-f]{64}$")


class ArtworkError(RuntimeError):
    """Artwork library failure that must be shown to the user."""


@dataclass(frozen=True)
class ThemeIcon:
    name: str
    theme: str
    size: str
    path: Path

    def to_mapping(self) -> dict[str, str]:
        return {
            "name": self.name,
            "theme": self.theme,
            "size": self.size,
            "path": str(self.path),
        }


def icon_search_roots(env: Mapping[str, str] | None = None) -> list[Path]:
    """Icon theme roots plus flat pixmaps roots, in lookup order."""

    values = os.environ if env is None else env
    roots: list[Path] = [xdg_data_home(values) / "icons", Path.home() / ".icons"]
    raw_system = values.get("XDG_DATA_DIRS") or "/usr/local/share:/usr/share"
    system_dirs = [Path(raw) for raw in raw_system.split(":") if raw]
    roots.extend(directory / "icons" for directory in system_dirs)
    roots.extend(directory / "pixmaps" for directory in system_dirs)
    unique: list[Path] = []
    seen: set[Path] = set()
    for root in roots:
        expanded = root.expanduser()
        if expanded not in seen:
            seen.add(expanded)
            unique.append(expanded)
    return unique


def _theme_icon_for(root: Path, path: Path) -> ThemeIcon:
    relative = path.relative_to(root)
    parts = relative.parts
    if root.name == "pixmaps":
        return ThemeIcon(path.stem, "pixmaps", "", path)
    theme = parts[0] if parts else ""
    size = next(
        (part for part in parts if _SIZE_RE.match(part) or part == "scalable"),
        "",
    )
    return ThemeIcon(path.stem, theme, size, path)


def list_theme_icons(
    *,
    roots: Sequence[Path] | None = None,
    env: Mapping[str, str] | None = None,
) -> list[ThemeIcon]:
    """Enumerate installed theme icons without following directory links."""

    search_roots = list(roots) if roots is not None else icon_search_roots(env)
    found: list[ThemeIcon] = []
    # The budget covers directories visited as well as files seen, and
    # exhausting it stops traversal entirely (not just one directory),
    # so a huge theme tree cannot keep the caller walking for nothing.
    scanned = 0
    exhausted = False
    for root in search_roots:
        if exhausted:
            break
        if not root.is_dir():
            continue
        for directory, dirnames, filenames in os.walk(root):
            scanned += 1
            if scanned > MAX_THEME_SCAN:
                exhausted = True
                break
            dirnames[:] = [
                name
                for name in dirnames
                if not (Path(directory) / name).is_symlink()
            ]
            for filename in sorted(filenames):
                scanned += 1
                if scanned > MAX_THEME_SCAN:
                    exhausted = True
                    break
                path = Path(directory) / filename
                if path.suffix.casefold() not in _ICON_SUFFIXES:
                    continue
                found.append(_theme_icon_for(root, path))
    found.sort(key=lambda item: (item.name.casefold(), item.theme, item.size))
    return found


def _icon_quality(icon: ThemeIcon) -> int:
    if icon.path.suffix.casefold() == ".svg" or icon.size == "scalable":
        return 1_000_000
    match = re.match(r"(\d+)", icon.size or "")
    return int(match.group(1)) if match else 0


def list_app_icons(
    *,
    roots: Sequence[Path] | None = None,
    env: Mapping[str, str] | None = None,
    active_theme: str | None = None,
) -> list[ThemeIcon]:
    """Full-colour application icons worth offering as replacement artwork.

    Icon themes hold tens of thousands of action, status, MIME-type, device
    and symbolic icons in every size. Keep the ``apps`` context and flat
    pixmaps, drop symbolic and high-contrast icons, keep one file per theme
    and name (scalable first, then the largest size), and of a theme's accent
    variants (``Yaru-blue``, ``Yaru-red`` ...) keep only the active family.
    """

    icons = list_theme_icons(roots=roots, env=env)
    if active_theme is None:
        try:
            from .upstream_icons import active_icon_theme

            active_theme = active_icon_theme()
        except Exception:
            active_theme = ""
    parts = active_theme.split("-") if active_theme else []
    active_family = {"-".join(parts[:count]) for count in range(1, len(parts) + 1)}
    theme_names = {icon.theme for icon in icons}

    def accent_variant(theme: str) -> bool:
        return "-" in theme and theme.split("-")[0] in theme_names and theme not in active_family

    best: dict[tuple[str, str], ThemeIcon] = {}
    for icon in icons:
        symbolic = icon.name.casefold().endswith("-symbolic")
        if symbolic or icon.theme.casefold().startswith("highcontrast"):
            continue
        if icon.theme != "pixmaps" and "apps" not in icon.path.parts:
            continue
        if accent_variant(icon.theme):
            continue
        key = (icon.theme, icon.name)
        current = best.get(key)
        if current is None or _icon_quality(icon) > _icon_quality(current):
            best[key] = icon
    return sorted(best.values(), key=lambda item: (item.name.casefold(), item.theme.casefold()))


def search_theme_icons(
    query: str = "",
    *,
    limit: int = 200,
    roots: Sequence[Path] | None = None,
    env: Mapping[str, str] | None = None,
) -> list[ThemeIcon]:
    needle = query.strip().casefold()
    icons = list_theme_icons(roots=roots, env=env)
    if needle:
        icons = [item for item in icons if needle in item.name.casefold()]
    return icons[: max(0, limit)]


@dataclass(frozen=True)
class FavoriteEntry:
    sha256: str
    added_at: str
    label: str

    def to_mapping(self) -> dict[str, str]:
        return {
            "sha256": self.sha256,
            "added_at": self.added_at,
            "label": self.label,
        }


class LibraryStore:
    """Favorite artwork blobs beside state; history pruning cannot eat them."""

    def __init__(self, store: StateStore):
        self.store = store
        self.library_dir = store.data_dir / "library"
        self.index_file = self.library_dir / "index.json"

    def _load_favorites(self) -> list[FavoriteEntry]:
        if not self.index_file.exists():
            return []
        try:
            data, _mode = read_regular_file_no_follow(
                self.index_file,
                max_bytes=16 * 1024 * 1024,
                label="library index",
            )
            raw = json.loads(data.decode("utf-8"))
        except (OSError, UnicodeError, json.JSONDecodeError) as exc:
            raise ArtworkError(f"cannot read {self.index_file}: {exc}") from exc
        if not isinstance(raw, dict) or raw.get("format") != 1:
            raise ArtworkError("library index has an unsupported format")
        raw_items = raw.get("favorites")
        if not isinstance(raw_items, list):
            raise ArtworkError("library index favorites must be a list")
        favorites: list[FavoriteEntry] = []
        for item in raw_items:
            if not isinstance(item, Mapping):
                raise ArtworkError("library index is malformed")
            sha = item.get("sha256")
            if not isinstance(sha, str) or not _SHA_RE.fullmatch(sha):
                raise ArtworkError("library index has an invalid hash")
            favorites.append(
                FavoriteEntry(
                    sha,
                    str(item.get("added_at", "")),
                    str(item.get("label", "")),
                )
            )
        return favorites

    def _save_favorites(self, favorites: Sequence[FavoriteEntry]) -> None:
        document = {
            "format": 1,
            "favorites": [item.to_mapping() for item in favorites],
        }
        payload = (json.dumps(document, indent=2, sort_keys=True) + "\n").encode()
        atomic_write(self.index_file, payload, 0o600)

    def list_favorites(self) -> list[FavoriteEntry]:
        return list(self._load_favorites())

    def is_favorite(self, sha256: str) -> bool:
        return any(item.sha256 == sha256 for item in self._load_favorites())

    def add_favorite(self, data: bytes, *, label: str = "") -> FavoriteEntry:
        if not data or len(data) > MAX_ARTWORK_BYTES:
            raise ArtworkError("refusing to favorite empty or oversized artwork")
        digest = sha256_bytes(data)
        # The index is read-modify-write: serialize with the shared state
        # lock so concurrent Settings/CLI updates cannot lose each other (and
        # a removal cannot unlink a blob another update just retained).
        # No caller holds the lock: CLI/service entry points run unlocked,
        # and apply paths never favorite.
        with self.store.locked():
            existing = self._load_favorites()
            for item in existing:
                if item.sha256 == digest:
                    return item
            self.library_dir.mkdir(parents=True, exist_ok=True)
            atomic_write(self.library_dir / f"{digest}.png", data, 0o644)
            entry = FavoriteEntry(digest, utc_now(), label)
            self._save_favorites([*existing, entry])
            return entry

    def remove_favorite(self, sha256: str) -> bool:
        with self.store.locked():
            favorites = self._load_favorites()
            retained = [item for item in favorites if item.sha256 != sha256]
            if len(retained) == len(favorites):
                return False
            self._save_favorites(retained)
            filename = f"{sha256}.png"
            if _FILENAME_RE.fullmatch(filename):
                candidate = self.library_dir / filename
                if (
                    not candidate.is_symlink()
                    and candidate.parent == self.library_dir
                ):
                    durable_unlink(candidate)
            return True

    def read_favorite_bytes(self, sha256: str) -> bytes:
        filename = f"{sha256}.png"
        if not _FILENAME_RE.fullmatch(filename):
            raise ArtworkError("favorite has an unsafe filename")
        try:
            data, _mode = read_regular_file_no_follow(
                self.library_dir / filename,
                max_bytes=MAX_ARTWORK_BYTES,
                label="favorite artwork",
            )
        except OSError as exc:
            raise ArtworkError(f"favorite artwork is unreadable: {exc}") from exc
        if sha256_bytes(data) != sha256:
            raise ArtworkError("favorite artwork does not match its recorded hash")
        return data


@dataclass(frozen=True)
class LibraryItem:
    sha256: str
    sources: tuple[str, ...]
    desktop_ids: tuple[str, ...]
    favorite: bool

    def to_mapping(self) -> dict[str, Any]:
        return {
            "sha256": self.sha256,
            "sources": list(self.sources),
            "desktop_ids": list(self.desktop_ids),
            "favorite": self.favorite,
        }


def list_library(manager: OverrideManager) -> list[LibraryItem]:
    """Union of managed, history, and favorite artwork, keyed by content."""

    sources: dict[str, set[str]] = {}
    owners: dict[str, set[str]] = {}

    def note(sha: str, source: str, desktop_id: str = "") -> None:
        if not _SHA_RE.fullmatch(sha):
            return
        sources.setdefault(sha, set()).add(source)
        if desktop_id:
            owners.setdefault(sha, set()).add(desktop_id)

    for record in manager.store.load().records.values():
        note(record.managed_image_sha256, "managed", record.desktop_id)
    for desktop_id, items in HistoryStore(manager.store).list_all().items():
        for history_item in items:
            note(history_item.sha256, "history", desktop_id)
    favorites = LibraryStore(manager.store).list_favorites()
    for favorite in favorites:
        note(favorite.sha256, "favorite")
    favorite_shas = {favorite.sha256 for favorite in favorites}
    return [
        LibraryItem(
            sha,
            tuple(sorted(sources[sha])),
            tuple(sorted(owners.get(sha, ()))),
            sha in favorite_shas,
        )
        for sha in sorted(sources)
    ]


def resolve_library_bytes(manager: OverrideManager, sha256: str) -> bytes:
    """Verified bytes for a library hash from whichever source holds it."""

    if not _SHA_RE.fullmatch(sha256):
        raise ArtworkError(f"invalid artwork hash: {sha256!r}")
    library = LibraryStore(manager.store)
    if library.is_favorite(sha256):
        return library.read_favorite_bytes(sha256)
    history = HistoryStore(manager.store)
    for items in history.list_all().values():
        for item in items:
            if item.sha256 == sha256:
                return history.read_entry_bytes(item)
    for record in manager.store.load().records.values():
        if record.managed_image_sha256 != sha256:
            continue
        managed = manager._safe_managed_path(Path(record.managed_icon_path))
        try:
            data, _mode = read_regular_file_no_follow(
                managed, max_bytes=MAX_ARTWORK_BYTES, label="managed icon"
            )
        except OSError as exc:
            raise ArtworkError(f"managed artwork is unreadable: {exc}") from exc
        if sha256_bytes(data) != sha256:
            raise ArtworkError("managed artwork does not match its recorded hash")
        return data
    raise ArtworkError(f"no library artwork with hash {sha256}")


def favorite_library_item(
    manager: OverrideManager, sha256: str, *, label: str = ""
) -> FavoriteEntry:
    """Promote managed/history artwork to a durable favorite by hash."""

    return LibraryStore(manager.store).add_favorite(
        resolve_library_bytes(manager, sha256), label=label
    )


def apply_image_bytes(
    manager: OverrideManager, entry: Entry, data: bytes
) -> OverrideRecord:
    """Apply raw image bytes through the ordinary validated transaction."""

    manager.store.data_dir.mkdir(parents=True, exist_ok=True)
    descriptor, temporary_name = tempfile.mkstemp(
        prefix=".artwork-import-",
        suffix=".png",
        dir=manager.store.data_dir,
    )
    temporary = Path(temporary_name)
    try:
        try:
            stream = os.fdopen(descriptor, "wb")
        except OSError:
            os.close(descriptor)
            raise
        with stream:
            stream.write(data)
        return manager.apply_override(entry, temporary)
    finally:
        temporary.unlink(missing_ok=True)


def apply_library_item(
    manager: OverrideManager,
    desktop_id: str,
    sha256: str,
    entries: Sequence[Entry] | None = None,
) -> OverrideRecord:
    """Reuse library artwork on an app, refusing external-edit overwrites."""

    available = list(
        scan_all(directories=manager.application_dirs)
        if entries is None
        else entries
    )
    entry = next((item for item in available if item.desktop_id == desktop_id), None)
    if entry is None:
        raise ArtworkError(f"application {desktop_id!r} is not installed")
    for reconciled in manager.reconcile(available):
        if reconciled.desktop_id == desktop_id and reconciled.externally_edited:
            raise ArtworkError(
                "the launcher was edited outside Icon Manager; "
                "review it before applying library artwork"
            )
    return apply_image_bytes(
        manager, entry, resolve_library_bytes(manager, sha256)
    )


def parse_favorite_apps(values: Iterable[str]) -> frozenset[str]:
    """Desktop IDs from a shell ``favorite-apps`` list of file names."""

    ids: set[str] = set()
    for value in values:
        name = value.strip()
        if name.endswith(".desktop"):
            name = name[: -len(".desktop")]
        if name:
            ids.add(name)
    return frozenset(ids)


def run_artwork_command(
    action: str,
    value: str | None,
    sha256: str | None,
    *,
    json_output: bool = False,
    output: TextIO,
    manager: OverrideManager | None = None,
) -> int:
    """Headless ``artwork search|library|favorite|unfavorite|apply`` driver."""

    manager = manager or OverrideManager()
    payload: dict[str, Any]
    try:
        if action == "search":
            icons = search_theme_icons(value or "")
            payload = {
                "action": "search",
                "query": value or "",
                "icons": [item.to_mapping() for item in icons],
            }
            code = 0
        elif action == "library":
            payload = {
                "action": "library",
                "items": [item.to_mapping() for item in list_library(manager)],
            }
            code = 0
        elif action == "favorite":
            if not value:
                raise ArtworkError("favorite needs an artwork hash")
            entry = favorite_library_item(manager, value)
            payload = {"action": "favorite", "favorite": entry.to_mapping()}
            code = 0
        elif action == "unfavorite":
            if not value:
                raise ArtworkError("unfavorite needs an artwork hash")
            removed = LibraryStore(manager.store).remove_favorite(value)
            payload = {"action": "unfavorite", "sha256": value, "removed": removed}
            code = 0 if removed else 1
        elif action == "apply":
            if not value or not sha256:
                raise ArtworkError("apply needs a desktop ID and an artwork hash")
            apply_library_item(manager, value, sha256)
            payload = {
                "action": "apply",
                "desktop_id": value,
                "sha256": sha256,
                "applied": True,
            }
            warnings = history_warnings(manager)
            if warnings:
                payload["warnings"] = warnings
            code = 0
        else:  # pragma: no cover - argparse restricts the choices
            raise ArtworkError(f"unknown artwork action {action!r}")
    except (ArtworkError, HistoryError, OSError, ValueError, StateError) as exc:
        payload = {"action": action, "error": str(exc)}
        code = 1
    if json_output:
        json.dump(payload, output, indent=2, sort_keys=True)
        output.write("\n")
    elif "error" in payload:
        output.write(f"Artwork {action} failed: {payload['error']}\n")
    elif action == "search":
        for item in payload["icons"]:
            output.write(
                f"{item['name']} ({item['theme']} {item['size']}) {item['path']}\n"
            )
    elif action == "library":
        for item in payload["items"]:
            star = "*" if item["favorite"] else "-"
            output.write(
                f"{star} {item['sha256']} "
                f"[{','.join(item['sources'])}] "
                f"{','.join(item['desktop_ids'])}\n"
            )
    elif action == "favorite":
        output.write(f"Favorited {payload['favorite']['sha256']}\n")
    elif action == "unfavorite":
        output.write(
            f"Unfavorited {payload['sha256']}\n"
            if payload["removed"]
            else f"Not a favorite: {payload['sha256']}\n"
        )
    else:
        output.write(f"Applied library icon to {payload['desktop_id']}\n")
        for warning in payload.get("warnings", []):
            output.write(f"Warning: {warning}\n")
    return code
