"""Command-line entry point.

Icon Manager has no window of its own: its interface is the Icons panel in
GNOME Settings, served by ``icon-manager serve``. Every other subcommand is
headless and never imports GTK.
"""
from __future__ import annotations

import argparse
import os
import shutil
import sys
from collections.abc import Sequence
from pathlib import Path

from . import __version__


def _parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(prog="icon-manager")
    parser.add_argument("--version", action="version", version=__version__)
    subcommands = parser.add_subparsers(dest="command")
    open_settings = subcommands.add_parser(
        "open", help="open the Icons panel in Settings (the default command)"
    )
    open_settings.add_argument(
        "desktop_id", nargs="?", default=None, help="preselect this application"
    )
    subcommands.add_parser("serve", help="run the native Settings session service")
    doctor = subcommands.add_parser("doctor", help="inspect state and launcher health")
    doctor.add_argument("--json", action="store_true", help="emit machine-readable JSON")
    maintain = subcommands.add_parser(
        "maintain", help="repair drifted overrides headlessly (safe subset)"
    )
    maintain.add_argument(
        "--json", action="store_true", help="emit machine-readable JSON"
    )
    maintain.add_argument(
        "--dry-run", action="store_true", help="classify only; change nothing"
    )
    maintain.add_argument(
        "--notify-review",
        action="store_true",
        help="desktop-notify when a pass newly needs review",
    )
    status = subcommands.add_parser(
        "status", help="show synchronization and automation health"
    )
    status.add_argument(
        "--json", action="store_true", help="emit machine-readable JSON"
    )
    backup = subcommands.add_parser(
        "backup", help="export, preview, or import a portable icon bundle"
    )
    backup.add_argument("action", choices=("export", "preview", "import"))
    backup.add_argument("path", help="bundle file path")
    backup.add_argument(
        "--json", action="store_true", help="emit machine-readable JSON"
    )
    history = subcommands.add_parser(
        "history", help="list or restore previous custom icons"
    )
    history.add_argument("action", choices=("list", "restore"))
    history.add_argument("desktop_id", nargs="?", default=None)
    history.add_argument("sha256", nargs="?", default=None)
    history.add_argument(
        "--json", action="store_true", help="emit machine-readable JSON"
    )
    artwork = subcommands.add_parser(
        "artwork", help="browse theme icons and reuse favorite artwork"
    )
    artwork.add_argument(
        "action", choices=("search", "library", "favorite", "unfavorite", "apply")
    )
    artwork.add_argument("value", nargs="?", default=None)
    artwork.add_argument("sha256", nargs="?", default=None)
    artwork.add_argument(
        "--json", action="store_true", help="emit machine-readable JSON"
    )
    sets = subcommands.add_parser(
        "sets", help="saved icon sets and safe bulk restore"
    )
    sets.add_argument(
        "action",
        choices=(
            "list",
            "save",
            "preview",
            "apply",
            "delete",
            "preview-restore",
            "restore",
        ),
    )
    sets.add_argument("name", nargs="?", default=None)
    sets.add_argument("desktop_ids", nargs="*", default=[])
    sets.add_argument(
        "--json", action="store_true", help="emit machine-readable JSON"
    )
    identity = subcommands.add_parser(
        "identity", help="show packaging identity diagnostics"
    )
    identity.add_argument("desktop_id", nargs="?", default=None)
    identity.add_argument(
        "--json", action="store_true", help="emit machine-readable JSON"
    )
    return parser


def open_icons_panel(desktop_id: str | None = None) -> int:
    """Replace this process with Settings showing the Icons panel."""

    if desktop_id is not None and (
        desktop_id.startswith("-")
        or "/" in desktop_id
        or not desktop_id.endswith(".desktop")
    ):
        print(
            f"icon-manager: {desktop_id!r} is not a desktop ID "
            "(for example org.gnome.Calculator.desktop)",
            file=sys.stderr,
        )
        return 2
    executable = shutil.which("gnome-control-center")
    if executable is None:
        print(
            "icon-manager: GNOME Settings is not installed. Icons are managed in "
            "Settings; see icon-manager --help for the command-line tools.",
            file=sys.stderr,
        )
        return 1
    arguments = [executable, "icons"]
    if desktop_id is not None:
        arguments.append(desktop_id)
    os.execv(executable, arguments)
    return 1  # pragma: no cover - execv does not return


def main(argv: Sequence[str] | None = None) -> int:
    arguments = list(sys.argv[1:] if argv is None else argv)
    parsed = _parser().parse_args(arguments)
    if parsed.command in (None, "open"):
        return open_icons_panel(getattr(parsed, "desktop_id", None))
    if parsed.command == "serve":
        from .service import main as service_main

        return service_main()
    if parsed.command == "doctor":
        from .doctor import run_doctor

        return run_doctor(json_output=parsed.json, output=sys.stdout)
    if parsed.command == "maintain":
        from .maintain import run_maintain

        return run_maintain(
            json_output=parsed.json,
            dry_run=parsed.dry_run,
            notify_review=parsed.notify_review,
            output=sys.stdout,
        )
    if parsed.command == "status":
        from .sync_status import run_status

        return run_status(json_output=parsed.json, output=sys.stdout)
    if parsed.command == "backup":
        from .bundles import run_backup_command

        return run_backup_command(
            parsed.action,
            Path(parsed.path),
            json_output=parsed.json,
            output=sys.stdout,
        )
    if parsed.command == "history":
        from .history import run_history_command

        return run_history_command(
            parsed.action,
            parsed.desktop_id,
            parsed.sha256,
            json_output=parsed.json,
            output=sys.stdout,
        )
    if parsed.command == "artwork":
        from .artwork import run_artwork_command

        return run_artwork_command(
            parsed.action,
            parsed.value,
            parsed.sha256,
            json_output=parsed.json,
            output=sys.stdout,
        )
    if parsed.command == "sets":
        from .sets import run_sets_command

        name = parsed.name
        desktop_ids = list(parsed.desktop_ids)
        if parsed.action in {"preview-restore", "restore"}:
            # Bulk restore takes desktop IDs where the set commands take a
            # set name; fold the name slot back into the ID list.
            desktop_ids = ([name] if name else []) + desktop_ids
            name = None
        return run_sets_command(
            parsed.action,
            name,
            desktop_ids,
            json_output=parsed.json,
            output=sys.stdout,
        )
    if parsed.command == "identity":
        from .identity import run_identity_command

        return run_identity_command(
            parsed.desktop_id,
            json_output=parsed.json,
            output=sys.stdout,
        )
    _parser().error(f"unknown command: {parsed.command}")
    return 2  # pragma: no cover - argparse exits


if __name__ == "__main__":
    raise SystemExit(main())
