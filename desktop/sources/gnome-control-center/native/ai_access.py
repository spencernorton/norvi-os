# SPDX-License-Identifier: GPL-2.0-or-later
"""Local, read-only AI Access snapshots for Settings. Run with isolated Python."""

import hashlib
import os
import re
import sqlite3
import stat
import subprocess
import sys
import time
from contextlib import closing
from pathlib import Path
from typing import NamedTuple

UNAVAILABLE, READY, PARTIAL = range(3)
WORKING, TOOL, QUESTION, WAITING = range(4)
PROVIDERS = ("openai", "anthropic", "google", "kimi", "muse", "openrouter")
LIMIT = 256
MAX_PROCESSES = 32768


def private(path, directory=False):
    s = path.lstat()
    kind = stat.S_ISDIR if directory else stat.S_ISREG
    mask = 0o077 if directory else 0o022
    if not kind(s.st_mode) or s.st_uid != os.getuid() or s.st_mode & mask:
        raise ValueError("unavailable activity store")


def store_revision(path):
    # A checkpointed profile can have neither WAL file. Avoid asking SQLite to
    # create shared state just to report that no active session was found.
    private(path)
    sidecars = [path.with_name(path.name + suffix) for suffix in ("-wal", "-shm")]
    if any(os.path.lexists(x) for x in sidecars):
        for x in sidecars:
            private(x)
        return None
    if os.path.lexists(path.with_name(path.name + "-journal")):
        raise ValueError("store in transition")
    info = path.stat()
    return info.st_dev, info.st_ino, info.st_mtime_ns, info.st_size


def report_stamp(folder, pid):
    # Use only the monotonic timestamp at the start of the status envelope.
    # Capture it before Helios reads the sample so replacement cannot extend
    # the lifetime of older data in the panel.
    if type(pid) is not int or pid <= 0:
        return None
    try:
        path = folder / f"activity-{pid}.json"
        private(path)
        fd = os.open(path, os.O_RDONLY | os.O_NOFOLLOW | os.O_NONBLOCK)
        with os.fdopen(fd, "rb", buffering=0) as f:
            head, sep, _ = f.read(64).partition(b",")
        if head.startswith(b"[") and sep:
            stamp = float(head[1:])
            if 0 <= time.monotonic() - stamp < 6:
                return int(stamp * 1_000_000)
    except (OSError, ValueError):
        pass
    return None


class ActivityReader:
    """Preserve the difference between an unavailable store and zero results.

    Helios's default sidebar reader intentionally treats both as an empty list.
    Keep the same bounded, current-attempt projection, without its error fallback.
    """

    def __init__(self, activity):
        self.activity = activity
        self.count = None
        self.stamps = {}

    def read_rows(self, path, session_ids):
        revision = store_revision(path)
        uri = path.as_uri() + "?mode=ro" + ("&immutable=1" if revision else "")
        with closing(sqlite3.connect(uri, uri=True, timeout=0.05)) as db:
            db.row_factory = sqlite3.Row
            db.execute("PRAGMA query_only = ON")
            db.execute("PRAGMA trusted_schema = OFF")
            rows = db.execute(
                self.activity._SELECT
                + """
                WHERE a.status = 'running' AND a.attempt_id = (
                    SELECT attempt_id FROM execution_attempts WHERE work_id = a.work_id
                    ORDER BY started_at DESC, attempt_id DESC LIMIT 1
                ) ORDER BY a.started_at DESC LIMIT ?""",
                (LIMIT,),
            ).fetchall()
        self.count = len(rows)
        if revision and revision != store_revision(path):
            raise ValueError("profile changed")
        for pid in {row["pid"] for row in rows}:
            self.stamps[pid] = report_stamp(path.parent, pid)
        return [r for r in rows if self.stamps[r["pid"]] is not None]


def summaries(views, count, stamps):
    if count is None or not 0 <= len(views) <= count <= LIMIT:
        raise ValueError("unsupported activity response")
    rows = []
    for v in views.values():
        if v.state != "working":
            continue
        provider = (
            PROVIDERS.index(v.provider) if v.provider in PROVIDERS else len(PROVIDERS)
        )
        state = (
            QUESTION
            if v.question
            else TOOL
            if v.tool
            else WAITING
            if v.waiting
            else WORKING
        )
        rows.append((provider, state, int(v.started), stamps[v.pid]))
    # Missing, unconfirmed and reserved turns never contribute to the active count.
    coverage = PARTIAL if len(rows) != count or count == LIMIT else READY
    return coverage, sorted(rows, key=lambda r: (-r[2], r[0]))


