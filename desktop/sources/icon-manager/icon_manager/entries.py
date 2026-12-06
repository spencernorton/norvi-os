"""Discover freedesktop application launchers in XDG precedence order.

The scanner intentionally has no GTK dependency.  That keeps discovery and
reconciliation usable from ``icon-manager doctor`` and from headless tests.
"""
from __future__ import annotations

import errno
import locale
import os
import re
import shlex
import shutil
from collections.abc import Iterable, Mapping, Sequence
from dataclasses import dataclass, field
from pathlib import Path

from .safe_files import read_regular_file_no_follow

PWA_FILENAME_RE = re.compile(
    r"^(chrome|chromium|brave|google-chrome|microsoft-edge|msedge)-[a-z0-9]{16,}-.*\.desktop$",
    re.IGNORECASE,
)
PWA_EXEC_RE = re.compile(r"(?:^|\s)--app(?:=|-id=)", re.IGNORECASE)


@dataclass(frozen=True)
class ApplicationDirectory:
    path: Path
    source: str
    writable_user_dir: bool = False


@dataclass
class Entry:
    desktop_id: str
    path: Path
    source: str
    name: str
    icon: str
    exec_line: str
    is_pwa: bool
    no_display: bool
    has_user_override: bool
    try_exec: str = ""
    dbus_activatable: bool = False
    only_show_in: tuple[str, ...] = field(default_factory=tuple)
    not_show_in: tuple[str, ...] = field(default_factory=tuple)

    def sort_key(self) -> str:
        return (self.name or self.desktop_id).casefold()


@dataclass(frozen=True)
class EntryAssessment:
    """Current-desktop visibility verdict for one discovered launcher."""

    visible: bool
    reasons: tuple[str, ...]


def current_desktops(env: Mapping[str, str] | None = None) -> tuple[str, ...]:
    """Return the ``XDG_CURRENT_DESKTOP`` colon list (empty when unknown)."""

    values = os.environ if env is None else env
    raw = values.get("XDG_CURRENT_DESKTOP", "")
    return tuple(part.strip() for part in raw.split(":") if part.strip())


def split_desktop_list(value: str | None) -> tuple[str, ...]:
    """Split a semicolon-separated desktop-list key, dropping empties."""

    if not value:
        return ()
    return tuple(part.strip() for part in value.split(";") if part.strip())


_ENV_ASSIGNMENT_RE = re.compile(r"^[A-Za-z_][A-Za-z0-9_]*=")


def _parse_exec(exec_line: str) -> tuple[str | None, str | None, bool]:
    """Parse an ``Exec`` line into (program, PATH override, PATH unknown).

    Leading ``env`` wrappers and assignments are skipped, but any
    ``PATH`` manipulation is preserved: the launched program is looked
    up with the environment ``env`` constructs, not the caller's, so
    discarding a ``PATH=/opt/vendor/bin`` assignment would misclassify
    a working launcher as unavailable. A cleared environment (`-i`,
    `-u PATH`) resolves through the OS default search path. Values
    needing shell expansion make the outcome unknown, which callers
    must treat as visible — never as proof of absence.
    """

    text = exec_line.strip()
    if not text:
        return None, None, False
    try:
        tokens = shlex.split(text, posix=True)
    except ValueError:
        return None, None, False
    path_override: str | None = None
    path_unknown = False
    index = 0
    while index < len(tokens):
        token = tokens[index]
        basename = token.rsplit("/", 1)[-1]
        if basename == "env":
            index += 1
            continue
        if token.startswith("-") and index > 0:
            # An env option. Options taking a separate argument (-u NAME,
            # -C DIR, --unset=NAME handled inline) skip the next token too.
            if token in {"-i", "--ignore-environment", "-"}:
                path_override, path_unknown = os.defpath, False
            elif token == "--":
                pass  # Option terminator; the next token is the program.
            elif token in {"-u", "--unset"}:
                if index + 1 < len(tokens) and tokens[index + 1] == "PATH":
                    path_override, path_unknown = os.defpath, False
                index += 1
            elif token.startswith("--unset="):
                if token.partition("=")[2] == "PATH":
                    path_override, path_unknown = os.defpath, False
            elif token.startswith("-u") and len(token) > 2:
                if token[2:] == "PATH":
                    path_override, path_unknown = os.defpath, False
            elif token in {"-C", "--chdir"}:
                index += 1
            elif token.startswith("--chdir=") or (
                token.startswith("-C") and len(token) > 2
            ):
                pass
            else:
                # Unsupported env syntax (e.g. -S split-string): which
                # program runs, and how it resolves, cannot be known
                # without running env. Unknown, never proof of absence.
                return None, None, True
            index += 1
            continue
        if _ENV_ASSIGNMENT_RE.match(token):
            name, _equals, value = token.partition("=")
            if name == "PATH":
                if "$" in value:
                    path_override, path_unknown = None, True
                else:
                    path_override, path_unknown = value, not value
            index += 1
            continue
        return token, path_override, path_unknown
    return None, None, False


