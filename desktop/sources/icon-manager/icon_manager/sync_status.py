"""Global synchronization health: last pass, automation, next checks.

This is a read-only presentation layer over data the application already
produces — ``maintain-last.json`` from the maintenance driver and the
systemd user units installed beside the app. It deliberately introduces
no second state engine: when a source is missing, stale, or unreadable
the report says so instead of guessing. Nothing here imports GTK, so
``doctor``, ``status``, and the Settings service share one implementation.
"""
from __future__ import annotations

import json
import re
import shutil
import subprocess
from collections.abc import Callable, Mapping, Sequence
from datetime import UTC, datetime
from pathlib import Path
from typing import Any, TextIO

from . import __version__
from .overrides import OverrideManager
from .safe_files import read_regular_file_no_follow

STALE_AFTER_SECONDS = 15 * 60
AUTOMATION_UNITS = (
    "icon-manager-maintain.path",
    "icon-manager-maintain.timer",
    "icon-manager-maintain.service",
)
# Only trigger units gate the automation verdict: an on-demand .service is
# expected to sit inactive between runs.
TRIGGER_UNITS = (
    "icon-manager-maintain.path",
    "icon-manager-maintain.timer",
)

Runner = Callable[[Sequence[str]], tuple[int, str]]

_VERSION_RE = re.compile(r'^__version__\s*=\s*"([^"]+)"', re.MULTILINE)


def _systemctl_runner(argv: Sequence[str]) -> tuple[int, str]:
    executable = shutil.which("systemctl")
    if executable is None:
        return 127, ""
    try:
        result = subprocess.run(
            [executable, *argv],
            capture_output=True,
            text=True,
            timeout=10,
            check=False,
        )
    except (OSError, subprocess.TimeoutExpired):
        return 1, ""
    return result.returncode, result.stdout


def parse_systemctl_show(text: str) -> dict[str, dict[str, str]]:
    """Parse ``systemctl show`` output for several units into a mapping."""

    units: dict[str, dict[str, str]] = {}
    current: dict[str, str] = {}

    def flush() -> None:
        unit_id = current.get("Id")
        if unit_id:
            units[unit_id] = {
                "active_state": current.get("ActiveState", ""),
                "sub_state": current.get("SubState", ""),
                "unit_file_state": current.get("UnitFileState", ""),
                "result": current.get("Result", ""),
                "exec_main_status": current.get("ExecMainStatus", ""),
                "exec_main_exit": current.get("ExecMainExitTimestamp", ""),
                "next_elapse": current.get("NextElapseUSecRealtime", ""),
                "last_trigger": current.get("LastTriggerUSec", ""),
            }

    for line in text.splitlines():
        if not line.strip():
            flush()
            current = {}
            continue
        if "=" in line:
            key, value = line.split("=", 1)
            current[key] = value
    flush()
    return units


_WALL_TIME_RE = re.compile(r"(\d{4}-\d{2}-\d{2}) (\d{2}:\d{2}:\d{2})")


def _parse_wall_time(text: str) -> datetime | None:
    """Parse systemd's local wall-time text, ignoring weekday/zone names."""

    match = _WALL_TIME_RE.search(text or "")
    if match is None:
        return None
    try:
        return datetime.strptime(
            f"{match.group(1)} {match.group(2)}", "%Y-%m-%d %H:%M:%S"
        )
    except ValueError:
        return None


def _maintenance_exit_explained(
    info: Mapping[str, str], maintenance: Mapping[str, Any] | None
) -> bool:
    """True only when a failed unit is provably the review-needed exit.

    Maintenance exits 1 by design when records need review. That
    documented case is excused only when the service really exited 1
    (never a signal/timeout/other code) and its exit time corresponds
    to the recent report that demands attention — an older report must
    not conceal a later crash that wrote no report.
    """

    if maintenance is None:
        return False
    if maintenance.get("state") != "recent":
        return False
    if not maintenance.get("attention_needed"):
        return False
    if maintenance.get("execution_failures", 0) != 0:
        return False
    if info.get("result") != "exit-code" or info.get("exec_main_status") != "1":
        return False
    checked_at = maintenance.get("checked_at")
    exit_moment = _parse_wall_time(info.get("exec_main_exit", ""))
    if not isinstance(checked_at, str) or exit_moment is None:
        return False
    try:
        report_moment = datetime.fromisoformat(checked_at)
    except ValueError:
        return False
    if report_moment.tzinfo is None:
        report_moment = report_moment.replace(tzinfo=UTC)
    report_local = report_moment.astimezone().replace(tzinfo=None)
    return abs((exit_moment - report_local).total_seconds()) <= 180


