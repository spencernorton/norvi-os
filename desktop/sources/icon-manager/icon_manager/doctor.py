"""Headless diagnostics for support, automation, and release verification."""
from __future__ import annotations

import json
import os
import shutil
from collections import Counter
from collections.abc import Mapping, Sequence
from datetime import UTC, datetime
from pathlib import Path
from typing import Any, TextIO

from . import STATE_SCHEMA_VERSION, __version__
from .entries import (
    Entry,
    application_directories,
    assess_entry,
    current_desktops,
    find_system_original,
    launcher_body_without_icon,
    launcher_body_without_icon_bytes,
    scan_all,
)
from .identity import identity_counts, system_launcher_ids
from .launcher_policies import LauncherPolicyError, remove_policy
from .overrides import (
    OverrideManager,
    ReconciliationStatus,
    StateErrorForPath,
    sha256_bytes,
)
from .safe_files import read_regular_file_no_follow
from .state import OverrideRecord, StateError
from .sync_status import Runner, build_sync_status
from .telegram_health import unavailable_telegram_resources

# Kept for callers that imported the helper from here before it moved.
_body_without_icon = launcher_body_without_icon


def stale_shadow_issues(
    manager: OverrideManager,
    records: Mapping[str, OverrideRecord],
    *,
    include_untouched: bool = False,
) -> list[dict[str, Any]]:
    """Report overrides whose shadowed system launcher changed underneath them.

    An override icon-manager created is a frozen copy of a system launcher, so
    a package update to that launcher never reaches the user: the copy shadows
    it.  A launcher rewritten *after* the copy was taken, whose content now
    differs beyond owned edits, is stale and needs a look. Maintenance also
    compares untouched copies regardless of mtime: package archives commonly
    preserve timestamps older than the user's installed override.
    """

    issues: list[dict[str, Any]] = []
    for desktop_id, record in sorted(records.items()):
        if not record.created_override_file:
            continue
        try:
            # State-derived launcher paths get the same validation the mutation
            # side uses; reconcile already reports an unsafe one as drifted.
            target = manager._safe_target_path(
                Path(record.target_path)
                if record.target_path
                else manager.user_applications / f"{desktop_id}.desktop"
            )
        except StateErrorForPath:
            continue
        original = find_system_original(
            desktop_id, directories=manager.application_dirs
        )
        if original is None:
            continue
        try:
            target_bytes, _mode = read_regular_file_no_follow(target, label="launcher")
            untouched = bool(
                record.applied_desktop_sha256
                and sha256_bytes(target_bytes) == record.applied_desktop_sha256
            )
            if (
                original.path.stat().st_mtime <= target.stat().st_mtime
                and not (include_untouched and untouched)
            ):
                continue
            # The policy's owned tokens are expected differences, just like
            # Icon=. Counting them as upstream drift would rewrite every pass.
            if record.launcher_policy:
                target_bytes = remove_policy(target_bytes, record.launcher_policy_edits)
            if _body_without_icon(original.path, source=True) == launcher_body_without_icon_bytes(
                target_bytes
            ):
                continue
        except (OSError, LauncherPolicyError):
            continue
        issues.append(
            {
                "code": "launcher_upstream_changed",
                "desktop_id": desktop_id,
                "message": (
                    f"{original.path} differs from this override; "
                    f"the copy at {target} shadows it. Maintenance updates "
                    "untouched copies automatically. Review the differences "
                    "before changing an edited copy; touching the copy does "
                    "not prevent automatic updates."
                ),
            }
        )
    return issues


MIGRATION_COMMAND = "/usr/lib/icon-manager/migrate-user-install"


