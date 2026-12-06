"""Saved sets and safe bulk operations over Icon Manager-owned changes.

A saved set is a named portable bundle (the exact format ``backup``
exports) kept under the data directory, so preview/apply reuse the
bundle machinery whole: per-app conflict classification, external-edit
refusal, and history capture on every apply. Bulk restore is likewise a
loop of ordinary per-app resets with isolated results — never a
wholesale menu reset, and never touching launchers Icon Manager does
not own. Orphaned records without a launcher are reported for the
Forget decision instead of being swept up silently.
"""
from __future__ import annotations

import json
import re
from collections.abc import Sequence
from dataclasses import dataclass
from pathlib import Path
from typing import Any, TextIO

from .bundles import (
    BundleError,
    BundleManifest,
    ImportPlanItem,
    apply_bundle,
    export_bundle,
    inspect_bundle,
    preview_import,
)
from .entries import Entry, scan_all
from .history import HistoryError
from .overrides import OverrideManager, PreconditionError, ReconciliationStatus, _Mutation
from .state import StateError, durable_unlink

_NAME_RE = re.compile(r"^[A-Za-z0-9][A-Za-z0-9._-]{0,63}$")


class SetError(RuntimeError):
    """Saved-set failure that must be shown to the user."""


@dataclass(frozen=True)
class SetInfo:
    name: str
    items: int | None
    created_at: str
    error: str | None

    def to_mapping(self) -> dict[str, Any]:
        return {
            "name": self.name,
            "items": self.items,
            "created_at": self.created_at,
            "error": self.error,
        }


def sets_dir(manager: OverrideManager) -> Path:
    return manager.store.data_dir / "sets"


def set_path(manager: OverrideManager, name: str) -> Path:
    if not _NAME_RE.fullmatch(name) or name in {".", ".."}:
        raise SetError(f"invalid set name: {name!r}")
    path = sets_dir(manager) / f"{name}.zip"
    if path.parent != sets_dir(manager):
        raise SetError(f"invalid set name: {name!r}")
    return path


def list_sets(manager: OverrideManager) -> list[SetInfo]:
    directory = sets_dir(manager)
    if not directory.is_dir():
        return []
    infos: list[SetInfo] = []
    for path in sorted(directory.glob("*.zip")):
        if path.is_symlink():
            infos.append(SetInfo(path.stem, None, "", "set file is a symbolic link"))
            continue
        try:
            manifest = inspect_bundle(path)
        except BundleError as exc:
            infos.append(SetInfo(path.stem, None, "", str(exc)))
            continue
        infos.append(
            SetInfo(path.stem, len(manifest.items), manifest.created_at, None)
        )
    return infos


def save_set(
    manager: OverrideManager,
    name: str,
    desktop_ids: Sequence[str] | None = None,
    *, expected_destination_sha256: str | None = None,
) -> BundleManifest:
    """Snapshot the selected (or all) managed icons as a named set."""

    path = set_path(manager, name)
    path.parent.mkdir(parents=True, exist_ok=True)
    if path.is_symlink():
        raise SetError("refusing to overwrite a set file through a symbolic link")
    with manager.store.locked():
        return export_bundle(manager, path, desktop_ids=desktop_ids,
                             expected_destination_sha256=expected_destination_sha256)


def delete_set(
    manager: OverrideManager, name: str, *, expected_destination_sha256: str | None = None
) -> bool:
    path = set_path(manager, name)
    if path.is_symlink():
        raise SetError("refusing to delete a set file through a symbolic link")
    with manager.store.locked():
        if not path.exists():
            if expected_destination_sha256:
                raise PreconditionError(
                    "The reviewed saved set was removed; refresh before deleting"
                )
            return False
        if expected_destination_sha256 is None:
            durable_unlink(path)
        else:
            manager._run_transaction([_Mutation(path, None, 0o600, "after_set_delete",
                expected_sha256=expected_destination_sha256, max_bytes=256 * 1024 * 1024,
                require_present=bool(expected_destination_sha256))])
    return True


def _existing_set_path(manager: OverrideManager, name: str) -> Path:
    path = set_path(manager, name)
    if path.is_symlink():
        raise SetError("refusing to open a set file through a symbolic link")
    if not path.exists():
        raise SetError(f"no saved set named {name!r}")
    return path


def preview_set(
    manager: OverrideManager,
    name: str,
    entries: Sequence[Entry] | None = None,
) -> list[ImportPlanItem]:
    manifest = inspect_bundle(_existing_set_path(manager, name))
    return preview_import(manager, manifest, entries)


def apply_set(
    manager: OverrideManager,
    name: str,
    entries: Sequence[Entry] | None = None,
) -> list[dict[str, Any]]:
    return apply_bundle(manager, _existing_set_path(manager, name), entries)


@dataclass(frozen=True)
class RestorePlanItem:
    desktop_id: str
    action: str  # restore | skip_orphaned | not_managed
    detail: str


def preview_restore(
    manager: OverrideManager,
    desktop_ids: Sequence[str] | None = None,
    entries: Sequence[Entry] | None = None,
) -> list[RestorePlanItem]:
    """Classify a bulk restore-original without changing anything."""

    available = list(
        scan_all(directories=manager.application_dirs)
        if entries is None
        else entries
    )
    reconciled = {
        item.desktop_id: item for item in manager.reconcile(available)
    }
    targets = (
        sorted(reconciled) if desktop_ids is None else list(desktop_ids)
    )
    plan: list[RestorePlanItem] = []
    for desktop_id in targets:
        item = reconciled.get(desktop_id)
        if item is None:
            plan.append(
                RestorePlanItem(desktop_id, "not_managed", "no managed override")
            )
        elif item.status is ReconciliationStatus.ORPHANED and item.entry is None:
            plan.append(
                RestorePlanItem(
                    desktop_id,
                    "skip_orphaned",
                    "orphaned record without a launcher; use Forget orphan",
                )
            )
        else:
            plan.append(
                RestorePlanItem(
                    desktop_id,
                    "restore",
                    "original icon will be restored",
                )
            )
    return plan


