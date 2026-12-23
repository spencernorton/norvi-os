"""Headless self-maintenance: keep managed overrides healthy unattended.

Repair is transactional, and ``maintain`` runs it unattended from the
systemd path and timer units.  It repairs what is provably safe and reports
the rest for human review in Settings instead of guessing:

- drifted or missing overrides are repaired through the ordinary
  transaction, which preserves every launcher byte except ``Icon=`` (plus
  any owned policy edits);
- a stale created shadow takes its system launcher's update automatically
  only when the copy still hashes to exactly what Icon Manager last wrote,
  proving nobody made a deliberate local edit in between;
- an application that ships a visibly new icon underneath a custom one gets
  its new icon back (the custom one stays in history), but only when the
  shadow copy is Icon Manager's own, unedited since it was written: the same
  proof the upstream-update path requires.  Otherwise it is reported;
- orphaned records, externally edited stale copies, unsafe launcher paths,
  and any per-record failure land in ``needs_review``/``failed`` and make the
  exit status nonzero so the calling unit notifies.  Apart from retiring a
  custom icon the application itself has superseded, nothing here ever
  restores, forgets, or adopts: those remain human choices in Settings.
"""
from __future__ import annotations

import contextlib
import json
import shutil
import subprocess
from collections.abc import Mapping, Sequence
from datetime import UTC, datetime
from pathlib import Path
from typing import Any, TextIO

from . import __version__
from .doctor import stale_shadow_issues
from .entries import (
    Entry,
    find_system_original,
    launcher_body_without_icon,
    scan_all,
)
from .launcher_policies import LauncherPolicyError
from .overrides import (
    ExternallyEditedShadowError,
    MutationPrecondition,
    OverrideManager,
    PreconditionError,
    ReconciliationStatus,
    sha256_file,
)
from .state import OverrideRecord, StateError
from .upstream_icons import (
    Baseline,
    BaselineStore,
    active_icon_theme,
    describe,
    observe,
    visibly_changed,
)


def _matches_upstream_apart_from_icon(
    manager: OverrideManager, record: OverrideRecord, desktop_id: str
) -> bool:
    """True if a created shadow still mirrors its system original but for Icon=."""

    original = find_system_original(
        desktop_id, directories=manager.application_dirs
    )
    if original is None:
        return False
    try:
        target = manager._safe_target_path(
            Path(record.target_path)
            if record.target_path
            else manager.user_applications / f"{desktop_id}.desktop"
        )
        return launcher_body_without_icon(target) == launcher_body_without_icon(
            original.path, source=True
        )
    except (OSError, StateError, ValueError):
        return False


def _dry_run_repair_is_review(manager: OverrideManager, item: Any) -> bool:
    """Dry-run mirror of the unattended-repair gate enforced under the lock."""

    record = item.record
    if not record.created_override_file:
        return False
    try:
        target = manager._safe_target_path(
            Path(record.target_path)
            if record.target_path
            else manager.user_applications / f"{item.desktop_id}.desktop"
        )
    except (StateError, ValueError):
        return False  # Classified launcher_path_unsafe downstream instead.
    if not target.is_file():
        return False  # Missing shadow: planned recreation.
    if _unedited_since_apply(manager, record, item.desktop_id):
        return False
    return not _matches_upstream_apart_from_icon(
        manager, record, item.desktop_id
    )


def _unedited_since_apply(
    manager: OverrideManager, record: OverrideRecord, desktop_id: str
) -> bool:
    """True only if the shadow copy still equals Icon Manager's last write."""

    if not record.applied_desktop_sha256:
        return False
    try:
        target = manager._safe_target_path(
            Path(record.target_path)
            if record.target_path
            else manager.user_applications / f"{desktop_id}.desktop"
        )
        return (
            target.is_file()
            and sha256_file(target) == record.applied_desktop_sha256
        )
    except (OSError, StateError, ValueError):
        return False