def legacy_user_installation(data_dir: Path) -> list[str]:
    """Files of a 1.x per-user installation that would shadow the package.

    User units and the user D-Bus activation file take precedence over the
    packaged ones, so while any remain the old code keeps serving Settings.
    """

    data_home = data_dir.parent
    config_home = Path(
        os.environ.get("XDG_CONFIG_HOME") or Path.home() / ".config"
    )
    units = config_home / "systemd" / "user"
    candidates = [
        data_dir / "app",
        data_home / "applications" / "local.spencer.IconManager.desktop",
        data_home / "dbus-1" / "services" / "tech.norvi.IconManager1.service",
        *(
            units / name
            for name in (
                "icon-manager-maintain.path",
                "icon-manager-maintain.service",
                "icon-manager-maintain.timer",
                "icon-manager-settings.service",
                "icon-manager-update.service",
                "icon-manager-update.timer",
            )
        ),
    ]
    return [str(path) for path in candidates if os.path.lexists(path)]


def build_report(
    *,
    manager: OverrideManager | None = None,
    entries: Sequence[Entry] | None = None,
    sync_runner: Runner | None = None,
) -> tuple[dict[str, Any], bool]:
    manager = manager or OverrideManager()
    try:
        inotify_watches = int(
            Path("/proc/sys/fs/inotify/max_user_watches")
            .read_text(encoding="ascii")
            .strip()
        )
    except (OSError, ValueError):
        inotify_watches = None
    report: dict[str, Any] = {
        "application": "icon-manager",
        "version": __version__,
        "state_schema": STATE_SCHEMA_VERSION,
        "checked_at": datetime.now(UTC).isoformat(timespec="seconds"),
        "paths": {
            "data_dir": str(manager.store.data_dir),
            "state_file": str(manager.store.state_file),
            "icon_store": str(manager.store.icon_store),
            "user_applications": str(manager.user_applications),
        },
        "dependencies": {
            "update_desktop_database": shutil.which("update-desktop-database"),
            "busctl": shutil.which("busctl"),
            "inotify_max_user_watches": inotify_watches,
            "inotify_refresh_risk": bool(
                inotify_watches is not None and inotify_watches < 262_144
            ),
        },
        "application_directories": [
            {
                "path": str(item.path),
                "source": item.source,
                "exists": item.path.is_dir(),
                "writable_user_dir": item.writable_user_dir,
            }
            for item in (
                manager.application_dirs
                if manager.application_dirs is not None
                else application_directories()
            )
        ],
        "issues": [],
    }
    legacy = legacy_user_installation(manager.store.data_dir)
    report["legacy_user_installation"] = legacy
    if legacy:
        # Advisory: it changes which code runs, not the health of any override.
        report["issues"].append(
            {
                "code": "legacy_user_installation",
                "message": (
                    "An Icon Manager 1.x user installation still shadows the "
                    f"package ({len(legacy)} file(s)). Run {MIGRATION_COMMAND} "
                    "to hand it over; icons and state are kept."
                ),
            }
        )
    healthy = True
    try:
        loaded = manager.store.load()
        report["state_migration_required"] = loaded.migrated
        discovered = list(
            scan_all(directories=manager.application_dirs)
            if entries is None
            else entries
        )
        reconciled = manager.reconcile(discovered)
        telegram_health = manager.inspect_telegram_resources(loaded)
        report["telegram_resources"] = telegram_health.to_mapping()
        counts = Counter(item.status.value for item in reconciled)
        report["summary"] = {
            "applications": len(discovered),
            "managed": len(reconciled),
            "active": counts[ReconciliationStatus.ACTIVE.value],
            "drifted": counts[ReconciliationStatus.DRIFTED.value],
            "missing": counts[ReconciliationStatus.MISSING.value],
            "orphaned": counts[ReconciliationStatus.ORPHANED.value],
        }
        desktops = current_desktops()
        hidden_launchers = []
        for entry in discovered:
            assessment = assess_entry(entry, desktops=desktops)
            if not assessment.visible:
                hidden_launchers.append(
                    {
                        "desktop_id": entry.desktop_id,
                        "reasons": list(assessment.reasons),
                    }
                )
        report["visibility"] = {
            "current_desktops": list(desktops),
            "desktop_known": bool(desktops),
            "all_launchers": len(discovered),
            "current_desktop": len(discovered) - len(hidden_launchers),
            "hidden_from_current_desktop": hidden_launchers,
        }
        # Packaging-kind counts are informational identity diagnostics;
        # they never affect the healthy verdict. Use the same system-ID
        # set as the identity command so custom launchers agree.
        report["identity"] = {
            "counts": identity_counts(
                discovered, system_ids=system_launcher_ids(manager)
            )
        }
        report["records"] = [
            {
                "desktop_id": item.desktop_id,
                "status": item.status.value,
                "reason": item.reason,
                "externally_edited": item.externally_edited,
                "launcher_path_safe": item.launcher_path_safe,
                "launcher_policy": item.record.launcher_policy or None,
            }
            for item in reconciled
        ]
        attention = [
            item
            for item in reconciled
            if item.status is not ReconciliationStatus.ACTIVE
        ]
        for item in attention:
            report["issues"].append(
                {
                    "code": f"override_{item.status.value}",
                    "desktop_id": item.desktop_id,
                    "message": item.reason,
                }
            )
        stale_shadows = stale_shadow_issues(manager, loaded.records)
        report["issues"].extend(stale_shadows)
        if telegram_health.blocks_managed_health:
            report["issues"].append(
                {
                    "code": f"telegram_resources_{telegram_health.status.value}",
                    "message": (
                        "Telegram shared-resource health is "
                        f"{telegram_health.status.value}; inspect telegram_resources."
                    ),
                }
            )
        healthy = (
            not attention
            and not stale_shadows
            and not telegram_health.blocks_managed_health
        )
    except StateError as exc:
        healthy = False
        report["state_migration_required"] = False
        report["summary"] = {
            "applications": 0,
            "managed": 0,
            "active": 0,
            "drifted": 0,
            "missing": 0,
            "orphaned": 0,
        }
        report["records"] = []
        report["visibility"] = {
            "current_desktops": list(current_desktops()),
            "desktop_known": bool(current_desktops()),
            "all_launchers": 0,
            "current_desktop": 0,
            "hidden_from_current_desktop": [],
        }
        report["identity"] = {"counts": identity_counts([])}
        report["telegram_resources"] = unavailable_telegram_resources(
            f"Persistent state is unreadable: {exc}"
        ).to_mapping()
        report["issues"].append(
            {"code": "state_unreadable", "message": str(exc)}
        )
    # Synchronization history is informational: it must never change the
    # healthy verdict that monitoring and support bundles depend on.
    report["sync"] = build_sync_status(manager, runner=sync_runner)
    report["healthy"] = healthy
    return report, healthy


