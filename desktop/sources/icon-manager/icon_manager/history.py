"""Bounded prior-custom-icon history (sidecar store, schema v4 untouched).

``Restore original`` returns to the upstream icon; it cannot bring back
the custom artwork a user replaced five minutes ago. This store keeps a
small content-addressed history of superseded managed artwork so a prior
custom icon can be reapplied. History lives beside state, never inside
``state.json``: the live schema stays v4.

Safety rules mirror the rest of the application: captures only happen for
verified managed bytes, reads are bounded no-follow reads with hash
verification, pruning unlinks exact validated paths (never globs), and a
corrupt index is surfaced rather than silently reset. Restoring refuses
to overwrite a launcher edited since Icon Manager last wrote it.
"""
from __future__ import annotations

import contextlib
import hashlib
import json
import os
import re
import tempfile
from collections.abc import Mapping, Sequence
from dataclasses import dataclass
from pathlib import Path
from typing import TextIO

from .entries import Entry
from .safe_files import read_regular_file_no_follow
from .state import (
    OverrideRecord,
    StateError,
    StateStore,
    atomic_write,
    durable_unlink,
    utc_now,
)

MAX_PER_APP = 5
MAX_TOTAL = 200
MAX_ARTWORK_BYTES = 64 * 1024 * 1024
_FILENAME_RE = re.compile(r"^[0-9a-f]{64}\.png$")


class HistoryError(RuntimeError):
    """History failure that must be shown to the user."""


class HistoryConflictError(HistoryError):
    """Restore refused because the launcher changed underneath us."""


@dataclass(frozen=True)
class HistoryEntry:
    desktop_id: str
    sha256: str
    captured_at: str
    source: str

    @property
    def filename(self) -> str:
        return f"{self.sha256}.png"

    def to_mapping(self) -> dict[str, str]:
        return {
            "sha256": self.sha256,
            "captured_at": self.captured_at,
            "source": self.source,
        }


