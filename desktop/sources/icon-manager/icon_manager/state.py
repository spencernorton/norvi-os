"""Versioned persistent state and crash-safe filesystem primitives."""
from __future__ import annotations

import contextlib
import fcntl
import json
import os
import re
import tempfile
import threading
from collections.abc import Iterator, Mapping
from dataclasses import asdict, dataclass, field, fields
from datetime import UTC, datetime
from pathlib import Path

from . import STATE_SCHEMA_VERSION
from .entries import xdg_data_home
from .launcher_policies import (
    TELEGRAM_POLICY_ID,
    LauncherEdit,
    LauncherPolicyError,
    apply_telegram_dbus_service_policy,
    is_telegram_dbus_service_name,
    is_telegram_desktop_id,
)


class StateError(RuntimeError):
    """Base class for state failures that must be shown to the user."""


class StateCorruptionError(StateError):
    pass


class UnsupportedStateVersionError(StateError):
    pass


@dataclass(frozen=True)
class TelegramDBusServiceRecord:
    """Reversible state for one shared Telegram D-Bus activation service."""

    service_name: str
    applied_sha256: str
    exec_edit: LauncherEdit

    @classmethod
    def from_mapping(
        cls, service_name: str, raw: Mapping[str, object]
    ) -> TelegramDBusServiceRecord:
        required = {"service_name", "applied_sha256", "exec_edit"}
        missing = required.difference(raw)
        if missing:
            raise StateCorruptionError(
                f"Telegram D-Bus service {service_name!r} is missing " + ", ".join(sorted(missing))
            )
        unknown = set(raw).difference(required)
        if unknown:
            raise StateCorruptionError(
                f"Telegram D-Bus service {service_name!r} has unknown fields: "
                + ", ".join(sorted(unknown))
            )
        recorded_name = raw["service_name"]
        if recorded_name != service_name:
            raise StateCorruptionError(
                f"Telegram D-Bus service key {service_name!r} does not match its service_name"
            )
        if not is_telegram_dbus_service_name(service_name):
            raise StateCorruptionError(f"Telegram D-Bus service name {service_name!r} is unsafe")
        applied_sha256 = raw["applied_sha256"]
        if not isinstance(applied_sha256, str) or not re.fullmatch(
            r"[0-9a-f]{64}", applied_sha256
        ):
            raise StateCorruptionError(
                f"Telegram D-Bus service {service_name!r} has an invalid applied_sha256"
            )
        raw_edit = raw["exec_edit"]
        if not isinstance(raw_edit, Mapping):
            raise StateCorruptionError(
                f"Telegram D-Bus service {service_name!r} has a non-object exec_edit"
            )
        try:
            exec_edit = LauncherEdit.from_mapping(raw_edit)
        except LauncherPolicyError as exc:
            raise StateCorruptionError(
                f"Telegram D-Bus service {service_name!r} has an invalid exec_edit: {exc}"
            ) from exc
        if exec_edit.group != "D-BUS Service" or exec_edit.key != "Exec":
            raise StateCorruptionError(
                f"Telegram D-Bus service {service_name!r} has an unsafe exec_edit"
            )
        if exec_edit.original_value is None or exec_edit.applied_value is None:
            raise StateCorruptionError(
                f"Telegram D-Bus service {service_name!r} has an unsafe exec_edit"
            )
        try:
            original_service = (
                "[D-BUS Service]\n"
                f"Name={service_name}\n"
                f"Exec={exec_edit.original_value}\n"
            ).encode()
            reapplied = apply_telegram_dbus_service_policy(
                original_service,
                service_name,
                (exec_edit,),
            )
        except (LauncherPolicyError, UnicodeError) as exc:
            raise StateCorruptionError(
                f"Telegram D-Bus service {service_name!r} has an unsafe exec_edit: {exc}"
            ) from exc
        if reapplied.edits[0].original_value != exec_edit.original_value:
            raise StateCorruptionError(
                f"Telegram D-Bus service {service_name!r} has a non-reversible exec_edit"
            )
        return cls(service_name, applied_sha256, exec_edit)

    def to_mapping(self) -> dict[str, object]:
        return asdict(self)