def render_text(report: dict[str, Any]) -> str:
    summary = report["summary"]
    lines = [
        f"Icon Manager {report['version']}",
        (
            f"{summary['applications']} applications · {summary['managed']} managed · "
            f"{summary['active']} active · "
            f"{summary['drifted'] + summary['missing'] + summary['orphaned']} need attention"
        ),
    ]
    if report["state_migration_required"]:
        lines.append("State: valid v0.1 data; the next maintenance pass migrates it")
    if report["issues"]:
        lines.append("Issues:")
        for issue in report["issues"]:
            identifier = issue.get("desktop_id")
            prefix = f"  - {identifier}: " if identifier else "  - "
            lines.append(prefix + issue["message"])
    else:
        lines.append("No problems found.")
    if report.get("dependencies", {}).get("inotify_refresh_risk"):
        lines.append(
            "Advisory: the inotify watch budget is low; GNOME Shell may not "
            "notice icon changes until the next login."
        )
    return "\n".join(lines) + "\n"


def run_doctor(
    *,
    json_output: bool = False,
    output: TextIO,
    manager: OverrideManager | None = None,
) -> int:
    report, healthy = build_report(manager=manager)
    if json_output:
        json.dump(report, output, indent=2, sort_keys=True)
        output.write("\n")
    else:
        output.write(render_text(report))
    return 0 if healthy else 1
