"""Settings workflow orchestration; mutation policy stays in domain modules."""

from __future__ import annotations

import os
import stat
import uuid
from dataclasses import dataclass, replace
from pathlib import Path
from typing import Any

from .artwork import LibraryStore, favorite_library_item
from .bundles import (
    MAX_BUNDLE_BYTES,
    export_bundle,
    inspect_bundle,
    preview_import,
    read_bundle_artwork,
)
from .discovery_watch import discovery_snapshot
from .entries import scan_all
from .images import prepare_image
from .launcher_policies import TELEGRAM_POLICY_ID
from .maintain import build_maintenance_report
from .overrides import MutationPrecondition, PreconditionError, sha256_bytes
from .safe_files import read_regular_file_no_follow
from .sets import SetInfo, delete_set, list_sets, preview_restore, save_set, set_path, sets_dir

PLAN = "tech.norvi.IconPlan1"
BATCH = "tech.norvi.IconBatchResult1"
ASSET = "tech.norvi.SettingsAsset1"
METHODS = {
    "SetFavorite",
    "SaveSet",
    "DeleteSet",
    "PrepareSetApply",
    "PrepareBulkRestore",
    "PrepareImport",
    "ApplyPlan",
    "PrepareExport",
    "PreviewMaintenance",
    "SetLauncherPolicy",
}
CAPABILITIES = [
    "icons.favorites.v1",
    "icons.sets.write.v1",
    "icons.plans.v1",
    "icons.backups.v1",
    "icons.maintenance-preview.v1",
    "icons.recovery.v1",
    "icons.policy.v1",
]


@dataclass
class PlanData:
    kind: str
    rows: list[tuple[str, str, str, str, str]]
    preconditions: dict[str, MutationPrecondition]
    state_hash: str | None
    source: Path | None = None
    manifest: Any = None


def error(code: str, message: str):
    from .service_core import ServiceError

    return ServiceError(code, message)


def file_digest(path: Path, limit: int = MAX_BUNDLE_BYTES) -> str | None:
    try:
        data, _mode = read_regular_file_no_follow(path, max_bytes=limit)
    except FileNotFoundError:
        return None
    return sha256_bytes(data)


def sets_snapshot(manager: Any) -> tuple[list[SetInfo], dict[str, str]]:
    """Bind list metadata and mutation preconditions to the same observed files."""
    directory = sets_dir(manager)
    paths = sorted(directory.glob("*.zip"))
    before, _watches = discovery_snapshot([], [directory, *paths])
    infos = list_sets(manager)
    hashes = {}
    for info in infos:
        if info.error is None:
            digest = file_digest(set_path(manager, info.name))
            if digest is None:
                raise error("Conflict", "Saved sets changed during discovery; refresh them")
            hashes[info.name] = digest
    after, _watches = discovery_snapshot([], [directory, *sorted(directory.glob("*.zip"))])
    if before != after:
        raise error("Conflict", "Saved sets changed during discovery; refresh them")
    return infos, hashes


def reviewed_set(core: Any, revision: int, name: str, *, allow_absent: bool) -> str:
    """Use the reviewed snapshot, never a new baseline acquired at commit time."""
    with core.lock:
        reviewed(core, revision)
        if "sets" in core.family_errors:
            raise error("Conflict", "Saved sets need to be refreshed before making changes")
        if name in core.set_hashes:
            return core.set_hashes[name]
        if not allow_absent:
            raise error("Conflict", "The saved set is not in the reviewed selection")
        return ""


def ids(values: list[str]) -> list[str]:
    if len(values) > 1000 or len(set(values)) != len(values):
        raise error("InvalidArgument", "Select at most 1000 distinct applications")
    if any(not value or len(value.encode()) > 255 or "\0" in value for value in values):
        raise error("InvalidArgument", "Invalid application ID")
    return values


def reviewed(core: Any, revision: int) -> None:
    with core.lock:
        core._require_ready()
        if revision != core.revision:
            raise error("Conflict", "State changed; review the current selection")


