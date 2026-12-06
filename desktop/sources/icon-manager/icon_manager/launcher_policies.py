"""Narrow, reversible policies for launchers that rewrite themselves.

This module deliberately edits desktop-entry text instead of round-tripping it
through a general configuration parser.  Comments, ordering, unrelated groups,
the UTF-8 BOM, and every existing line ending therefore remain byte-for-byte
unchanged.
"""
from __future__ import annotations

import re
import shlex
from collections.abc import Iterable, Mapping
from dataclasses import dataclass
from typing import Protocol

from .desktop_document import DesktopDocument, DesktopGroup

TELEGRAM_POLICY_ID = "telegram-desktop-integration-v1"

_TELEGRAM_EXECUTABLE = "/opt/Telegram/Telegram"
_TELEGRAM_STATIC_IDS = frozenset({"org.telegram.desktop", "telegramdesktop"})
_TELEGRAM_DYNAMIC_ID_RE = re.compile(r"org\.telegram\.desktop\._[0-9a-f]{32}")
_ASSIGNMENT_RE = re.compile(r"[A-Za-z_][A-Za-z0-9_]*=(.*)", re.DOTALL)
_RAW_TELEGRAM_COMMAND_RE = re.compile(
    rf"(?<!\S){re.escape(_TELEGRAM_EXECUTABLE)}(?=$|\s)"
)


class LauncherPolicyError(ValueError):
    """A launcher cannot be safely identified or edited by a policy."""


class DesktopEntryIdentity(Protocol):
    @property
    def desktop_id(self) -> str: ...


@dataclass(frozen=True)
class LauncherEdit:
    """One reversible, serializable desktop-entry key edit.

    ``None`` represents a key that was absent.  Removal uses the original and
    applied values as a three-way merge: it restores the original only while
    the current value still equals the value applied by Icon Manager.
    """

    group: str
    key: str
    original_value: str | None
    applied_value: str | None

    def to_mapping(self) -> dict[str, str | None]:
        return {
            "group": self.group,
            "key": self.key,
            "original_value": self.original_value,
            "applied_value": self.applied_value,
        }

    @classmethod
    def from_mapping(cls, raw: Mapping[str, object]) -> LauncherEdit:
        required = {"group", "key", "original_value", "applied_value"}
        missing = required.difference(raw)
        if missing:
            raise LauncherPolicyError(
                "launcher edit is missing " + ", ".join(sorted(missing))
            )
        unknown = set(raw).difference(required)
        if unknown:
            raise LauncherPolicyError(
                "launcher edit has unknown fields: " + ", ".join(sorted(unknown))
            )
        group = raw["group"]
        key = raw["key"]
        original = raw["original_value"]
        applied = raw["applied_value"]
        if not isinstance(group, str) or not group:
            raise LauncherPolicyError("launcher edit group must be a non-empty string")
        if not isinstance(key, str) or not key:
            raise LauncherPolicyError("launcher edit key must be a non-empty string")
        if original is not None and not isinstance(original, str):
            raise LauncherPolicyError(
                "launcher edit original_value must be a string or null"
            )
        if applied is not None and not isinstance(applied, str):
            raise LauncherPolicyError(
                "launcher edit applied_value must be a string or null"
            )
        return cls(group, key, original, applied)


@dataclass(frozen=True)
class PolicyOffer:
    id: str
    title: str
    description: str


@dataclass(frozen=True)
class PolicyApplication:
    data: bytes
    edits: tuple[LauncherEdit, ...]


TELEGRAM_POLICY = PolicyOffer(
    id=TELEGRAM_POLICY_ID,
    title="Protect the Telegram launcher",
    description=(
        "Launch Telegram with its desktop-integration updater disabled so it cannot "
        "regenerate the launcher or replace the selected icon. This also pauses "
        "Telegram-managed launcher, D-Bus, and icon updates until the policy is removed."
    ),
)


class _DesktopDocument(DesktopDocument):
    """Policy adapter retaining the module's LauncherPolicyError contract."""

    def __init__(self, data: bytes):
        super().__init__(data, error_type=LauncherPolicyError)


@dataclass(frozen=True)
class _ExecAnalysis:
    command_start: int
    integration_value: str | None
    uses_env: bool