def _automation_status(
    runner: Runner | None,
    *,
    maintenance: Mapping[str, Any] | None = None,
) -> dict[str, Any]:
    run = runner or _systemctl_runner
    code, output = run(
        [
            "--user",
            "show",
            *AUTOMATION_UNITS,
            "--property=Id,ActiveState,SubState,UnitFileState,Result,"
            "ExecMainStatus,ExecMainExitTimestamp,"
            "NextElapseUSecRealtime,LastTriggerUSec",
        ]
    )
    if code != 0 or not output.strip():
        return {
            "state": "unknown",
            "reason": "systemd user manager did not answer",
            "units": {},
            "problems": [],
            "next_maintenance": None,
        }
    units = parse_systemctl_show(output)
    problems: list[str] = []
    for unit in TRIGGER_UNITS:
        info = units.get(unit)
        if info is None:
            continue
        if info["unit_file_state"] in {"disabled", "masked"}:
            problems.append(f"{unit} is {info['unit_file_state']}")
        elif info["active_state"] == "failed":
            problems.append(f"{unit} has failed")
        elif info["active_state"] not in {"active", "activating"}:
            problems.append(f"{unit} is not active")
    info = units.get("icon-manager-maintain.service")
    # Maintenance exits 1 by design when records need review. Only a failed
    # unit provably corresponding to that exit is the review signal itself;
    # anything else is broken automation.
    if (
        info is not None
        and info["active_state"] == "failed"
        and not _maintenance_exit_explained(info, maintenance)
    ):
        problems.append("icon-manager-maintain.service last run failed")
    maintain_timer = units.get("icon-manager-maintain.timer", {})
    return {
        "state": "degraded" if problems else "ok",
        "units": units,
        "problems": problems,
        "next_maintenance": maintain_timer.get("next_elapse") or None,
    }


def _maintenance_status(
    manager: OverrideManager, now: datetime
) -> dict[str, Any]:
    path = manager.store.data_dir / "maintain-last.json"
    base: dict[str, Any] = {
        "state": "never",
        "checked_at": None,
        "age_seconds": None,
        "repairs_recent": [],
        "upstream_updates_recent": [],
        "review_needed": 0,
        "execution_failures": 0,
        "attention_needed": False,
        "version": None,
    }
    if not path.exists():
        return base
    try:
        data, _mode = read_regular_file_no_follow(
            path, max_bytes=16 * 1024 * 1024, label="maintenance report"
        )
        raw = json.loads(data.decode("utf-8"))
    except (OSError, UnicodeError, ValueError):
        base["state"] = "unreadable"
        return base
    if not isinstance(raw, Mapping):
        base["state"] = "unreadable"
        return base
    # A timestamp alone is not health evidence: the fields this status
    # consumes must be present with their written types, or the report
    # is structurally invalid and must not read as a clean pass.
    if not isinstance(raw.get("attention_needed"), bool) or any(
        not isinstance(raw.get(key), list)
        for key in ("repaired", "upstream_updated", "needs_review", "failed")
    ):
        base["state"] = "unreadable"
        return base
    checked_at = raw.get("checked_at")
    age: int | None = None
    state = "unknown"
    if isinstance(checked_at, str):
        try:
            moment = datetime.fromisoformat(checked_at)
            if moment.tzinfo is None:
                moment = moment.replace(tzinfo=UTC)
            age = max(0, int((now - moment).total_seconds()))
            state = "recent" if age <= STALE_AFTER_SECONDS else "stale"
        except ValueError:
            checked_at = None

    def ids(key: str) -> list[str]:
        values = raw.get(key)
        if not isinstance(values, list):
            return []
        return [
            str(item["desktop_id"])
            for item in values
            if isinstance(item, Mapping) and item.get("desktop_id")
        ]

    def count(key: str) -> int:
        values = raw.get(key)
        return len(values) if isinstance(values, list) else 0

    review = count("needs_review") + count("failed")
    base.update(
        {
            "state": state,
            "checked_at": checked_at,
            "age_seconds": age,
            "repairs_recent": ids("repaired"),
            "upstream_updates_recent": ids("upstream_updated"),
            "review_needed": review,
            "execution_failures": count("failed"),
            "attention_needed": bool(raw.get("attention_needed")),
            "version": raw.get("version"),
        }
    )
    return base