def exec_program(exec_line: str) -> str | None:
    """Extract the program token from an ``Exec`` line without running it.

    Leading ``env`` wrappers and ``VAR=value`` assignments are skipped.
    Returns ``None`` when the line cannot be parsed confidently; callers
    must treat that as unknown, never as proof of absence.
    """

    program, _override, _unknown = _parse_exec(exec_line)
    return program


def _program_available(
    program: str,
    env: Mapping[str, str] | None,
    *,
    path_override: str | None = None,
) -> bool | None:
    """True/False when availability is decidable, else ``None`` (unknown)."""

    if not program:
        return None
    if "/" in program:
        if not program.startswith("/"):
            return None  # Relative path: resolution depends on launch cwd.
        candidate = Path(program)
        try:
            return candidate.is_file() and os.access(candidate, os.X_OK)
        except OSError:
            return None
    if path_override is not None:
        search_path: str = path_override
    elif env is None:
        search_path = os.environ.get("PATH", os.defpath)
    else:
        # An explicit environment without PATH must not silently inherit
        # the host PATH (shutil.which falls back to os.environ when path
        # is None); use the OS default search path for determinism.
        search_path = env.get("PATH", os.defpath)
    # Relative PATH entries (including empty ones) resolve against the
    # launch working directory — which `env --chdir` can also change —
    # never against this process's directory. Search absolute entries
    # positively; when they miss and a relative entry could still hit,
    # availability is unknown rather than falsely absent.
    entries = search_path.split(os.pathsep)
    absolute = [entry for entry in entries if entry.startswith("/")]
    if absolute and shutil.which(program, path=os.pathsep.join(absolute)):
        return True
    if len(absolute) != len(entries):
        return None
    return False


def assess_entry(
    entry: Entry,
    env: Mapping[str, str] | None = None,
    *,
    desktops: tuple[str, ...] | None = None,
) -> EntryAssessment:
    """Classify whether the current desktop would show ``entry``.

    Only positive evidence hides an entry: an unknown desktop, an
    unparseable ``Exec`` line, or an undecidable program path stays
    visible with an explanatory reason. Nothing is executed.
    """

    reasons: list[str] = []
    visible = True
    current = current_desktops(env) if desktops is None else desktops
    if entry.only_show_in or entry.not_show_in:
        if not current:
            reasons.append("desktop_unknown")
        else:
            if entry.only_show_in and not set(current) & set(entry.only_show_in):
                reasons.append("only_show_in_mismatch")
                visible = False
            if entry.not_show_in and set(current) & set(entry.not_show_in):
                reasons.append("not_show_in_match")
                visible = False
    if entry.try_exec:
        available = _program_available(entry.try_exec.strip(), env)
        if available is False:
            reasons.append(f"tryexec_unavailable:{entry.try_exec.strip()}")
            visible = False
    program, path_override, path_unknown = _parse_exec(entry.exec_line)
    if program is None:
        if entry.dbus_activatable:
            reasons.append("dbus_activatable_exec_exempt")
        elif path_unknown:
            reasons.append("exec_unsupported_wrapper")
        elif entry.exec_line.strip():
            reasons.append("exec_unparseable")
        else:
            reasons.append("exec_missing")
            visible = False
    elif entry.dbus_activatable:
        reasons.append("dbus_activatable_exec_exempt")
    elif path_unknown:
        reasons.append("exec_path_unknown")
    else:
        available = _program_available(
            program, env, path_override=path_override
        )
        if available is False:
            reasons.append(f"exec_unavailable:{program}")
            visible = False
    return EntryAssessment(visible, tuple(reasons))


def xdg_data_home(env: Mapping[str, str] | None = None) -> Path:
    values = os.environ if env is None else env
    configured = values.get("XDG_DATA_HOME")
    return Path(configured).expanduser() if configured else Path.home() / ".local/share"


def xdg_config_home(env: Mapping[str, str] | None = None) -> Path:
    values = os.environ if env is None else env
    configured = values.get("XDG_CONFIG_HOME")
    return Path(configured).expanduser() if configured else Path.home() / ".config"


def user_applications_dir(env: Mapping[str, str] | None = None) -> Path:
    return xdg_data_home(env) / "applications"


# Compatibility for callers that imported the original constant. New code
# should call user_applications_dir() so tests and non-default XDG homes work.
USER_APPLICATIONS = user_applications_dir()