def _analyze_exec(value: str) -> _ExecAnalysis:
    try:
        tokens = shlex.split(value, posix=True)
    except ValueError as exc:
        raise LauncherPolicyError("Telegram Exec= value has invalid quoting") from exc
    if not tokens:
        raise LauncherPolicyError("Telegram Exec= value is empty")

    uses_env = tokens[0] in {"env", "/usr/bin/env"}
    command_index = 0
    integration: str | None = None
    if uses_env:
        command_index = 1
        while command_index < len(tokens):
            assignment = _ASSIGNMENT_RE.fullmatch(tokens[command_index])
            if assignment is None:
                break
            name = tokens[command_index].split("=", 1)[0]
            if name == "DESKTOPINTEGRATION":
                integration = assignment.group(1)
            command_index += 1
    if command_index >= len(tokens) or tokens[command_index] != _TELEGRAM_EXECUTABLE:
        raise LauncherPolicyError(
            f"Exec= must launch exactly {_TELEGRAM_EXECUTABLE}"
        )

    raw_commands = list(_RAW_TELEGRAM_COMMAND_RE.finditer(value))
    if not raw_commands:
        raise LauncherPolicyError(
            f"Exec= must contain the unquoted path {_TELEGRAM_EXECUTABLE}"
        )
    if len(raw_commands) != 1:
        raise LauncherPolicyError(
            f"Exec= must contain the unquoted path {_TELEGRAM_EXECUTABLE} exactly once"
        )
    return _ExecAnalysis(raw_commands[0].start(), integration, uses_env)


def _protected_exec(value: str) -> str:
    analysis = _analyze_exec(value)
    if analysis.integration_value == "1":
        return value
    if analysis.uses_env:
        return (
            value[: analysis.command_start]
            + "DESKTOPINTEGRATION=1 "
            + value[analysis.command_start :]
        )
    leading_length = len(value) - len(value.lstrip(" \t"))
    return (
        value[:leading_length]
        + "env DESKTOPINTEGRATION=1 "
        + value[leading_length:]
    )


def is_telegram_desktop_id(desktop_id: str) -> bool:
    """Return whether a desktop-file ID is one of Telegram's exact native IDs."""

    return desktop_id in _TELEGRAM_STATIC_IDS or bool(
        _TELEGRAM_DYNAMIC_ID_RE.fullmatch(desktop_id)
    )


def is_telegram_dbus_service_name(name: str) -> bool:
    """Return whether ``name`` is Telegram's exact dynamic D-Bus identity."""

    return bool(_TELEGRAM_DYNAMIC_ID_RE.fullmatch(name))


def _analyze_telegram_dbus_exec(value: str) -> _ExecAnalysis:
    """Validate a Telegram service command launching the exact executable.

    Identity is pinned by the caller: the exact dynamic bus ``Name``, the
    exact unquoted executable token, and no ``SystemdService`` bypass.
    Environment assignments before the executable cannot spoof any of those,
    and a service may carry third-party assignments Icon Manager does not own
    (for example graphics workarounds added by the user), so they are
    accepted and always preserved verbatim.  ``env`` *options* such as
    ``-i`` are not assignments: analysis stops there, the next token is not
    the executable, and the value is rejected.
    """

    return _analyze_exec(value)


def _protected_telegram_dbus_exec(value: str) -> str:
    """Return the portable canonical guard for a Telegram activation service.

    Canonical means an absolute ``/usr/bin/env`` (a relative ``env`` is not
    portable under D-Bus activation) plus the owned assignment.  Third-party
    assignments are kept byte-for-byte; only the ``env`` token is
    canonicalized and the owned assignment is inserted immediately before
    the executable when it is not already effective.
    """

    analysis = _analyze_telegram_dbus_exec(value)
    leading_length = len(value) - len(value.lstrip(" \t"))
    if not analysis.uses_env:
        return (
            value[:leading_length]
            + "/usr/bin/env DESKTOPINTEGRATION=1 "
            + value[leading_length:]
        )
    prefix = value[: analysis.command_start]
    after_leading = prefix[leading_length:]
    if after_leading.startswith("/usr/bin/env") and after_leading[12:13] in {" ", "\t"}:
        env_token = "/usr/bin/env"
    elif after_leading.startswith("env") and after_leading[3:4] in {" ", "\t"}:
        env_token = "env"
    else:
        # A quoted or escaped env command token cannot be canonicalized by
        # position without rewriting bytes this policy does not own.
        raise LauncherPolicyError(
            "Telegram D-Bus service Exec= has an unsupported environment wrapper"
        )
    canonical_prefix = (
        value[:leading_length] + "/usr/bin/env" + after_leading[len(env_token) :]
    )
    if analysis.integration_value == "1":
        return canonical_prefix + value[analysis.command_start :]
    return (
        canonical_prefix
        + "DESKTOPINTEGRATION=1 "
        + value[analysis.command_start :]
    )