def helios(home):
    # Helios has no versioned observer interface yet. Only use the compatible
    # implementation, and treat older or changed formats as unavailable.
    if not supported_observer():
        raise ValueError("unsupported activity reader")
    # Settings starts Python with -ISB. Add only the distribution package
    # directory after the standard library. Do not process site customizations.
    package_dir = str(BACKEND.parents[1])
    if not sys.flags.isolated or not sys.flags.no_site:
        raise ValueError("activity reader needs isolated Python")
    if package_dir not in sys.path:
        sys.path.append(package_dir)
    from helios.backend import execution_activity as activity

    if (
        Path(activity.__file__) != ACTIVITY.path
        or Path(activity.child_registry.__file__) != CHILDREN.path
    ):
        raise ValueError("unexpected activity provider")

    state = home / ".helios"
    if activity.state_dir() != state:
        raise ValueError("unsupported profile")
    private(state, True)
    private(state / "work", True)
    db = state / "work" / "work.db"
    registry = state / "live-children.json"
    if os.path.lexists(registry):
        private(registry)
    reader = ActivityReader(activity)
    # The provider validates the boot, process birth, participant generation,
    # live transport and fresh (<= 6 s) report. No transcript fallback.
    views = activity.read_views(db, reader=reader)
    return summaries(views, reader.count, reader.stamps)


def family(exe, home):
    """Only known native executable layouts. A program name alone is insufficient."""
    for i, name in enumerate(("codex", "claude")):
        if exe.name == name and exe.parent in (
            home / ".local/bin",
            Path("/usr/bin"),
            Path("/usr/local/bin"),
        ):
            return i
    if exe.parent == home / ".local/share/claude/versions":
        return 1
    for root in (home / ".local/lib", Path("/usr/local/lib"), Path("/usr/lib")):
        base = root / "node_modules/@openai/codex/node_modules/@openai"
        if exe.is_relative_to(base):
            parts = exe.relative_to(base).parts
            if (
                len(parts) == 5
                and parts[0] in ("codex-linux-x64", "codex-linux-arm64")
                and parts[1] == "vendor"
                and parts[-2:] == ("bin", "codex")
            ):
                return 0
    return None


def terminal_identity(entry):
    if entry.stat().st_uid != os.getuid():
        return None
    with (entry / "stat").open("rb") as f:
        fields = f.read(4096).rsplit(b")", 1)[1].split()
    # A controlling terminal distinguishes an open client from the background
    # transports used by Helios. It says nothing about an active request.
    if fields[0] in (b"Z", b"X", b"x") or int(fields[4]) == 0:
        return None
    return int(fields[19]), int(fields[4])


def terminals(home, proc=Path("/proc")):
    counts = [0, 0]
    examined = 0
    with os.scandir(proc) as entries:
        for item in entries:
            if not item.name.isdecimal():
                continue
            examined += 1
            if examined > MAX_PROCESSES:
                raise ValueError("incomplete process list")
            entry = Path(item.path)
            try:
                identity = terminal_identity(entry)
                if identity is None:
                    continue
                index = family((entry / "exe").readlink(), home)
                if index is not None and identity == terminal_identity(entry):
                    counts[index] += 1
            except (FileNotFoundError, ProcessLookupError):
                continue  # Normal process exit during enumeration.
    if not examined:
        raise ValueError("unavailable process list")
    return counts


def snapshot(home):
    stamp = time.monotonic_ns() // 1000
    try:
        coverage, rows = helios(home)
    except (
        ImportError,
        AttributeError,
        ValueError,
        TypeError,
        OSError,
        sqlite3.Error,
        subprocess.SubprocessError,
        KeyError,
        IndexError,
        OverflowError,
        RuntimeError,
    ):
        coverage, rows = UNAVAILABLE, []
    try:
        codex, claude = terminals(home)
        visible = "true"
    except (OSError, ValueError, IndexError):
        visible, codex, claude = "false", 0, 0
    # GVariant (utubuua(uutt)). Only fixed numeric enums, counts and times cross
    # into Settings. Never serialize session IDs, paths, titles or tool names.
    return f"(1, {stamp}, {coverage}, {visible}, {codex}, {claude}, {rows})"


class Source(NamedTuple):
    path: Path
    digest: str


# Compatibility with the read-only observer in Helios 87e154d.
BACKEND = Path("/usr/lib/python3/dist-packages/helios/backend")
ACTIVITY = Source(
    BACKEND / "execution_activity.py",
    "89b79c58e78f7f2693f006fcbd8c5c534c25082304877e1afdc139692d33536a",
)
CHILDREN = Source(
    BACKEND / "process/child_registry.py",
    "b995ed54d124546f7e09404a5f88e008554d884e30b077154491d376a2b113bb",
)

# Importing the observer also initializes three packages and loads paths.py.
# Check the whole Helios import set, even when the report format is unchanged.
PACKAGE = Source(
    BACKEND.parent / "__init__.py",
    "7df86aca78af279508b6116923046d2e7bffc5af4f73d9a95ffc2a27224ab4b6",
)
OBSERVER = (
    ACTIVITY,
    CHILDREN,
    PACKAGE,
    Source(
        BACKEND / "__init__.py",
        "b7b89e07deb8615d7e99c419532b332bc0349b25bb1de7c63ace305bffc2285e",
    ),
    Source(
        BACKEND / "process/__init__.py",
        "28f7df5bd4cc06be1e31ffa5e47a63fa164012c9181e8149f9b2e754aaf3789b",
    ),
    Source(
        BACKEND.parent / "paths.py",
        "e02089f41e908c9d1f4b85499d093f0d1a464cb555953870386d100d97eb33a3",
    ),
)