def application_directories(
    env: Mapping[str, str] | None = None,
) -> list[ApplicationDirectory]:
    """Return launcher roots from highest to lowest precedence.

    User-created launchers precede user Flatpak exports.  XDG system roots are
    honored in the order from ``XDG_DATA_DIRS`` (whose specified default puts
    ``/usr/local`` before ``/usr``), followed by non-XDG export roots.
    """

    values = os.environ if env is None else env
    home = xdg_data_home(values)
    dirs = [
        ApplicationDirectory(home / "applications", "user", True),
        ApplicationDirectory(
            home / "flatpak/exports/share/applications", "flatpak"
        ),
    ]
    raw_system = values.get("XDG_DATA_DIRS") or "/usr/local/share:/usr/share"
    for raw in raw_system.split(":"):
        if raw:
            dirs.append(ApplicationDirectory(Path(raw) / "applications", "system"))
    dirs.extend(
        [
            ApplicationDirectory(
                Path("/var/lib/flatpak/exports/share/applications"), "flatpak"
            ),
            ApplicationDirectory(
                Path("/var/lib/snapd/desktop/applications"), "snap"
            ),
        ]
    )

    unique: list[ApplicationDirectory] = []
    seen: set[Path] = set()
    for item in dirs:
        expanded = item.path.expanduser()
        if expanded in seen:
            continue
        seen.add(expanded)
        unique.append(
            ApplicationDirectory(expanded, item.source, item.writable_user_dir)
        )
    return unique


def desktop_file_id(root: Path, path: Path) -> str:
    """Build the desktop-file ID defined by the Desktop Entry specification."""

    relative = path.relative_to(root).as_posix()
    if not relative.endswith(".desktop"):
        raise ValueError(f"not a desktop file: {path}")
    return relative[: -len(".desktop")].replace("/", "-")


def _unescape(value: str) -> str:
    if "\\" not in value:
        return value
    replacements = {"s": " ", "n": "\n", "t": "\t", "r": "\r", "\\": "\\"}
    output: list[str] = []
    index = 0
    while index < len(value):
        if value[index] == "\\" and index + 1 < len(value):
            following = value[index + 1]
            if following in replacements:
                output.append(replacements[following])
                index += 2
                continue
        output.append(value[index])
        index += 1
    return "".join(output)


def read_launcher_source(path: Path) -> bytes:
    """Read a discovery source, allowing exports that link to regular files.

    Source launchers are read-only inputs; Flatpak exports commonly traverse
    both a desktop-file link and a deployment-directory link. Resolve those
    links first, then use one bounded no-follow read of the resolved regular
    file. Managed destinations must continue to use the strict reader directly.
    """

    try:
        resolved = path.resolve(strict=True)
    except RuntimeError as exc:
        # Older supported Python versions report symlink loops this way.
        raise OSError(errno.ELOOP, "launcher source contains a symlink loop", path) from exc
    data, _mode = read_regular_file_no_follow(resolved, label="launcher source")
    return data


def read_desktop_entry(path: Path) -> dict[str, str]:
    """Read the main Desktop Entry group without losing duplicate-file safety."""

    text = read_launcher_source(path).decode("utf-8-sig", errors="strict")
    values: dict[str, str] = {}
    in_desktop_entry = False
    found_group = False
    for raw_line in text.splitlines():
        line = raw_line.strip()
        if not line or line.startswith(("#", ";")):
            continue
        if line.startswith("[") and line.endswith("]"):
            in_desktop_entry = line == "[Desktop Entry]"
            found_group = found_group or in_desktop_entry
            continue
        if not in_desktop_entry or "=" not in raw_line:
            continue
        key, value = raw_line.split("=", 1)
        key = key.strip()
        if key and key not in values:
            values[key] = _unescape(value)
    if not found_group:
        raise ValueError("missing [Desktop Entry] group")
    return values


def _truthy(value: str | None) -> bool:
    return bool(value and value.strip().casefold() == "true")


def _locale_candidates(env: Mapping[str, str] | None = None) -> Iterable[str]:
    values = os.environ if env is None else env
    language = values.get("LANGUAGE", "")
    configured = language.split(":") if language else []
    configured.append(
        values.get("LC_ALL")
        or values.get("LC_MESSAGES")
        or values.get("LANG")
        or locale.getlocale()[0]
        or ""
    )
    seen: set[str] = set()
    for candidate in configured:
        normalized = candidate.split(".", 1)[0]
        variants = [normalized]
        if "@" in normalized:
            variants.append(normalized.split("@", 1)[0])
        if "_" in normalized:
            variants.append(normalized.split("_", 1)[0])
        for variant in variants:
            if variant and variant not in seen:
                seen.add(variant)
                yield variant


def _localized_name(values: Mapping[str, str], env: Mapping[str, str] | None) -> str:
    for candidate in _locale_candidates(env):
        key = f"Name[{candidate}]"
        if key in values:
            return values[key]
    return values.get("Name", "")