def _legacy_protected_telegram_dbus_exec(value: str) -> str:
    """Reconstruct the schema-v4 guard emitted before canonicalization."""

    analysis = _analyze_telegram_dbus_exec(value)
    if analysis.integration_value == "1":
        return value
    if analysis.uses_env:
        return (
            value[: analysis.command_start]
            + "DESKTOPINTEGRATION=1 "
            + value[analysis.command_start :]
        )
    leading_length = len(value) - len(value.lstrip(" \t"))
    return (
        value[:leading_length]
        + "env DESKTOPINTEGRATION=1 "
        + value[leading_length:]
    )


def _telegram_dbus_service_document(
    data: bytes,
) -> tuple[_DesktopDocument, DesktopGroup, str, str]:
    document = _DesktopDocument(data)
    group = document.unique_group("D-BUS Service", required=True)
    assert group is not None
    name = document.unique_value(group, "Name", required=True)
    assert name is not None
    if not is_telegram_dbus_service_name(name):
        raise LauncherPolicyError("D-Bus service Name= is not an exact dynamic Telegram identity")
    command = document.unique_value(group, "Exec", required=True)
    assert command is not None
    _analyze_telegram_dbus_exec(command)
    systemd_service = document.unique_value(group, "SystemdService")
    if systemd_service is not None and systemd_service.strip():
        raise LauncherPolicyError("Telegram D-Bus service has a nonempty SystemdService= bypass")
    return document, group, name, command


def telegram_dbus_service_identity(data: bytes) -> str:
    """Validate a native Telegram D-Bus service and return its bus name."""

    _document, _group, name, _command = _telegram_dbus_service_document(data)
    return name


def _telegram_targets(document: _DesktopDocument) -> list[tuple[str, str, str]]:
    main = document.unique_group("Desktop Entry", required=True)
    assert main is not None

    if document.unique_value(main, "Type", required=True) != "Application":
        raise LauncherPolicyError("launcher is not a desktop Application")
    if (
        document.unique_value(main, "StartupWMClass", required=True)
        != "TelegramDesktop"
    ):
        raise LauncherPolicyError("launcher does not have Telegram's exact startup class")
    try_exec = document.unique_value(main, "TryExec")
    if try_exec is not None and try_exec != _TELEGRAM_EXECUTABLE:
        raise LauncherPolicyError(
            f"TryExec= must be exactly {_TELEGRAM_EXECUTABLE} when present"
        )

    main_exec = document.unique_value(main, "Exec", required=True)
    assert main_exec is not None
    _analyze_exec(main_exec)
    # DBusActivatable is managed even when absent; duplicate values are unsafe.
    document.unique_value(main, "DBusActivatable")

    targets = [(main.name, "Exec", _protected_exec(main_exec))]
    targets.append((main.name, "DBusActivatable", "false"))
    for action in document.action_groups():
        action_exec = document.unique_value(action, "Exec")
        if action_exec is None:
            continue
        try:
            protected = _protected_exec(action_exec)
        except LauncherPolicyError:
            # A desktop action owned by another integration remains unrelated.
            continue
        targets.append((action.name, "Exec", protected))
    return targets


def detect_policy(entry: DesktopEntryIdentity, data: bytes) -> PolicyOffer | None:
    """Offer the Telegram policy only to a narrowly identified launcher."""

    if not is_telegram_desktop_id(entry.desktop_id):
        return None
    try:
        _telegram_targets(_DesktopDocument(data))
    except LauncherPolicyError:
        return None
    return TELEGRAM_POLICY