def stage_fd(core: Any, descriptor: int, operation: Any) -> Path:
    info = os.fstat(descriptor)
    if not stat.S_ISREG(info.st_mode) or not 0 < info.st_size <= MAX_BUNDLE_BYTES:
        raise error("InputTooLarge", "Bundle input must be a bounded regular file")
    bundle_budget(core, info.st_size)
    path = core.temp_dir / f"bundle-{uuid.uuid4().hex}.zip"
    try:
        with path.open("xb") as output:
            offset = 0
            while chunk := os.pread(descriptor, min(65536, MAX_BUNDLE_BYTES + 1 - offset), offset):
                offset += len(chunk)
                if offset > MAX_BUNDLE_BYTES:
                    raise error("InputTooLarge", "Bundle grew beyond the source limit")
                output.write(chunk)
                core.checkpoint(operation, "validate")
        return path
    except BaseException:
        path.unlink(missing_ok=True)
        raise


def bundle_budget(core: Any, additional: int) -> None:
    core.collect_resources()
    if (
        sum(item.stat().st_size for item in core.temp_dir.glob("bundle-*.zip")) + additional
        > 512 * 1024 * 1024
    ):
        raise error("Busy", "Release older bundle results before requesting another")


def make_plan(core: Any, owner: str, kind: str, source: Path | None = None) -> str:
    entries = scan_all(include_no_display=True, directories=core.application_dirs)
    by_id = {entry.desktop_id: entry for entry in entries}
    state_hash = file_digest(core.manager.store.state_file, 1024 * 1024)
    loaded = core.manager.store.load()
    manifest = inspect_bundle(source) if source is not None else None
    if manifest is not None:
        classified = preview_import(core.manager, manifest, entries)
        rows = [
            (
                item.desktop_id,
                by_id[item.desktop_id].name if item.desktop_id in by_id else item.desktop_id,
                item.action,
                item.action,
                item.detail,
            )
            for item in classified
        ]
    else:
        raise error("InvalidArgument", "Import plan requires a bundle")
    preconditions = {}
    for identity, _name, action, _code, _message in rows:
        if action == "apply" and identity in by_id:
            preconditions[identity] = replace(
                core._precondition(by_id[identity], loaded.records.get(identity)),
                state_sha256=state_hash,
            )
    data = PlanData(kind, rows, preconditions, state_hash, source, manifest)
    ids([row[0] for row in rows])
    return core.resource(
        PLAN,
        dict(
            Kind=kind,
            Revision=core.revision,
            ItemCount=len(rows),
            CanApply=any(row[2] == "apply" for row in rows),
            Warnings=[],
        ),
        owner,
        data,
        cleanup=(lambda: source.unlink(missing_ok=True)) if source else None,
    )


def restore_plan(core: Any, owner: str, desktop_ids: list[str]) -> str:
    entries = scan_all(include_no_display=True, directories=core.application_dirs)
    by_id = {entry.desktop_id: entry for entry in entries}
    loaded = core.manager.store.load()
    state_hash = file_digest(core.manager.store.state_file, 1024 * 1024)
    classified = preview_restore(core.manager, ids(desktop_ids) or None, entries)
    ids([item.desktop_id for item in classified])
    rows, preconditions = [], {}
    for item in classified:
        rows.append(
            (
                item.desktop_id,
                by_id[item.desktop_id].name if item.desktop_id in by_id else item.desktop_id,
                item.action,
                item.action,
                item.detail,
            )
        )
        if item.action == "restore" and item.desktop_id in by_id:
            preconditions[item.desktop_id] = replace(
                core._precondition(by_id[item.desktop_id], loaded.records.get(item.desktop_id)),
                state_sha256=state_hash,
            )
    return core.resource(
        PLAN,
        dict(
            Kind="bulk-restore",
            Revision=core.revision,
            ItemCount=len(rows),
            CanApply=any(row[2] == "restore" for row in rows),
            Warnings=[],
        ),
        owner,
        PlanData("bulk-restore", rows, preconditions, state_hash),
    )