@dataclass
class OverrideRecord:
    desktop_id: str
    original_icon: str
    original_source: str
    created_override_file: bool
    managed_icon_path: str
    applied_icon_source: str
    target_path: str = ""
    applied_desktop_sha256: str = ""
    managed_image_sha256: str = ""
    updated_at: str = ""
    launcher_policy: str = ""
    launcher_policy_edits: list[LauncherEdit] = field(default_factory=list)

    @classmethod
    def from_mapping(
        cls, desktop_id: str, raw: Mapping[str, object]
    ) -> OverrideRecord:
        known = {item.name for item in fields(cls)}
        values = {key: value for key, value in raw.items() if key in known}
        values.setdefault("desktop_id", desktop_id)
        raw_edits = values.pop("launcher_policy_edits", [])
        required = {
            "desktop_id",
            "original_icon",
            "original_source",
            "created_override_file",
            "managed_icon_path",
            "applied_icon_source",
        }
        missing = required.difference(values)
        if missing:
            raise StateCorruptionError(
                f"record {desktop_id!r} is missing {', '.join(sorted(missing))}"
            )
        if values["desktop_id"] != desktop_id:
            raise StateCorruptionError(
                f"record key {desktop_id!r} does not match its desktop_id"
            )
        if not isinstance(values["created_override_file"], bool):
            raise StateCorruptionError(
                f"record {desktop_id!r} has a non-boolean created_override_file"
            )
        string_fields = required.difference({"created_override_file"}) | {
            "target_path",
            "applied_desktop_sha256",
            "managed_image_sha256",
            "updated_at",
            "launcher_policy",
        }
        for key in string_fields:
            if key in values and not isinstance(values[key], str):
                raise StateCorruptionError(
                    f"record {desktop_id!r} has a non-string {key}"
                )
        if not isinstance(raw_edits, list):
            raise StateCorruptionError(
                f"record {desktop_id!r} has non-list launcher_policy_edits"
            )
        try:
            edits: list[LauncherEdit] = []
            for item in raw_edits:
                if not isinstance(item, Mapping):
                    raise LauncherPolicyError("launcher edit must be an object")
                edits.append(LauncherEdit.from_mapping(item))
        except LauncherPolicyError as exc:
            raise StateCorruptionError(
                f"record {desktop_id!r} has invalid launcher policy edits: {exc}"
            ) from exc
        policy = values.get("launcher_policy", "")
        if policy not in {"", TELEGRAM_POLICY_ID}:
            raise StateCorruptionError(
                f"record {desktop_id!r} has unknown launcher_policy {policy!r}"
            )
        if policy == TELEGRAM_POLICY_ID and not is_telegram_desktop_id(desktop_id):
            raise StateCorruptionError(
                f"record {desktop_id!r} cannot own the Telegram launcher policy"
            )
        if bool(policy) != bool(edits):
            raise StateCorruptionError(
                f"record {desktop_id!r} must store launcher policy and edits together"
            )
        identities: set[tuple[str, str]] = set()
        for edit in edits:
            allowed = (
                edit.group == "Desktop Entry"
                and edit.key in {"Exec", "DBusActivatable"}
            ) or (edit.group.startswith("Desktop Action ") and edit.key == "Exec")
            identity = (edit.group, edit.key)
            if not allowed or identity in identities:
                raise StateCorruptionError(
                    f"record {desktop_id!r} has unsafe or duplicate launcher policy edits"
                )
            identities.add(identity)
        if policy == TELEGRAM_POLICY_ID and not {
            ("Desktop Entry", "Exec"),
            ("Desktop Entry", "DBusActivatable"),
        }.issubset(identities):
            raise StateCorruptionError(
                f"record {desktop_id!r} has incomplete Telegram launcher policy edits"
            )
        values["launcher_policy_edits"] = edits
        return cls(**values)  # type: ignore[arg-type]

    def to_mapping(self) -> dict[str, object]:
        return asdict(self)