def _validated_prior_edits(edits: Iterable[LauncherEdit]) -> dict[tuple[str, str], LauncherEdit]:
    indexed: dict[tuple[str, str], LauncherEdit] = {}
    for edit in edits:
        if not isinstance(edit, LauncherEdit):
            raise LauncherPolicyError("prior policy edits must be LauncherEdit values")
        allowed = (
            (edit.group == "Desktop Entry" and edit.key in {"Exec", "DBusActivatable"})
            or (edit.group.startswith("Desktop Action ") and edit.key == "Exec")
        )
        if not allowed:
            raise LauncherPolicyError(
                f"policy cannot manage {edit.key}= in [{edit.group}]"
            )
        identity = (edit.group, edit.key)
        if identity in indexed:
            raise LauncherPolicyError(
                f"duplicate prior edit for {edit.key}= in [{edit.group}]"
            )
        indexed[identity] = edit
    return indexed


def apply_policy(
    data: bytes,
    policy_id: str,
    prior_edits: Iterable[LauncherEdit] = (),
) -> PolicyApplication:
    """Apply or rebase a supported policy and return reversible edits."""

    if policy_id != TELEGRAM_POLICY_ID:
        raise LauncherPolicyError(f"unknown launcher policy {policy_id!r}")
    document = _DesktopDocument(data)
    targets = _telegram_targets(document)
    prior = _validated_prior_edits(prior_edits)
    edits: list[LauncherEdit] = []

    for group_name, key, applied_value in targets:
        group = document.unique_group(group_name, required=True)
        assert group is not None
        current = document.unique_value(group, key)
        old_edit = prior.get((group_name, key))
        if old_edit is not None and current in {
            old_edit.original_value,
            old_edit.applied_value,
        }:
            original = old_edit.original_value
        elif old_edit is not None and key == "Exec" and current is not None:
            # A vendor may change arguments while leaving our guard in place.
            # Rebase onto that external value with only our owned insertion
            # removed; otherwise later removal would mistake the guard for a
            # vendor-owned original and leak it after policy state is cleared.
            original = _remove_owned_exec_guard(current, old_edit)
        else:
            # A new vendor value becomes the base of the rebased edit.  This
            # lets later removal restore that update instead of stale content.
            original = current
        document.set_value(group_name, key, applied_value)
        edits.append(LauncherEdit(group_name, key, original, applied_value))

    target_identities = {(group, key) for group, key, _value in targets}
    for identity, old_edit in prior.items():
        if identity in target_identities or old_edit.key != "Exec":
            continue
        group = document.unique_group(old_edit.group, required=False)
        if group is None or document.unique_value(group, "Exec") is None:
            # Removing an action or its command removes the launch path and is
            # safe to forget during rebase.
            continue
        raise LauncherPolicyError(
            f"previously guarded Exec= in [{old_edit.group}] is no longer a "
            "direct Telegram command"
        )
    return PolicyApplication(document.to_bytes(), tuple(edits))


def _remove_reordered_owned_assignment(prefix: str) -> str:
    """Remove the single owned assignment from an ``env`` prefix it moved in.

    A third party may insert its own assignments after the guard.  The owned
    assignment is still structurally unambiguous when it is the only
    ``DESKTOPINTEGRATION`` token in a prefix of plain, unquoted assignments:
    excise exactly that token and one following separator, preserving every
    other byte.  Anything quoted, escaped, duplicated, or otherwise not
    re-derivable by position keeps the original refuse-removal behavior.
    """

    refusal = LauncherPolicyError(
        "cannot safely remove the Telegram launch guard from an edited Exec= value"
    )
    if any(character in prefix for character in "\"'\\"):
        raise refusal
    tokens = list(re.finditer(r"\S+", prefix))
    # Leading whitespace produces no token; the env command is the first one.
    if len(tokens) < 2 or tokens[0].group() not in {"env", "/usr/bin/env"}:
        raise refusal
    assignments = tokens[1:]
    if any(
        _ASSIGNMENT_RE.fullmatch(token.group()) is None for token in assignments
    ):
        raise refusal
    owned = [
        token for token in assignments if token.group() == "DESKTOPINTEGRATION=1"
    ]
    named = [
        token
        for token in assignments
        if token.group().split("=", 1)[0] == "DESKTOPINTEGRATION"
    ]
    if len(owned) != 1 or len(named) != 1:
        raise refusal
    token = owned[0]
    remainder = prefix[token.end() :]
    if remainder[:1] in {" ", "\t"}:
        remainder = remainder[1:]
    elif remainder:
        raise refusal
    return prefix[: token.start()] + remainder