def installed_version(app_dir: Path | None = None) -> str | None:
    """Read the installed tree's version without importing its code."""

    root = app_dir or Path(__file__).resolve().parent.parent
    candidate = root / "icon_manager" / "__init__.py"
    try:
        text = candidate.read_text(encoding="utf-8")[:4096]
    except OSError:
        return None
    match = _VERSION_RE.search(text)
    return match.group(1) if match else None


def restart_assessment(
    *,
    running_version: str,
    installed_version: str | None,
) -> dict[str, Any]:
    """True when the running process predates the installed code."""

    needed = bool(
        installed_version is not None and installed_version != running_version
    )
    return {
        "restart_needed": needed,
        "running_version": running_version,
        "installed_version": installed_version,
    }


def build_sync_status(
    manager: OverrideManager | None = None,
    *,
    now: datetime | None = None,
    runner: Runner | None = None,
    app_dir: Path | None = None,
    last_discovery_at: str | None = None,
) -> dict[str, Any]:
    """Assemble the global sync report from existing records only."""

    manager = manager or OverrideManager()
    moment = now or datetime.now(UTC)
    maintenance = _maintenance_status(manager, moment)
    automation = _automation_status(runner, maintenance=maintenance)
    restart = restart_assessment(
        running_version=__version__,
        installed_version=installed_version(app_dir),
    )
    # Incomplete evidence can never support a success verdict: an
    # unreadable or never-recorded maintenance history, or a silent
    # service manager, means synchronization is unknown, not healthy.
    # Only a recent report establishes that maintenance has lately
    # completed; an arbitrarily old clean report beside active-looking
    # triggers is expired evidence, not synchronization.
    health_complete = bool(
        maintenance["state"] == "recent"
        and automation["state"] != "unknown"
    )
    attention = bool(
        maintenance["attention_needed"]
        or automation["state"] == "degraded"
        or restart["restart_needed"]
        or not health_complete
    )
    return {
        "application": "icon-manager",
        "version": __version__,
        "checked_at": moment.isoformat(timespec="seconds"),
        "attention_needed": attention,
        "health_complete": health_complete,
        "last_discovery_at": last_discovery_at,
        "maintenance": maintenance,
        "automation": automation,
        "restart": restart,
    }


def render_text(status: Mapping[str, Any]) -> str:
    maintenance = status["maintenance"]
    automation = status["automation"]
    lines = [f"Icon Manager {status['version']} synchronization"]
    if status.get("last_discovery_at"):
        lines.append(f"Last discovery: {status['last_discovery_at']}")
    if maintenance["state"] == "never":
        lines.append("Last maintenance: never recorded")
    elif maintenance["state"] == "unreadable":
        lines.append("Last maintenance: record unreadable")
    else:
        lines.append(
            f"Last maintenance: {maintenance['checked_at']} "
            f"({maintenance['state']})"
        )
    if maintenance["repairs_recent"]:
        lines.append(
            "Recent repairs: " + ", ".join(maintenance["repairs_recent"])
        )
    lines.append(f"Review needed: {maintenance['review_needed']}")
    lines.append(f"Automation: {automation['state']}")
    for problem in automation["problems"]:
        lines.append(f"  - {problem}")
    if automation.get("next_maintenance"):
        lines.append(f"Next maintenance: {automation['next_maintenance']}")
    if status["restart"]["restart_needed"]:
        lines.append(
            "Restart the Icon Manager service: running "
            f"{status['restart']['running_version']}, installed "
            f"{status['restart']['installed_version']}."
        )
    if status["attention_needed"]:
        verdict = "Attention needed."
    elif not status.get("health_complete", True):
        verdict = "Synchronization state unknown."
    else:
        verdict = "Synchronized."
    lines.append(verdict)
    return "\n".join(lines) + "\n"


def run_status(
    *,
    json_output: bool = False,
    output: TextIO,
    manager: OverrideManager | None = None,
    now: datetime | None = None,
    runner: Runner | None = None,
) -> int:
    status = build_sync_status(manager, now=now, runner=runner)
    if json_output:
        json.dump(status, output, indent=2, sort_keys=True)
        output.write("\n")
    else:
        output.write(render_text(status))
    return 1 if status["attention_needed"] else 0