def apply_restore(
    manager: OverrideManager,
    desktop_ids: Sequence[str] | None = None,
    entries: Sequence[Entry] | None = None,
) -> list[dict[str, Any]]:
    """Restore originals per app; one failure never blocks the others."""

    plan = preview_restore(manager, desktop_ids, entries)
    results: list[dict[str, Any]] = []
    for planned in plan:
        if planned.action != "restore":
            results.append(
                {
                    "desktop_id": planned.desktop_id,
                    "action": planned.action,
                    "detail": planned.detail,
                }
            )
            continue
        try:
            result = manager.reset_override(planned.desktop_id)
        except Exception as exc:  # Per-app isolation mirrors bundle import.
            results.append(
                {
                    "desktop_id": planned.desktop_id,
                    "action": "failed",
                    "detail": str(exc),
                }
            )
            continue
        restored: dict[str, Any] = {
            "desktop_id": planned.desktop_id,
            "action": "restored" if result.changed else "unchanged",
            "detail": (
                "original restored; other launcher edits preserved"
                if result.preserved_external_edits
                else "original restored"
            )
            if result.changed
            else "no override to restore",
        }
        history_warnings = [
            warning
            for warning in manager.last_warnings
            if "history" in warning
        ]
        if history_warnings:
            restored["warning"] = "; ".join(history_warnings)
        results.append(restored)
    return results


def run_sets_command(
    action: str,
    name: str | None,
    desktop_ids: Sequence[str],
    *,
    json_output: bool = False,
    output: TextIO,
    manager: OverrideManager | None = None,
) -> int:
    """Headless ``sets list|save|preview|apply|delete|restore`` driver."""

    manager = manager or OverrideManager()
    payload: dict[str, Any]
    try:
        if action == "list":
            payload = {
                "action": "list",
                "sets": [info.to_mapping() for info in list_sets(manager)],
            }
            code = 0
        elif action in {"save", "preview", "apply", "delete"}:
            if not name:
                raise SetError(f"{action} needs a set name")
            if action == "save":
                manifest = save_set(
                    manager, name, desktop_ids=desktop_ids or None
                )
                payload = {
                    "action": "save",
                    "name": name,
                    "items": [item.desktop_id for item in manifest.items],
                }
                code = 0
            elif action == "preview":
                plan = preview_set(manager, name)
                payload = {
                    "action": "preview",
                    "name": name,
                    "plan": [
                        {
                            "desktop_id": item.desktop_id,
                            "action": item.action,
                            "detail": item.detail,
                        }
                        for item in plan
                    ],
                }
                code = 0
            elif action == "apply":
                results = apply_set(manager, name)
                payload = {"action": "apply", "name": name, "results": results}
                code = (
                    1
                    if any(
                        item["action"] in {"conflict", "failed"}
                        for item in results
                    )
                    else 0
                )
            else:
                deleted = delete_set(manager, name)
                payload = {"action": "delete", "name": name, "deleted": deleted}
                code = 0 if deleted else 1
        elif action in {"preview-restore", "restore"}:
            if action == "preview-restore":
                restore_plan = preview_restore(manager, desktop_ids or None)
                payload = {
                    "action": action,
                    "plan": [
                        {
                            "desktop_id": item.desktop_id,
                            "action": item.action,
                            "detail": item.detail,
                        }
                        for item in restore_plan
                    ],
                }
                code = 0
            else:
                results = apply_restore(manager, desktop_ids or None)
                payload = {"action": action, "results": results}
                code = (
                    1
                    if any(item["action"] == "failed" for item in results)
                    else 0
                )
        else:  # pragma: no cover - argparse restricts the choices
            raise SetError(f"unknown sets action {action!r}")
    except (
        SetError,
        BundleError,
        HistoryError,
        OSError,
        ValueError,
        StateError,
    ) as exc:
        payload = {"action": action, "error": str(exc)}
        code = 1
    if json_output:
        json.dump(payload, output, indent=2, sort_keys=True)
        output.write("\n")
    elif "error" in payload:
        output.write(f"Sets {action} failed: {payload['error']}\n")
    elif action == "list":
        for info in payload["sets"]:
            if info["error"]:
                output.write(f"{info['name']}: unreadable ({info['error']})\n")
            else:
                output.write(
                    f"{info['name']}: {info['items']} icon(s), "
                    f"saved {info['created_at']}\n"
                )
    elif action == "save":
        output.write(
            f"Saved set {payload['name']!r} with {len(payload['items'])} icon(s)\n"
        )
    elif action == "delete":
        output.write(
            f"Deleted set {payload['name']!r}\n"
            if payload["deleted"]
            else f"No saved set named {payload['name']!r}\n"
        )
    else:
        key = "plan" if action.startswith("preview") else "results"
        for item in payload[key]:
            output.write(
                f"{item['desktop_id']}: {item['action']} ({item['detail']})\n"
            )
            if item.get("warning"):
                output.write(f"  warning: {item['warning']}\n")
    return code