def _remove_owned_exec_guard(current: str, edit: LauncherEdit) -> str:
    """Remove only the guard inserted by this policy from an edited Exec value.

    Exact applied values are restored by ``remove_policy`` before this helper is
    called.  This path handles a vendor or user changing unrelated arguments
    while retaining Icon Manager's guard.  If the insertion cannot still be
    identified structurally, refusing removal is safer than losing the state
    that records an active launch-time policy.
    """

    original = edit.original_value
    if original is None:
        if "DESKTOPINTEGRATION=1" in current:
            raise LauncherPolicyError(
                "cannot safely remove the Telegram launch guard from an edited Exec= value"
            )
        return current

    try:
        original_analysis = _analyze_exec(original)
    except LauncherPolicyError as exc:
        raise LauncherPolicyError(
            "recorded Telegram Exec= value is no longer safe to reverse"
        ) from exc

    # The policy does not own a guard that was already present in the source.
    if original_analysis.integration_value == "1":
        return current

    try:
        current_analysis = _analyze_exec(current)
    except LauncherPolicyError as exc:
        if "DESKTOPINTEGRATION=1" not in current:
            return current
        raise LauncherPolicyError(
            "cannot safely remove the Telegram launch guard from an edited Exec= value"
        ) from exc

    if current_analysis.integration_value != "1":
        return current

    # Whichever positional path removes the guard, it must be the only
    # DESKTOPINTEGRATION assignment present: excising one of several would
    # clear ownership while a duplicate keeps the guard effective.
    tokens = shlex.split(current, posix=True)
    command_token_index = tokens.index(_TELEGRAM_EXECUTABLE)
    named_assignments = [
        token
        for token in tokens[1:command_token_index]
        if token.split("=", 1)[0] == "DESKTOPINTEGRATION"
        and _ASSIGNMENT_RE.fullmatch(token) is not None
    ]
    if len(named_assignments) != 1:
        raise LauncherPolicyError(
            "cannot safely remove the Telegram launch guard from an edited Exec= value"
        )

    owned_assignment = "DESKTOPINTEGRATION=1 "
    prefix = current[: current_analysis.command_start]
    if prefix.endswith(owned_assignment):
        without_assignment = prefix[: -len(owned_assignment)]
    else:
        without_assignment = _remove_reordered_owned_assignment(prefix)
    suffix = current[current_analysis.command_start :]
    if not original_analysis.uses_env:
        leading_length = len(current) - len(current.lstrip(" \t"))
        leading = current[:leading_length]
        # For an originally bare command, remove the whole wrapper when it is
        # still exactly the wrapper inserted by _protected_exec.  If another
        # party added environment assignments, retain its useful env command
        # and remove only our assignment.
        if without_assignment in {
            leading + "env ",
            leading + "/usr/bin/env ",
        }:
            return leading + suffix
    return without_assignment + suffix


def _validated_dbus_service_edit(
    edits: Iterable[LauncherEdit],
) -> LauncherEdit | None:
    values = list(edits)
    if not values:
        return None
    if len(values) != 1:
        raise LauncherPolicyError("Telegram D-Bus service policy requires exactly one Exec= edit")
    edit = values[0]
    if not isinstance(edit, LauncherEdit):
        raise LauncherPolicyError("prior service policy edit must be a LauncherEdit")
    if (edit.group, edit.key) != ("D-BUS Service", "Exec"):
        raise LauncherPolicyError(f"service policy cannot manage {edit.key}= in [{edit.group}]")
    if edit.original_value is None or edit.applied_value is None:
        raise LauncherPolicyError("service policy Exec= values cannot be absent")
    _analyze_telegram_dbus_exec(edit.original_value)
    applied = _analyze_telegram_dbus_exec(edit.applied_value)
    if applied.integration_value != "1":
        raise LauncherPolicyError("recorded Telegram D-Bus service policy is not guarded")
    canonical = _protected_telegram_dbus_exec(edit.original_value)
    legacy = _legacy_protected_telegram_dbus_exec(edit.original_value)
    if edit.applied_value not in {canonical, legacy}:
        raise LauncherPolicyError("recorded Telegram D-Bus service edit is not a reversible guard")
    return edit