@dataclass(frozen=True)
class LoadedState:
    records: dict[str, OverrideRecord]
    telegram_dbus_services: dict[str, TelegramDBusServiceRecord]
    migrated: bool


def _validate_telegram_dbus_service_owners(
    records: Mapping[str, OverrideRecord],
    telegram_dbus_services: Mapping[str, TelegramDBusServiceRecord],
) -> None:
    invalid_owners = sorted(
        desktop_id
        for desktop_id, record in records.items()
        if record.launcher_policy == TELEGRAM_POLICY_ID
        and not is_telegram_desktop_id(desktop_id)
    )
    if invalid_owners:
        raise StateCorruptionError(
            "Telegram launcher policy has invalid owner IDs: "
            + ", ".join(invalid_owners)
        )
    if telegram_dbus_services and not any(
        record.launcher_policy == TELEGRAM_POLICY_ID for record in records.values()
    ):
        raise StateCorruptionError(
            "Telegram D-Bus services require a protected Telegram launcher"
        )


def utc_now() -> str:
    return datetime.now(UTC).isoformat(timespec="seconds")


def fsync_directory(path: Path) -> None:
    descriptor = os.open(path, os.O_RDONLY | getattr(os, "O_DIRECTORY", 0))
    try:
        os.fsync(descriptor)
    finally:
        os.close(descriptor)


def atomic_write(path: Path, data: bytes, mode: int = 0o600) -> None:
    """Durably replace ``path`` using a temporary file in the same directory."""

    path.parent.mkdir(parents=True, exist_ok=True)
    descriptor, temporary_name = tempfile.mkstemp(
        prefix=f".{path.name}.", suffix=".tmp", dir=path.parent
    )
    temporary = Path(temporary_name)
    try:
        os.fchmod(descriptor, mode)
        with os.fdopen(descriptor, "wb", closefd=True) as stream:
            stream.write(data)
            stream.flush()
            os.fsync(stream.fileno())
        os.replace(temporary, path)
        fsync_directory(path.parent)
    except BaseException:
        with contextlib.suppress(OSError):
            os.close(descriptor)
        temporary.unlink(missing_ok=True)
        raise


def durable_unlink(path: Path) -> None:
    path.unlink(missing_ok=True)
    if path.parent.exists():
        fsync_directory(path.parent)


_THREAD_LOCKS: dict[Path, threading.RLock] = {}
_THREAD_LOCKS_GUARD = threading.Lock()