def build_maintenance_report(
    *,
    manager: OverrideManager | None = None,
    entries: Sequence[Entry] | None = None,
    dry_run: bool = False,
) -> tuple[dict[str, Any], bool]:
    """Run (or, with ``dry_run``, only classify) one maintenance pass."""

    manager = manager or OverrideManager()
    repaired: list[dict[str, Any]] = []
    upstream_updated: list[dict[str, Any]] = []
    icons_followed: list[dict[str, Any]] = []
    needs_review: list[dict[str, Any]] = []
    failed: list[dict[str, Any]] = []

    # StateStore.load() can interpret legacy records without persisting them.
    # A preview must not migrate state or create the writer's lock directory.
    if not dry_run:
        manager.ensure_migrated()
    loaded = manager.store.load()
    records: Mapping[str, OverrideRecord] = loaded.records
    available: Sequence[Entry] = []
    if records:
        available = scan_all(directories=manager.application_dirs) if entries is None else entries
    stale = {
        issue["desktop_id"]: issue
        for issue in stale_shadow_issues(manager, records, include_untouched=True)
    }

    active: list[Any] = []
    for item in (manager.reconcile(available) if records else []):
        if item.status is ReconciliationStatus.ORPHANED:
            needs_review.append(
                {
                    "desktop_id": item.desktop_id,
                    "code": "override_orphaned",
                    "message": item.reason,
                }
            )
            continue

        # Decide stale shadows before any repair: repairing first would
        # record the stale copy's hash as the applied value and launder a
        # deliberate local edit into looking untouched on the next pass.
        issue = stale.pop(item.desktop_id, None)
        if issue is not None:
            if not _unedited_since_apply(manager, item.record, item.desktop_id):
                needs_review.append(
                    {
                        "desktop_id": item.desktop_id,
                        "code": "launcher_upstream_changed",
                        "message": issue["message"],
                    }
                )
                continue
            if dry_run:
                upstream_updated.append(
                    {"desktop_id": item.desktop_id, "planned": True}
                )
                continue
            try:
                manager.take_upstream_update(item.desktop_id, available)
            except (
                FileNotFoundError,
                LauncherPolicyError,
                LookupError,
                OSError,
                StateError,
                ValueError,
            ) as exc:
                failed.append(
                    {
                        "desktop_id": item.desktop_id,
                        "code": "upstream_update_failed",
                        "message": str(exc),
                    }
                )
            else:
                upstream_updated.append({"desktop_id": item.desktop_id})
            continue

        if item.status is ReconciliationStatus.ACTIVE:
            active.append(item)
            continue

        # Drifted or missing: unattended repair is the safe driver.  The
        # created-shadow edit gate is enforced again inside the repair
        # transaction under the state lock; the check below only keeps a
        # dry run's classification faithful (a missing shadow is planned
        # recreation, an edited one is review).
        if dry_run and _dry_run_repair_is_review(manager, item):
            needs_review.append(
                {
                    "desktop_id": item.desktop_id,
                    "code": "launcher_externally_edited",
                    "message": item.reason,
                }
            )
            continue
        if not item.launcher_path_safe:
            needs_review.append(
                {
                    "desktop_id": item.desktop_id,
                    "code": "launcher_path_unsafe",
                    "message": item.reason,
                }
            )
            continue
        if dry_run:
            repaired.append({"desktop_id": item.desktop_id, "planned": True})
            continue
        try:
            manager.repair(item.desktop_id, available, unattended=True)
        except ExternallyEditedShadowError as exc:
            needs_review.append(
                {
                    "desktop_id": item.desktop_id,
                    "code": "launcher_externally_edited",
                    "message": str(exc),
                }
            )
        except (
            FileNotFoundError,
            LauncherPolicyError,
            LookupError,
            OSError,
            StateError,
            ValueError,
        ) as exc:
            failed.append(
                {
                    "desktop_id": item.desktop_id,
                    "code": "repair_failed",
                    "message": str(exc),
                }
            )
        else:
            repaired.append({"desktop_id": item.desktop_id})

    # A stale shadow whose record also needed repair is reported above once;
    # any left here belong to records reconciliation classified before the
    # loop could pair them (defensive: keep them visible, never silent).
    for desktop_id, issue in sorted(stale.items()):
        needs_review.append(
            {
                "desktop_id": desktop_id,
                "code": "launcher_upstream_changed",
                "message": issue["message"],
            }
        )

    _follow_upstream_icons(
        manager,
        active,
        list(records),
        dry_run=dry_run,
        followed=icons_followed,
        needs_review=needs_review,
        failed=failed,
    )

    attention = bool(needs_review or failed)
    report: dict[str, Any] = {
        "application": "icon-manager",
        "version": __version__,
        "checked_at": datetime.now(UTC).isoformat(timespec="seconds"),
        "dry_run": dry_run,
        "attention_needed": attention,
        "repaired": repaired,
        "upstream_updated": upstream_updated,
        "icons_followed": icons_followed,
        "needs_review": needs_review,
        "failed": failed,
    }
    return report, attention