def _schema_v4_representable_dbus_exec(value: str) -> bool:
    """Return whether the pre-1.3.0 schema-v4 validator accepts ``value``.

    That validator accepted a direct command, or an ``env`` wrapper whose
    sole assignment was the owned guard.  Recording anything else in
    schema-v4 state would make the whole document fail validation in a
    downgraded client instead of failing closed here.
    """

    try:
        analysis = _analyze_telegram_dbus_exec(value)
    except LauncherPolicyError:
        return False
    if not analysis.uses_env:
        return True
    tokens = shlex.split(value, posix=True)
    command_index = tokens.index(_TELEGRAM_EXECUTABLE)
    return tokens[1:command_index] == ["DESKTOPINTEGRATION=1"]


def telegram_dbus_service_edit_is_schema_v4_representable(
    edit: LauncherEdit,
) -> bool:
    """Return whether ``edit`` can be stored without breaking v1.1.1 loading."""

    return (
        isinstance(edit, LauncherEdit)
        and edit.original_value is not None
        and edit.applied_value is not None
        and _schema_v4_representable_dbus_exec(edit.original_value)
        and _schema_v4_representable_dbus_exec(edit.applied_value)
    )


def telegram_dbus_service_legacy_compatible_edit(
    edit: LauncherEdit,
) -> LauncherEdit:
    """Return schema-v4 service state that v1.1.1 can still validate.

    D-Bus service bytes use the portable absolute ``/usr/bin/env`` command,
    but v1.1.1 reconstructed a relative ``env`` guard when validating schema 4.
    Keeping that reversible applied value in state preserves downgrade loading;
    v1.1.2 validates either representation and reconciles the actual file by
    structure plus its separately recorded content hash.

    Third-party environment assignments are recognizable in the live file
    since 1.3.0 but are *not* representable in schema-v4 state: persisting
    them would corrupt downgrade loading, so this conversion refuses them
    and callers must keep any previously recorded edit instead.
    """

    validated = _validated_dbus_service_edit((edit,))
    assert validated is not None
    assert validated.original_value is not None
    candidate = LauncherEdit(
        validated.group,
        validated.key,
        validated.original_value,
        _legacy_protected_telegram_dbus_exec(validated.original_value),
    )
    if not telegram_dbus_service_edit_is_schema_v4_representable(candidate):
        raise LauncherPolicyError(
            "Telegram D-Bus service has third-party environment assignments "
            "that cannot be recorded in schema-v4 state"
        )
    return candidate


def apply_telegram_dbus_service_policy(
    data: bytes,
    service_name: str,
    prior_edits: Iterable[LauncherEdit] = (),
) -> PolicyApplication:
    """Apply or rebase the Telegram guard on one exact D-Bus service."""

    if not is_telegram_dbus_service_name(service_name):
        raise LauncherPolicyError("service name is not an exact dynamic Telegram identity")
    document, group, identity, current = _telegram_dbus_service_document(data)
    if identity != service_name:
        raise LauncherPolicyError(
            "D-Bus service Name= does not match the requested service identity"
        )
    old_edit = _validated_dbus_service_edit(prior_edits)
    applied = _protected_telegram_dbus_exec(current)
    if old_edit is not None and current in {
        old_edit.original_value,
        old_edit.applied_value,
    }:
        original = old_edit.original_value
    elif old_edit is not None:
        original = _remove_owned_exec_guard(current, old_edit)
    else:
        original = current
    edit = LauncherEdit(group.name, "Exec", original, applied)
    document.set_value(group.name, "Exec", applied)
    return PolicyApplication(document.to_bytes(), (edit,))


def remove_telegram_dbus_service_policy(
    data: bytes,
    edits: Iterable[LauncherEdit],
) -> bytes:
    """Three-way-remove only the guard owned in a D-Bus service file."""

    edit = _validated_dbus_service_edit(edits)
    if edit is None:
        return data
    document = _DesktopDocument(data)
    group = document.unique_group("D-BUS Service", required=False)
    if group is None:
        return data
    current = document.unique_value(group, "Exec")
    if current is None:
        return data
    assert edit.original_value is not None
    if current in {
        edit.applied_value,
        _protected_telegram_dbus_exec(edit.original_value),
    }:
        document.set_value(group.name, "Exec", edit.original_value)
    else:
        document.set_value(
            group.name,
            "Exec",
            _remove_owned_exec_guard(current, edit),
        )
    return document.to_bytes()