def sha256_bytes(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


class HistoryStore:
    def __init__(self, store: StateStore):
        self.store = store
        self.history_dir = store.data_dir / "history"
        self.index_file = self.history_dir / "index.json"

    def _load_index(self) -> dict[str, list[HistoryEntry]]:
        if not self.index_file.exists():
            return {}
        try:
            data, _mode = read_regular_file_no_follow(
                self.index_file,
                max_bytes=16 * 1024 * 1024,
                label="history index",
            )
            raw = json.loads(data.decode("utf-8"))
        except (OSError, UnicodeError, json.JSONDecodeError) as exc:
            raise HistoryError(f"cannot read {self.index_file}: {exc}") from exc
        if not isinstance(raw, dict) or raw.get("format") != 1:
            raise HistoryError("history index has an unsupported format")
        raw_entries = raw.get("entries")
        if not isinstance(raw_entries, dict):
            raise HistoryError("history index entries must be an object")
        entries: dict[str, list[HistoryEntry]] = {}
        for desktop_id, items in raw_entries.items():
            if not isinstance(desktop_id, str) or not isinstance(items, list):
                raise HistoryError("history index is malformed")
            parsed: list[HistoryEntry] = []
            for item in items:
                if not isinstance(item, Mapping):
                    raise HistoryError("history index is malformed")
                sha = item.get("sha256")
                if not isinstance(sha, str) or not re.fullmatch(
                    r"[0-9a-f]{64}", sha
                ):
                    raise HistoryError("history index has an invalid hash")
                parsed.append(
                    HistoryEntry(
                        desktop_id,
                        sha,
                        str(item.get("captured_at", "")),
                        str(item.get("source", "")),
                    )
                )
            entries[desktop_id] = parsed
        return entries

    def _save_index(self, entries: Mapping[str, Sequence[HistoryEntry]]) -> None:
        document = {
            "format": 1,
            "entries": {
                desktop_id: [item.to_mapping() for item in items]
                for desktop_id, items in sorted(entries.items())
                if items
            },
        }
        payload = (json.dumps(document, indent=2, sort_keys=True) + "\n").encode()
        atomic_write(self.index_file, payload, 0o600)

    def list_entries(self, desktop_id: str) -> list[HistoryEntry]:
        return list(self._load_index().get(desktop_id, []))

    def list_all(self) -> dict[str, list[HistoryEntry]]:
        return {key: list(items) for key, items in self._load_index().items()}

    def capture(
        self, desktop_id: str, data: bytes, *, source: str
    ) -> HistoryEntry:
        """Retain superseded artwork bytes, pruning to the bounds.

        Callers run this under ``StateStore.locked()`` after the primary
        transaction commits; a capture failure is reported by the caller
        as a warning and never rolls back the icon change itself.
        """

        if not data or len(data) > MAX_ARTWORK_BYTES:
            raise HistoryError("refusing to retain empty or oversized artwork")
        digest = sha256_bytes(data)
        entry = HistoryEntry(desktop_id, digest, utc_now(), source)
        self.history_dir.mkdir(parents=True, exist_ok=True)
        destination = self.history_dir / entry.filename
        # Always rewrite: the name is content-addressed, and replacing a
        # planted symlink or corrupt blob heals the store (atomic_write
        # renames over the path itself, never through a link).
        atomic_write(destination, data, 0o644)
        index = self._load_index()
        current = [
            item for item in index.get(desktop_id, []) if item.sha256 != digest
        ]
        index[desktop_id] = [entry, *current]
        removed = self._prune(index)
        # Commit the pruned index before deleting anything: if the save
        # fails, the durable old index must still reference intact blobs.
        self._save_index(index)
        self._unlink_removed(index, removed)
        return entry

    def _prune(
        self, index: dict[str, list[HistoryEntry]]
    ) -> list[HistoryEntry]:
        """Trim ``index`` in memory; return entries it no longer references."""

        removed: list[HistoryEntry] = []
        for desktop_id, items in index.items():
            if len(items) > MAX_PER_APP:
                removed.extend(items[MAX_PER_APP:])
                index[desktop_id] = items[:MAX_PER_APP]
        total = sum(len(items) for items in index.values())
        if total > MAX_TOTAL:
            by_age = sorted(
                (item for items in index.values() for item in items),
                key=lambda item: item.captured_at,
            )
            excess = by_age[: total - MAX_TOTAL]
            excess_keys = {(item.desktop_id, item.sha256) for item in excess}
            for desktop_id, items in index.items():
                index[desktop_id] = [
                    item
                    for item in items
                    if (item.desktop_id, item.sha256) not in excess_keys
                ]
            removed.extend(excess)
        return removed

    def _unlink_removed(
        self,
        committed: Mapping[str, Sequence[HistoryEntry]],
        removed: Sequence[HistoryEntry],
    ) -> None:
        retained = {
            item.filename for items in committed.values() for item in items
        }
        for item in removed:
            if item.filename in retained:
                continue
            if not _FILENAME_RE.fullmatch(item.filename):
                continue
            candidate = self.history_dir / item.filename
            if candidate.is_symlink() or candidate.parent != self.history_dir:
                continue
            # An orphaned blob is harmless; the index is truth.
            with contextlib.suppress(OSError):
                durable_unlink(candidate)

    def read_entry_bytes(self, entry: HistoryEntry) -> bytes:
        if not _FILENAME_RE.fullmatch(entry.filename):
            raise HistoryError("history entry has an unsafe filename")
        path = self.history_dir / entry.filename
        try:
            data, _mode = read_regular_file_no_follow(
                path, max_bytes=MAX_ARTWORK_BYTES, label="history artwork"
            )
        except OSError as exc:
            raise HistoryError(f"history artwork is unreadable: {exc}") from exc
        if sha256_bytes(data) != entry.sha256:
            raise HistoryError("history artwork does not match its recorded hash")
        return data

    def find(self, desktop_id: str, sha256: str) -> HistoryEntry | None:
        for item in self.list_entries(desktop_id):
            if item.sha256 == sha256:
                return item
        return None


def read_prior_artwork(
    existing: OverrideRecord | None,
    *,
    managed_path: Path | None,
) -> bytes | None:
    """Snapshot verified prior artwork before a transaction replaces it."""

    if existing is None or managed_path is None:
        return None
    try:
        data, _mode = read_regular_file_no_follow(
            managed_path, max_bytes=MAX_ARTWORK_BYTES, label="managed icon"
        )
    except OSError:
        return None  # Nothing intact to retain; not a user-facing failure.
    if (
        existing.managed_image_sha256
        and sha256_bytes(data) != existing.managed_image_sha256
    ):
        return None  # Bytes on disk are not the artwork we recorded.
    return data


def retain_prior_artwork(
    store: StateStore,
    existing: OverrideRecord | None,
    data: bytes | None,
) -> str | None:
    """Persist a pre-transaction snapshot; returns a warning or ``None``."""

    if existing is None or data is None:
        return None
    try:
        HistoryStore(store).capture(
            existing.desktop_id,
            data,
            source=existing.applied_icon_source or "managed icon",
        )
    except (HistoryError, OSError) as exc:
        return f"previous icon could not be kept in history: {exc}"
    return None


def restore_history_entry(
    manager: object,
    desktop_id: str,
    sha256: str,
    entries: Sequence[Entry] | None = None,
) -> OverrideRecord:
    """Reapply a retained prior icon through the ordinary transaction."""

    from .entries import scan_all
    from .overrides import OverrideManager

    if not isinstance(manager, OverrideManager):
        raise TypeError("manager must be an OverrideManager")
    history = HistoryStore(manager.store)
    item = history.find(desktop_id, sha256)
    if item is None:
        raise HistoryError(f"no history entry {sha256} for {desktop_id!r}")
    available = list(
        scan_all(directories=manager.application_dirs)
        if entries is None
        else entries
    )
    entry = next((e for e in available if e.desktop_id == desktop_id), None)
    if entry is None:
        raise HistoryError(f"application {desktop_id!r} is not installed")
    for reconciled in manager.reconcile(available):
        if reconciled.desktop_id == desktop_id and reconciled.externally_edited:
            raise HistoryConflictError(
                "the launcher was edited outside Icon Manager; "
                "review it before restoring a previous icon"
            )
    data = history.read_entry_bytes(item)
    manager.store.data_dir.mkdir(parents=True, exist_ok=True)
    descriptor, temporary_name = tempfile.mkstemp(
        prefix=".history-restore-",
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


def history_warnings(manager: object) -> list[str]:
    """Retention warnings the manager recorded for the last operation."""

    warnings = getattr(manager, "last_warnings", None) or ()
    return [str(item) for item in warnings if "history" in str(item)]


def run_history_command(
    action: str,
    desktop_id: str | None,
    sha256: str | None,
    *,
    json_output: bool = False,
    output: TextIO,
    manager: object = None,
) -> int:
    """Headless ``history list|restore`` driver."""

    from .overrides import OverrideManager

    instance = manager if isinstance(manager, OverrideManager) else OverrideManager()
    store = HistoryStore(instance.store)
    payload: dict[str, object]
    warnings: list[str] = []
    try:
        if action == "list":
            if desktop_id:
                items = store.list_entries(desktop_id)
                grouped = {desktop_id: items}
            else:
                grouped = store.list_all()
            payload = {
                "action": "list",
                "entries": {
                    key: [item.to_mapping() for item in values]
                    for key, values in sorted(grouped.items())
                },
            }
            code = 0
        elif action == "restore":
            if not desktop_id or not sha256:
                raise HistoryError("restore needs a desktop ID and a hash")
            restore_history_entry(instance, desktop_id, sha256)
            payload = {
                "action": "restore",
                "desktop_id": desktop_id,
                "sha256": sha256,
                "restored": True,
            }
            warnings = history_warnings(instance)
            if warnings:
                payload["warnings"] = warnings
            code = 0
        else:  # pragma: no cover - argparse restricts the choices
            raise HistoryError(f"unknown history action {action!r}")
    except (HistoryError, OSError, ValueError, StateError) as exc:
        payload = {"action": action, "error": str(exc)}
        code = 1
    if json_output:
        json.dump(payload, output, indent=2, sort_keys=True)
        output.write("\n")
    elif "error" in payload:
        output.write(f"History {action} failed: {payload['error']}\n")
    elif action == "restore":
        output.write(f"Restored previous icon for {desktop_id}\n")
        for warning in warnings:
            output.write(f"Warning: {warning}\n")
    else:
        entries_payload = payload["entries"]
        assert isinstance(entries_payload, dict)
        for key, values in entries_payload.items():
            for item in values:
                output.write(f"{key}: {item['sha256']} ({item['captured_at']})\n")
    return code