def apply_plan(core: Any, request: str, path: str, owner: str) -> str:
    from .service_core import Cancelled

    # Receipt lookup precedes resource validation so a retry never replays writes.
    if core.lookup(request)[1] != "/":
        return core.submit(request, "ApplyPlan", [path], lambda _operation: ("/", ""))
    resource = core.pin_resource(path, owner, PLAN)
    data = resource.payload
    if data.kind == "maintenance-preview":
        core.unpin_resource(path)
        raise error("Unsupported", "Maintenance preview is read-only")

    def work(operation):
        current_state = data.state_hash
        results: list[tuple[str, str, str, str, list[str]]] = []
        completed = 0
        for index, (identity, _name, action, code, message) in enumerate(data.rows):
            if operation.cancelled.is_set():
                results.append(
                    (identity, "not-started", "cancelled", "Stopped before this application", [])
                )
                continue
            if action not in ("apply", "restore"):
                results.append((identity, "skipped", code, message, []))
                continue
            precondition = data.preconditions.get(identity)
            if precondition is None:
                results.append(
                    (identity, "skipped", "conflict", "No reviewed safe launcher snapshot", [])
                )
                continue
            try:
                core.checkpoint(operation, "validate")
                expected = replace(precondition, state_sha256=current_state)
                core.manager.last_warnings.clear()
                if action == "apply":
                    item = next(item for item in data.manifest.items if item.desktop_id == identity)
                    image = read_bundle_artwork(data.source, item.sha256)
                    temporary = core.temp_dir / f"import-{uuid.uuid4().hex}.png"
                    try:
                        temporary.write_bytes(image)
                        prepared = prepare_image(temporary)
                    finally:
                        temporary.unlink(missing_ok=True)
                    entry = next(
                        (
                            entry
                            for entry in scan_all(
                                include_no_display=True, directories=core.application_dirs
                            )
                            if entry.desktop_id == identity
                        ),
                        None,
                    )
                    if entry is None:
                        raise FileNotFoundError("Application was removed after preview")
                    core.checkpoint(operation, "commit", commit=True)
                    core.manager.apply_prepared_override(
                        entry, prepared, Path("bundle-artwork.png"), precondition=expected
                    )
                else:
                    core.checkpoint(operation, "commit", commit=True)
                    core.manager.reset_override(identity, precondition=expected)
                current_state = core.manager.last_commit_state_sha256
                completed += 1
                results.append(
                    (
                        identity,
                        "succeeded",
                        "applied" if action == "apply" else "restored",
                        "Icon applied" if action == "apply" else "Original icon restored",
                        list(core.manager.last_warnings),
                    )
                )
            except Exception as exc:
                if isinstance(exc, Cancelled):
                    results.append(
                        (
                            identity,
                            "not-started",
                            "cancelled",
                            "Stopped before this application",
                            [],
                        )
                    )
                else:
                    outcome = "skipped" if isinstance(exc, PreconditionError) else "failed"
                    results.append((identity, outcome, core.error_code(exc), str(exc)[:4096], []))
            operation.properties.update(
                CanCancel=True,
                CompletedUnits=index + 1,
                TotalUnits=len(data.rows),
                Progress=int((index + 1) * 9000 / max(1, len(data.rows))),
            )
        partial = any(row[1] != "succeeded" for row in results)
        operation.properties["Partial"] = partial
        if operation.cancelled.is_set():
            operation.final_state, operation.final_code = (
                "cancelled",
                "cancelled-partial" if completed else "cancelled",
            )
        elif partial:
            operation.final_code = "partial-results"
        results = [
            (
                identity,
                outcome,
                code,
                message.encode()[:512].decode(errors="ignore"),
                [warning.encode()[:255].decode(errors="ignore") for warning in warnings[:8]],
            )
            for identity, outcome, code, message, warnings in results
        ]
        operation.batch_rows = results
        core.refresh()
        return core.resource(BATCH, {}, owner, results), BATCH

    try:
        return core.submit(
            request,
            "ApplyPlan",
            [path],
            work,
            cleanup=lambda: core.unpin_resource(path),
            reserve_bytes=16384 + len(data.rows) * 4096,
        )
    except BaseException:
        core.unpin_resource(path)
        raise