def telegram_dbus_service_policy_is_applied(
    data: bytes,
    service_name: str,
    prior_edits: Iterable[LauncherEdit] = (),
) -> bool:
    """Return whether the exact Telegram service has its launch guard."""

    if not is_telegram_dbus_service_name(service_name):
        return False
    try:
        _document, _group, identity, command = _telegram_dbus_service_document(data)
        _validated_dbus_service_edit(prior_edits)
        return (
            identity == service_name
            and command == _protected_telegram_dbus_exec(command)
        )
    except LauncherPolicyError:
        return False


def remove_policy(data: bytes, edits: Iterable[LauncherEdit]) -> bytes:
    """Three-way-remove policy-owned values while preserving external edits."""

    indexed = _validated_prior_edits(edits)
    document = _DesktopDocument(data)
    for edit in indexed.values():
        group = document.unique_group(edit.group, required=False)
        if group is None:
            continue
        current = document.unique_value(group, edit.key)
        if current == edit.applied_value:
            document.set_value(edit.group, edit.key, edit.original_value)
        elif edit.key == "Exec" and current is not None:
            document.set_value(
                edit.group,
                edit.key,
                _remove_owned_exec_guard(current, edit),
            )
    return document.to_bytes()


def policy_is_applied(
    data: bytes,
    policy_id: str,
    prior_edits: Iterable[LauncherEdit] = (),
) -> bool:
    """Return whether every key managed by ``policy_id`` has its policy value."""

    if policy_id != TELEGRAM_POLICY_ID:
        return False
    try:
        document = _DesktopDocument(data)
        targets = _telegram_targets(document)
        for group_name, key, expected in targets:
            group = document.unique_group(group_name, required=True)
            assert group is not None
            if document.unique_value(group, key) != expected:
                return False
        # A Telegram action that was previously guarded must not silently
        # disappear from the recomputed target set merely because an external
        # edit changed it to a wrapper. Missing actions are harmless; remaining
        # commands must still launch the exact Telegram binary with the guard.
        for edit in _validated_prior_edits(prior_edits).values():
            if edit.key != "Exec" or edit.group == "Desktop Entry":
                continue
            group = document.unique_group(edit.group, required=False)
            if group is None:
                continue
            current = document.unique_value(group, "Exec")
            if current is None:
                continue
            if _analyze_exec(current).integration_value != "1":
                return False
    except LauncherPolicyError:
        return False
    return True


def telegram_autostart_bypasses_policy(data: bytes) -> bool:
    """Return whether an autostart entry directly launches unguarded Telegram."""

    try:
        document = _DesktopDocument(data)
        main = document.unique_group("Desktop Entry", required=True)
        assert main is not None
        if document.unique_value(main, "Type", required=True) != "Application":
            return False
        hidden = document.unique_value(main, "Hidden")
        if hidden is not None and hidden.strip() in {"true", "1"}:
            return False
        command = document.unique_value(main, "Exec", required=True)
        assert command is not None
        analysis = _analyze_exec(command)
        return analysis.integration_value != "1"
    except LauncherPolicyError:
        # Ambiguous metadata must fail closed. GLib accepts some duplicate
        # keys using last-value semantics, while the policy parser rejects
        # them; a file that still names the raw Telegram binary is therefore a
        # possible active bypass and must block protection.
        return _TELEGRAM_EXECUTABLE.encode() in data


__all__ = [
    "TELEGRAM_POLICY_ID",
    "LauncherEdit",
    "LauncherPolicyError",
    "PolicyApplication",
    "PolicyOffer",
    "apply_policy",
    "apply_telegram_dbus_service_policy",
    "detect_policy",
    "is_telegram_dbus_service_name",
    "is_telegram_desktop_id",
    "policy_is_applied",
    "remove_policy",
    "remove_telegram_dbus_service_policy",
    "telegram_autostart_bypasses_policy",
    "telegram_dbus_service_edit_is_schema_v4_representable",
    "telegram_dbus_service_identity",
    "telegram_dbus_service_legacy_compatible_edit",
    "telegram_dbus_service_policy_is_applied",
]