def _follow_upstream_icons(
    manager: OverrideManager,
    active: Sequence[Any],
    managed_ids: Sequence[str],
    *,
    dry_run: bool,
    followed: list[dict[str, Any]],
    needs_review: list[dict[str, Any]],
    failed: list[dict[str, Any]],
) -> None:
    """Retire custom icons whose application has since shipped a new one.

    The first pass that sees an override records a picture of the
    application's own icon (a baseline); a later pass that finds that picture
    visibly different restores the original launcher, so the new icon shows.
    A new custom icon re-baselines, because whoever applied it saw the icon
    the application had then.
    """

    store = BaselineStore(manager.store.data_dir)
    baselines = store.load()
    before = dict(baselines)
    theme = active_icon_theme() if active else ""
    for item in active:
        record: OverrideRecord = item.record
        original = find_system_original(
            item.desktop_id, directories=manager.application_dirs
        )
        if original is None or not original.icon:
            continue
        baseline = baselines.get(item.desktop_id)
        seen = observe(item.desktop_id, original.icon, theme=theme, baseline=baseline)
        if seen is None:
            continue
        fresh = Baseline(
            record.managed_image_sha256,
            record.updated_at,
            original.icon,
            seen.signature,
            str(seen.path),
            seen.source_sha256,
        )
        if (
            baseline is None
            or baseline.managed_image_sha256 != record.managed_image_sha256
            or baseline.override_updated_at != record.updated_at
            # Same Icon=, different file: the desktop's lookup moved (icon
            # theme switched, sizes added or removed). That is not the
            # application shipping new artwork, so re-baseline, never retire.
            or (baseline.icon == original.icon and baseline.source != fresh.source)
        ):
            baselines[item.desktop_id] = fresh
            continue
        if not visibly_changed(baseline.signature, seen.signature):
            # Preserve the original visual baseline across a succession of tiny
            # changes. Cache bytes only when the thumbnail is actually equal.
            if baseline.signature == seen.signature and fresh != baseline:
                baselines[item.desktop_id] = fresh
            continue
        entry = {"desktop_id": item.desktop_id, "name": original.name}
        if not (
            record.created_override_file
            and _unedited_since_apply(manager, record, item.desktop_id)
        ):
            needs_review.append(
                {
                    **entry,
                    "code": "icon_upstream_changed",
                    "message": (
                        f"{original.name} ships a new icon, but its launcher copy "
                        "was edited outside Icon Manager, so the custom icon was "
                        "kept. Restore the original in Settings > Icons to use it."
                    ),
                }
            )
            continue
        if dry_run:
            followed.append({**entry, "planned": True})
            continue
        try:
            # The image probe runs outside the transaction. Only retire the
            # exact override and launcher that the probe was evaluating.
            state = sha256_file(manager.store.state_file)
            if manager.store.load().records.get(item.desktop_id) != record:
                raise PreconditionError("the custom icon changed during maintenance")
            result = manager.reset_override(
                item.desktop_id,
                precondition=MutationPrecondition(state, record.applied_desktop_sha256),
            )
        except PreconditionError:
            needs_review.append(
                {
                    **entry,
                    "code": "icon_upstream_changed",
                    "message": "The launcher or icon changed. Review it in Settings > Icons.",
                }
            )
            continue
        except (
            FileNotFoundError,
            LauncherPolicyError,
            LookupError,
            OSError,
            StateError,
            ValueError,
        ) as exc:
            failed.append(
                {**entry, "code": "icon_follow_failed", "message": str(exc)}
            )
            continue
        if result.changed:
            followed.append(entry)
            baselines.pop(item.desktop_id, None)
    for desktop_id in set(baselines) - set(managed_ids):
        # No longer managed (restored or forgotten): a stale baseline must
        # not judge a custom icon applied months from now.
        baselines.pop(desktop_id, None)
    if not dry_run and baselines != before:
        try:
            store.save(baselines)
        except OSError as exc:
            # Without saved baselines no later pass can see a new icon, so a
            # failed write is reported, not swallowed.
            failed.append(
                {
                    "desktop_id": "-",
                    "code": "icon_baselines_unsaved",
                    "message": f"could not save {store.path}: {exc}",
                }
            )


def _previous_attention_keys(manager: OverrideManager) -> set[tuple[str, str]]:
    """Attention items the last completed pass already notified about."""

    path = manager.store.data_dir / "maintain-last.json"
    try:
        previous = json.loads(path.read_text(encoding="utf-8"))
    except (OSError, ValueError):
        return set()
    keys: set[tuple[str, str]] = set()
    if isinstance(previous, Mapping):
        for section in ("needs_review", "failed"):
            for item in previous.get(section) or []:
                if isinstance(item, Mapping):
                    keys.add(
                        (str(item.get("desktop_id")), str(item.get("code")))
                    )
    return keys


# Notifications belong to the Settings Icons panel: the desktop-entry hint
# lets GNOME Shell show the panel's name and icon and open it on click.
NOTIFICATION_DESKTOP_ENTRY = "gnome-icons-panel"
NOTIFICATION_ICON = "org.gnome.Settings-icons-symbolic"