def submit(
    core: Any, owner: str, method: str, args: tuple[Any, ...], descriptor: int | None = None
) -> str:
    request = args[0]
    if method == "ApplyPlan":
        return apply_plan(core, request, args[1], owner)

    def work(operation):
        if method == "SetFavorite":
            _request, artwork, favorite, revision = args
            reviewed(core, revision)
            core.checkpoint(operation, "commit", commit=True)
            if favorite:
                favorite_library_item(core.manager, artwork)
            else:
                LibraryStore(core.manager.store).remove_favorite(artwork)
            core.refresh()
            return "/", ""
        if method == "SaveSet":
            _request, name, selected, revision = args
            selected = ids(selected)
            set_path(core.manager, name)
            expected = reviewed_set(core, revision, name, allow_absent=True)
            core.checkpoint(operation, "commit", commit=True)
            save_set(core.manager, name, selected or None, expected_destination_sha256=expected)
            core.refresh()
            return "/", ""
        if method == "DeleteSet":
            _request, name, revision = args
            set_path(core.manager, name)
            expected = reviewed_set(core, revision, name, allow_absent=False)
            core.checkpoint(operation, "commit", commit=True)
            delete_set(core.manager, name, expected_destination_sha256=expected)
            core.refresh()
            return "/", ""
        if method == "PrepareSetApply":
            name = args[1]
            source = set_path(core.manager, name)
            body, _mode = read_regular_file_no_follow(source, max_bytes=MAX_BUNDLE_BYTES)
            bundle_budget(core, len(body))
            path = core.temp_dir / f"bundle-{uuid.uuid4().hex}.zip"
            try:
                path.write_bytes(body)
                result = make_plan(core, owner, "set-apply", path)
            except BaseException:
                path.unlink(missing_ok=True)
                raise
            return result, PLAN
        if method == "PrepareImport":
            if descriptor is None:
                raise error("InvalidArgument", "Import requires a Unix FD")
            path = stage_fd(core, descriptor, operation)
            try:
                result = make_plan(core, owner, "bundle-import", path)
            except BaseException:
                path.unlink(missing_ok=True)
                raise
            return result, PLAN
        if method == "PrepareBulkRestore":
            return restore_plan(core, owner, args[1]), PLAN
        if method == "PrepareExport":
            selected = ids(args[1])
            bundle_budget(core, MAX_BUNDLE_BYTES)
            path = core.temp_dir / f"bundle-{uuid.uuid4().hex}.zip"
            try:
                core.checkpoint(operation, "validate")
                export_bundle(core.manager, path, desktop_ids=selected or None)
                body, _mode = read_regular_file_no_follow(path, max_bytes=MAX_BUNDLE_BYTES)
                result = core.resource(
                    ASSET,
                    dict(
                        Kind="icon-bundle",
                        MimeType="application/zip",
                        SizeBytes=len(body),
                        Sha256=sha256_bytes(body),
                        Width=0,
                        Height=0,
                    ),
                    owner,
                    path,
                    cleanup=lambda: path.unlink(missing_ok=True),
                )
            except BaseException:
                path.unlink(missing_ok=True)
                raise
            return result, ASSET
        if method == "PreviewMaintenance":
            core.checkpoint(operation, "scan")
            report, _attention = build_maintenance_report(manager=core.manager, dry_run=True)
            rows = []
            for section, action in [
                ("repaired", "repair"),
                ("upstream_updated", "update"),
                ("icons_followed", "follow-upstream"),
                ("needs_review", "review"),
                ("failed", "failed"),
            ]:
                for item in report.get(section, []):
                    identity = str(item.get("desktop_id", ""))
                    rows.append(
                        (
                            identity,
                            identity,
                            action,
                            str(item.get("code", action)),
                            str(item.get("message", action))[:4096],
                        )
                    )
            data = PlanData("maintenance-preview", rows, {}, None)
            if len(rows) > 1000:
                raise error("InputTooLarge", "Maintenance preview exceeds 1000 applications")
            return core.resource(
                PLAN,
                dict(
                    Kind=data.kind,
                    Revision=core.revision,
                    ItemCount=len(rows),
                    CanApply=False,
                    Warnings=[],
                ),
                owner,
                data,
            ), PLAN
        if method == "SetLauncherPolicy":
            _request, identity, policy, enabled, revision = args
            if policy != TELEGRAM_POLICY_ID:
                raise error("Unsupported", "Unknown launcher policy")
            reviewed(core, revision)
            row = core.catalog.get(identity)
            if not row or row["precondition"] is None:
                raise error("Conflict", "No safe reviewed launcher")
            core.checkpoint(operation, "commit", commit=True)
            core.manager.set_launcher_policy(
                identity, policy if enabled else None, precondition=row["precondition"]
            )
            core.refresh()
            return "/", ""
        raise error("Unsupported", "Unknown workflow")

    cleanup = (lambda: os.close(descriptor)) if descriptor is not None else None
    try:
        return core.submit(
            request,
            method,
            list(args[1:]) if descriptor is None else [],
            work,
            duplicate=cleanup,
            cleanup=cleanup,
        )
    except BaseException:
        if cleanup:
            cleanup()
        raise