class StateStore:
    def __init__(self, data_dir: Path | None = None):
        self.data_dir = data_dir or xdg_data_home() / "icon-manager"
        self.state_file = self.data_dir / "state.json"
        self.v01_backup_file = self.data_dir / "state.v0.1.backup.json"
        self.lock_file = self.data_dir / "state.lock"
        self.icon_store = self.data_dir / "icons"

    @contextlib.contextmanager
    def locked(self) -> Iterator[None]:
        self.data_dir.mkdir(parents=True, exist_ok=True)
        normalized = self.lock_file.absolute()
        with _THREAD_LOCKS_GUARD:
            thread_lock = _THREAD_LOCKS.setdefault(normalized, threading.RLock())
        with thread_lock:
            descriptor = os.open(self.lock_file, os.O_CREAT | os.O_RDWR, 0o600)
            try:
                fcntl.flock(descriptor, fcntl.LOCK_EX)
                yield
            finally:
                fcntl.flock(descriptor, fcntl.LOCK_UN)
                os.close(descriptor)

    def load(self) -> LoadedState:
        if not self.state_file.exists():
            return LoadedState({}, {}, False)
        try:
            raw = json.loads(self.state_file.read_text(encoding="utf-8"))
        except (OSError, UnicodeError, json.JSONDecodeError) as exc:
            raise StateCorruptionError(
                f"cannot read {self.state_file}: {exc}"
            ) from exc
        if not isinstance(raw, dict):
            raise StateCorruptionError("state root must be an object")

        raw_records: object
        raw_telegram_dbus_services: object = {}
        # v0.1 is defined by the absence of an explicit schema marker. Do not
        # infer a version from arbitrary desktop IDs at the document root.
        migrated = "schema_version" not in raw
        if migrated:
            raw_records = raw
        else:
            schema_version = raw.get("schema_version")
            if not isinstance(schema_version, int):
                raise StateCorruptionError("schema_version must be an integer")
            if schema_version > STATE_SCHEMA_VERSION:
                raise UnsupportedStateVersionError(
                    f"state schema {schema_version} is newer than supported "
                    f"schema {STATE_SCHEMA_VERSION}"
                )
            if schema_version < 1:
                raise StateCorruptionError("schema_version must be positive")
            raw_records = raw.get("records")
            raw_telegram_dbus_services = raw.get("telegram_dbus_services", {})
        if not isinstance(raw_records, dict):
            raise StateCorruptionError("records must be an object")
        if not isinstance(raw_telegram_dbus_services, dict):
            raise StateCorruptionError("telegram_dbus_services must be an object")

        records: dict[str, OverrideRecord] = {}
        for desktop_id, raw_record in raw_records.items():
            if not isinstance(desktop_id, str) or not isinstance(raw_record, dict):
                raise StateCorruptionError("each record must be a keyed object")
            records[desktop_id] = OverrideRecord.from_mapping(desktop_id, raw_record)

        telegram_dbus_services: dict[str, TelegramDBusServiceRecord] = {}
        for service_name, raw_service in raw_telegram_dbus_services.items():
            if not isinstance(service_name, str) or not isinstance(raw_service, Mapping):
                raise StateCorruptionError("each Telegram D-Bus service must be a keyed object")
            telegram_dbus_services[service_name] = TelegramDBusServiceRecord.from_mapping(
                service_name, raw_service
            )
        _validate_telegram_dbus_service_owners(records, telegram_dbus_services)
        return LoadedState(records, telegram_dbus_services, migrated)

    def serialize(
        self,
        records: Mapping[str, OverrideRecord],
        *,
        telegram_dbus_services: Mapping[str, TelegramDBusServiceRecord],
    ) -> bytes:
        _validate_telegram_dbus_service_owners(records, telegram_dbus_services)
        document = {
            "schema_version": STATE_SCHEMA_VERSION,
            "updated_at": utc_now(),
            "records": {
                desktop_id: records[desktop_id].to_mapping()
                for desktop_id in sorted(records)
            },
            "telegram_dbus_services": {
                service_name: telegram_dbus_services[service_name].to_mapping()
                for service_name in sorted(telegram_dbus_services)
            },
        }
        return (json.dumps(document, indent=2, sort_keys=True) + "\n").encode()

    def save(
        self,
        records: Mapping[str, OverrideRecord],
        *,
        telegram_dbus_services: Mapping[str, TelegramDBusServiceRecord],
    ) -> None:
        atomic_write(
            self.state_file,
            self.serialize(
                records,
                telegram_dbus_services=telegram_dbus_services,
            ),
            0o600,
        )

    def quarantine_corrupt_state(self) -> Path:
        if not self.state_file.exists():
            raise FileNotFoundError(self.state_file)
        timestamp = datetime.now(UTC).strftime("%Y%m%dT%H%M%SZ")
        destination = self.state_file.with_name(f"state.corrupt-{timestamp}.json")
        os.replace(self.state_file, destination)
        fsync_directory(self.state_file.parent)
        return destination