def parse_entry(
    path: Path,
    source: str,
    *,
    desktop_id: str | None = None,
    env: Mapping[str, str] | None = None,
    writable_user_dir: bool = False,
    values: Mapping[str, str] | None = None,
) -> Entry | None:
    if values is None:
        try:
            values = read_desktop_entry(path)
        except (OSError, UnicodeError, ValueError):
            return None
    if values.get("Type", "Application") != "Application" or _truthy(
        values.get("Hidden")
    ):
        return None
    resolved_id = desktop_id or path.stem
    exec_line = values.get("Exec", "")
    return Entry(
        desktop_id=resolved_id,
        path=path,
        source=source,
        name=_localized_name(values, env) or resolved_id,
        icon=values.get("Icon", ""),
        exec_line=exec_line,
        is_pwa=bool(PWA_FILENAME_RE.match(path.name))
        or bool(PWA_EXEC_RE.search(exec_line)),
        no_display=_truthy(values.get("NoDisplay")),
        has_user_override=writable_user_dir,
        try_exec=values.get("TryExec", ""),
        dbus_activatable=_truthy(values.get("DBusActivatable")),
        only_show_in=split_desktop_list(values.get("OnlyShowIn")),
        not_show_in=split_desktop_list(values.get("NotShowIn")),
    )


def scan_all(
    include_no_display: bool = False,
    *,
    directories: Sequence[ApplicationDirectory] | None = None,
    env: Mapping[str, str] | None = None,
    view: str = "all",
) -> list[Entry]:
    """Scan launchers once, honoring precedence and ``Hidden`` tombstones.

    ``view="all"`` (default) returns every discovered launcher, which is
    what reconciliation and maintenance need: a managed record must stay
    reachable even when its launcher is meant for another desktop or its
    program is gone. ``view="current_desktop"`` additionally applies
    :func:`assess_entry`, matching what the running desktop would show.
    """

    if view not in ("all", "current_desktop"):
        raise ValueError(f"unknown scan view: {view!r}")

    roots = list(
        directories if directories is not None else application_directories(env)
    )
    by_id: dict[str, Entry] = {}
    claimed: set[str] = set()
    for directory in roots:
        if not directory.path.is_dir():
            continue
        try:
            candidates = sorted(
                directory.path.rglob("*.desktop"),
                key=lambda candidate: candidate.relative_to(directory.path).as_posix(),
            )
        except OSError:
            continue
        for path in candidates:
            try:
                entry_id = desktop_file_id(directory.path, path)
            except ValueError:
                continue
            if entry_id in claimed:
                continue
            try:
                values = read_desktop_entry(path)
            except (OSError, UnicodeError, ValueError):
                continue
            if values.get("Type", "Application") != "Application":
                continue
            # Hidden entries are tombstones: they suppress lower-precedence
            # launchers even though they are never returned to the UI.
            claimed.add(entry_id)
            if _truthy(values.get("Hidden")):
                continue
            entry = parse_entry(
                path,
                directory.source,
                desktop_id=entry_id,
                env=env,
                writable_user_dir=directory.writable_user_dir,
                values=values,
            )
            if entry is not None:
                by_id[entry_id] = entry

    entries = [
        entry
        for entry in by_id.values()
        if (include_no_display or not entry.no_display)
        and (view == "all" or assess_entry(entry, env).visible)
    ]
    entries.sort(key=Entry.sort_key)
    return entries


def launcher_body_without_icon_bytes(data: bytes) -> list[str]:
    """Return launcher lines minus the ``Icon`` key, from already-read bytes."""

    return [
        line
        for line in data.decode("utf-8", errors="replace").splitlines()
        if line.split("=", 1)[0].strip() != "Icon"
    ]


def launcher_body_without_icon(path: Path, *, source: bool = False) -> list[str]:
    """Return lines minus ``Icon``; only source inputs may resolve export links."""

    if source:
        data = read_launcher_source(path)
    else:
        data, _mode = read_regular_file_no_follow(path, label="launcher")
    return launcher_body_without_icon_bytes(data)


def find_system_original(
    desktop_id: str,
    *,
    directories: Sequence[ApplicationDirectory] | None = None,
    env: Mapping[str, str] | None = None,
) -> Entry | None:
    roots = list(
        directories if directories is not None else application_directories(env)
    )
    for directory in roots:
        if directory.writable_user_dir or not directory.path.is_dir():
            continue
        for path in sorted(
            directory.path.rglob("*.desktop"),
            key=lambda candidate: candidate.relative_to(directory.path).as_posix(),
        ):
            try:
                candidate_id = desktop_file_id(directory.path, path)
            except ValueError:
                continue
            if candidate_id != desktop_id:
                continue
            return parse_entry(
                path,
                directory.source,
                desktop_id=desktop_id,
                env=env,
            )
    return None