def send_notification(title: str, body: str) -> None:
    """Best-effort desktop notification; never fails the calling command."""

    executable = shutil.which("notify-send")
    if executable is None:
        return
    with contextlib.suppress(OSError, subprocess.TimeoutExpired):
        subprocess.run(
            [
                executable,
                "-a",
                "Icons",
                "-i",
                NOTIFICATION_ICON,
                f"--hint=string:desktop-entry:{NOTIFICATION_DESKTOP_ENTRY}",
                title,
                body,
            ],
            capture_output=True,
            timeout=30,
            check=False,
        )


def _write_last_report(manager: OverrideManager, report: Mapping[str, Any]) -> None:
    """Leave the newest pass where a human (or doctor session) can find it."""

    path = manager.store.data_dir / "maintain-last.json"
    try:
        path.parent.mkdir(parents=True, exist_ok=True)
        temporary = path.with_suffix(".json.tmp")
        temporary.write_text(
            json.dumps(report, indent=2, sort_keys=True) + "\n",
            encoding="utf-8",
        )
        temporary.chmod(0o600)
        temporary.replace(path)
    except OSError:
        pass  # Advisory only; the exit status already carried the verdict.


def render_text(report: Mapping[str, Any]) -> str:
    lines = [f"Icon Manager {report['version']} maintenance"]
    if report.get("dry_run"):
        lines.append("(dry run: nothing was changed)")
    for key, label in (
        ("repaired", "Repaired"),
        ("upstream_updated", "Upstream updates taken"),
        ("icons_followed", "New application icon adopted"),
        ("needs_review", "Needs review"),
        ("failed", "Failed"),
    ):
        for item in report.get(key, []):
            suffix = f": {item['message']}" if item.get("message") else ""
            planned = " (planned)" if item.get("planned") else ""
            lines.append(f"{label}: {item['desktop_id']}{planned}{suffix}")
    if not any(report.get(key) for key, _ in (
        ("repaired", ""),
        ("upstream_updated", ""),
        ("icons_followed", ""),
        ("needs_review", ""),
        ("failed", ""),
    )):
        lines.append("All managed overrides are healthy.")
    lines.append(
        "Attention needed." if report["attention_needed"] else "Done."
    )
    return "\n".join(lines) + "\n"


def run_maintain(
    *,
    json_output: bool = False,
    dry_run: bool = False,
    notify_review: bool = False,
    output: TextIO,
    manager: OverrideManager | None = None,
) -> int:
    manager = manager or OverrideManager()
    try:
        report, attention = build_maintenance_report(
            manager=manager, dry_run=dry_run
        )
    except (LauncherPolicyError, OSError, StateError, ValueError) as exc:
        # A pass-wide failure (corrupt state, unreadable launcher tree) is
        # exactly what unattended maintenance must surface, not traceback
        # on: persist and notify through the same path as any other pass.
        report = {
            "application": "icon-manager",
            "version": __version__,
            "checked_at": datetime.now(UTC).isoformat(timespec="seconds"),
            "dry_run": dry_run,
            "attention_needed": True,
            "repaired": [],
            "upstream_updated": [],
            "icons_followed": [],
            "needs_review": [],
            "failed": [
                {
                    "desktop_id": "-",
                    "code": "maintenance_failed",
                    "message": str(exc),
                }
            ],
        }
        attention = True
    # The desktop notification is deduplicated against the previous pass
    # (a long-lived orphan notifies once, not on every trigger), but the
    # exit status is not: any pass still needing attention exits non-zero
    # so the calling service never reports success during an outage.
    should_notify = attention
    if not dry_run:
        previous = _previous_attention_keys(manager)
        current_keys = {
            (str(item.get("desktop_id")), str(item.get("code")))
            for section in ("needs_review", "failed")
            for item in report[section]
        }
        report["new_attention"] = sorted(
            f"{desktop_id}:{code}"
            for desktop_id, code in current_keys - previous
        )
        should_notify = bool(report["new_attention"])
        _write_last_report(manager, report)
    if json_output:
        json.dump(report, output, indent=2, sort_keys=True)
        output.write("\n")
    else:
        output.write(render_text(report))
    if notify_review and report.get("icons_followed") and not dry_run:
        send_notification(
            "New application icon",
            describe(report["icons_followed"])
            + " Bring it back from the icon's history in Settings > Icons.",
        )
    if notify_review and should_notify and not dry_run:
        send_notification(
            "Icons need review",
            "Some custom icons could not be repaired automatically. "
            "Open Settings > Icons or run: icon-manager doctor",
        )
    return 1 if attention else 0
