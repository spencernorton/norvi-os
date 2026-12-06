"""Fail-closed inspection of Telegram launch paths outside managed files."""
from __future__ import annotations

import os
import stat
from collections.abc import Sequence
from dataclasses import dataclass
from pathlib import Path

from .desktop_document import DesktopDocument, DesktopDocumentError
from .entries import ApplicationDirectory, desktop_file_id
from .launcher_policies import (
    TELEGRAM_POLICY_ID,
    detect_policy,
    is_telegram_desktop_id,
    telegram_autostart_bypasses_policy,
)
from .safe_files import read_regular_file_no_follow


class TelegramInspectionError(ValueError):
    """A potentially effective Telegram launch path could not be ruled safe."""


@dataclass(frozen=True)
class TelegramLauncherFile:
    desktop_id: str
    path: Path
    data: bytes
    mode: int


def list_telegram_autostart_bypasses(autostart_dir: Path) -> list[Path]:
    """Return enabled Telegram autostart bypasses, inspecting every entry safely."""

    try:
        metadata = autostart_dir.lstat()
    except FileNotFoundError:
        return []
    except OSError as exc:
        raise TelegramInspectionError(
            f"cannot inspect Telegram autostart directory {autostart_dir}: {exc}"
        ) from exc
    if not stat.S_ISDIR(metadata.st_mode):
        raise TelegramInspectionError(
            f"Telegram autostart directory is not a regular directory: {autostart_dir}"
        )
    try:
        with os.scandir(autostart_dir) as entries:
            candidates = sorted(
                (Path(entry.path) for entry in entries if entry.name.endswith(".desktop")),
                key=lambda path: path.name,
            )
    except OSError as exc:
        raise TelegramInspectionError(
            f"cannot enumerate Telegram autostart directory {autostart_dir}: {exc}"
        ) from exc
    bypasses: list[Path] = []
    for path in candidates:
        if path.is_symlink():
            try:
                resolved = path.resolve(strict=True)
                target_data, _target_mode = read_regular_file_no_follow(
                    resolved,
                    label="autostart symlink target",
                )
            except (OSError, RuntimeError) as exc:
                raise TelegramInspectionError(
                    f"cannot safely classify autostart symlink {path}: {exc}"
                ) from exc
            if b"/opt/Telegram/Telegram" in target_data:
                raise TelegramInspectionError(
                    f"Telegram autostart entry is a symlink: {path}"
                )
            # Desktop environments commonly install unrelated autostart
            # entries as symlinks to system launchers. The bounded target read
            # is used only to rule out Telegram; no symlink is a mutation
            # target.
            continue
        try:
            data, _mode = read_regular_file_no_follow(
                path,
                label="autostart desktop file",
            )
        except OSError as exc:
            raise TelegramInspectionError(
                f"cannot safely inspect autostart desktop file {path}: {exc}"
            ) from exc
        if telegram_autostart_bypasses_policy(data):
            bypasses.append(path)
    return bypasses


def find_telegram_autostart_bypass(autostart_dir: Path) -> Path | None:
    """Return the first enabled Telegram autostart bypass, if one exists."""

    bypasses = list_telegram_autostart_bypasses(autostart_dir)
    return bypasses[0] if bypasses else None


def _walk_desktop_files(root: Path) -> list[Path]:
    try:
        metadata = root.lstat()
    except FileNotFoundError:
        return []
    except OSError as exc:
        raise TelegramInspectionError(
            f"cannot inspect application directory {root}: {exc}"
        ) from exc
    if stat.S_ISLNK(metadata.st_mode):
        raise TelegramInspectionError(
            f"application directory is a symlink: {root}"
        )
    if not stat.S_ISDIR(metadata.st_mode):
        return []

    failures: list[OSError] = []

    def record_failure(error: OSError) -> None:
        failures.append(error)

    paths: list[Path] = []
    for current, directories, files in os.walk(
        root,
        topdown=True,
        onerror=record_failure,
        followlinks=False,
    ):
        directories.sort()
        files.sort()
        current_path = Path(current)
        paths.extend(current_path / name for name in files if name.endswith(".desktop"))
    if failures:
        raise TelegramInspectionError(
            f"cannot enumerate application directory {root}: {failures[0]}"
        ) from failures[0]
    return paths


def _active_application(data: bytes, path: Path) -> bool:
    try:
        document = DesktopDocument(data)
        group = document.unique_group("Desktop Entry", required=True)
        assert group is not None
        entry_type = document.unique_value(group, "Type", required=True)
        hidden = document.unique_value(group, "Hidden")
    except DesktopDocumentError as exc:
        raise TelegramInspectionError(
            f"Telegram launcher metadata is ambiguous at {path}: {exc}"
        ) from exc

    if hidden is not None:
        normalized = hidden.strip().casefold()
        if normalized not in {"true", "false"}:
            raise TelegramInspectionError(
                f"Telegram launcher has an invalid Hidden= value at {path}"
            )
        if normalized == "true":
            return False
    return entry_type == "Application"


def discover_effective_telegram_launchers(
    directories: Sequence[ApplicationDirectory],
) -> list[TelegramLauncherFile]:
    """Return effective native Telegram files in XDG precedence order.

    A higher-precedence file claims its desktop ID before it is parsed, so a
    Hidden tombstone or non-application entry masks lower providers. Duplicate
    paths mapping to one desktop ID at equal precedence are ambiguous.
    """

    claimed: set[str] = set()
    effective: list[TelegramLauncherFile] = []
    for directory in directories:
        by_id: dict[str, Path] = {}
        for path in _walk_desktop_files(directory.path):
            try:
                candidate_id = desktop_file_id(directory.path, path)
            except ValueError:
                continue
            if not is_telegram_desktop_id(candidate_id):
                continue
            previous = by_id.get(candidate_id)
            if previous is not None:
                raise TelegramInspectionError(
                    "multiple launchers at the same XDG precedence provide "
                    f"{candidate_id}: {previous}, {path}"
                )
            by_id[candidate_id] = path

        for candidate_id, path in sorted(by_id.items()):
            if candidate_id in claimed:
                continue
            claimed.add(candidate_id)
            try:
                data, mode = read_regular_file_no_follow(
                    path,
                    label="Telegram desktop file",
                )
            except OSError as exc:
                raise TelegramInspectionError(
                    f"cannot safely inspect Telegram launcher {candidate_id} at {path}: {exc}"
                ) from exc
            if not _active_application(data, path):
                continue
            identity = TelegramLauncherFile(candidate_id, path, data, mode)
            offer = detect_policy(identity, data)
            if offer is None or offer.id != TELEGRAM_POLICY_ID:
                raise TelegramInspectionError(
                    f"exact Telegram desktop ID has unfamiliar launcher metadata at {path}"
                )
            effective.append(identity)
    return effective


__all__ = [
    "TelegramInspectionError",
    "TelegramLauncherFile",
    "discover_effective_telegram_launchers",
    "find_telegram_autostart_bypass",
    "list_telegram_autostart_bypasses",
]