def supported_observer():
    if not all(matches(source) for source in OBSERVER):
        return False
    result = query(
        "-W", "-f=${db:Status-Status} ${db:Status-Eflag}\\n${db-fsys:Files}", "helios"
    )
    status, _, files = result.stdout.partition("\n")
    owned = {line.strip() for line in files.splitlines()}
    return (
        not result.returncode
        and status == "installed ok"
        and all(str(source.path) in owned for source in OBSERVER)
    )


def content_matches(source, data):
    if source == PACKAGE:
        # Allow a release to bump only its literal version. Keep every other
        # byte, including the rest of the assignment, in the comparison.
        data, count = re.subn(
            rb'(?m)^__version__ = "[0-9][A-Za-z0-9.+~-]{0,63}"$',
            b'__version__ = "VERSION"',
            data,
        )
        if count != 1:
            return False
    return hashlib.sha256(data).hexdigest() == source.digest


# Descriptive metadata from Norvi Office 1.7.2 and Helios 0.130.1.
# A package with identical declarations can keep using its profile. Never
# import, execute or parse the application's tool implementation for discovery.
CATALOG = {
    "norvi-office": (
        Source(
            Path("/usr/share/norvi-office/agent/schemas.py"),
            "017f6c1af2108fcbc5b2db8b947a7a9a2e20a9b3d8c218f5eb909e0083b2411f",
        ),
        (
            "calc_format",
            "calc_sheet",
            "calc_write",
            "chart",
            "doc_find",
            "doc_inspect",
            "doc_outline",
            "doc_read",
            "doc_render",
            "office_batch",
            "office_command",
            "office_help",
            "office_open",
            "office_python",
            "office_save",
            "office_status",
            "office_undo",
            "review",
            "shapes",
            "slides",
            "styles",
            "writer_edit",
            "writer_format",
            "writer_insert",
            "writer_page",
            "writer_table",
        ),
    ),
    "helios": (
        Source(
            BACKEND / "os_navigator.py",
            "eb1c69676cc3d65fd4ed6e00876b6c8954e677d3d414e07de71142ffaac5234c",
        ),
        (
            "desktop_click",
            "desktop_inspect",
            "desktop_open_app",
            "desktop_screenshot",
            "desktop_type",
            "desktop_windows",
        ),
    ),
}


def matches(source):
    """Compare a bounded, system-installed regular file to its supported revision."""
    path = source.path
    if path.resolve(strict=True) != path:
        return False
    for parent in path.parents:
        info = parent.stat()
        if info.st_uid != 0 or info.st_mode & 0o022:
            return False
    fd = os.open(path, os.O_RDONLY | os.O_NONBLOCK | os.O_NOFOLLOW)
    with os.fdopen(fd, "rb") as f:
        info = os.fstat(fd)
        if info.st_uid or info.st_mode & 0o022 or not stat.S_ISREG(info.st_mode):
            return False
        limit = 256 * 1024
        data = f.read(limit + 1)
        latest = path.stat()
        return (
            len(data) <= limit
            and os.path.samestat(info, latest)
            and info.st_ctime_ns == latest.st_ctime_ns
            and content_matches(source, data)
        )


def query(*args):
    return subprocess.run(
        ["/usr/bin/dpkg-query", *args],
        stdin=subprocess.DEVNULL,
        stdout=subprocess.PIPE,
        stderr=subprocess.DEVNULL,
        text=True,
        timeout=1,
        env={"LC_ALL": "C", "PATH": "/usr/bin"},
    )


def inventory():
    """GVariant (ua(ssas)). Omit absent packages. Empty names mean unverified."""
    entries = []
    for package, (source, names) in CATALOG.items():
        version = ""
        try:
            pkg = query(
                "-W", "-f=${db:Status-Status} ${db:Status-Eflag} ${Version}", package
            )
            if pkg.returncode == 1 and not pkg.stdout:
                continue
            if pkg.returncode:
                raise ValueError("package database unavailable")
            status, flag, value = pkg.stdout.split()
            if status in ("not-installed", "config-files"):
                continue
            if (
                status != "installed"
                or flag != "ok"
                or not re.fullmatch(r"[A-Za-z0-9:.~+-]{1,64}", value)
            ):
                raise ValueError("package in transition")
            version = value
            owner = query("-S", str(source.path))
            if (
                owner.returncode
                or owner.stdout.strip() != f"{package}: {source.path}"
                or not matches(source)
            ):
                raise ValueError("unsupported declarations")
        except (ValueError, OSError, subprocess.SubprocessError, RuntimeError):
            entries.append((package, version, []))
        else:
            entries.append((package, version, list(names)))
    return f"(1, {entries})"


if __name__ == "__main__":
    if not os.getuid() or os.getuid() != os.geteuid():
        sys.exit(1)
    if sys.argv[1:] == ["1", "sessions"]:
        print(snapshot(Path.home()))
    elif sys.argv[1:] == ["1", "catalog"]:
        print(inventory())
    else:
        sys.exit(1)
