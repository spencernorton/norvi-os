"""Versioned, headless health contract for Telegram's shared launch resources."""
from __future__ import annotations

from dataclasses import dataclass
from enum import StrEnum
from typing import Any

TELEGRAM_RESOURCE_CONTRACT_VERSION = 1


class TelegramResourceKind(StrEnum):
    DBUS_SERVICE = "dbus_service"
    AUTOSTART = "autostart"
    SIBLINGS = "siblings"


class TelegramResourceStatus(StrEnum):
    HEALTHY = "healthy"
    UNHEALTHY = "unhealthy"
    UNKNOWN = "unknown"
    ABSENT = "absent"


class TelegramGuardState(StrEnum):
    GUARDED = "guarded"
    UNGUARDED = "unguarded"
    UNKNOWN = "unknown"
    ABSENT = "absent"


class TelegramAutostartState(StrEnum):
    CLEAR = "clear"
    BYPASS = "bypass"
    UNKNOWN = "unknown"


class TelegramSiblingState(StrEnum):
    ALL_GUARDED = "all_guarded"
    UNGUARDED = "unguarded"
    UNKNOWN = "unknown"


class TelegramReasonCode(StrEnum):
    DBUS_GUARDED = "dbus_guarded"
    DBUS_EXTERNAL_EDIT = "dbus_external_edit"
    DBUS_ABSENT = "dbus_absent"
    DBUS_UNTRACKED = "dbus_untracked"
    DBUS_UNGUARDED = "dbus_unguarded"
    DBUS_UNKNOWN = "dbus_unknown"
    AUTOSTART_CLEAR = "autostart_clear"
    AUTOSTART_BYPASS = "autostart_bypass"
    AUTOSTART_UNKNOWN = "autostart_unknown"
    SIBLINGS_ALL_GUARDED = "siblings_all_guarded"
    SIBLINGS_UNGUARDED = "siblings_unguarded"
    SIBLINGS_UNKNOWN = "siblings_unknown"
    MEMBER_GUARDED = "member_guarded"
    MEMBER_UNGUARDED = "member_unguarded"
    MEMBER_ABSENT = "member_absent"


@dataclass(frozen=True)
class TelegramDBusServiceHealth:
    identity: str | None
    provider_path: str | None
    guard_state: TelegramGuardState
    owners: tuple[str, ...]
    status: TelegramResourceStatus
    reason_code: TelegramReasonCode
    message: str
    applied_hash_matches: bool | None
    externally_edited: bool | None

    def to_mapping(self) -> dict[str, Any]:
        return {
            "resource_type": TelegramResourceKind.DBUS_SERVICE.value,
            "identity": self.identity,
            "provider_path": self.provider_path,
            "guard_state": self.guard_state.value,
            "owners": list(sorted(self.owners)),
            "status": self.status.value,
            "reason_code": self.reason_code.value,
            "message": self.message,
            "applied_hash_matches": self.applied_hash_matches,
            "externally_edited": self.externally_edited,
        }


@dataclass(frozen=True)
class TelegramAutostartHealth:
    state: TelegramAutostartState
    paths: tuple[str, ...]
    status: TelegramResourceStatus
    reason_code: TelegramReasonCode
    message: str

    def to_mapping(self) -> dict[str, Any]:
        return {
            "resource_type": TelegramResourceKind.AUTOSTART.value,
            "state": self.state.value,
            "paths": list(sorted(self.paths)),
            "status": self.status.value,
            "reason_code": self.reason_code.value,
            "message": self.message,
        }


@dataclass(frozen=True)
class TelegramSiblingMemberHealth:
    desktop_id: str
    provider_path: str | None
    guard_state: TelegramGuardState
    owner: bool
    status: TelegramResourceStatus
    reason_code: TelegramReasonCode

    def to_mapping(self) -> dict[str, Any]:
        return {
            "desktop_id": self.desktop_id,
            "provider_path": self.provider_path,
            "guard_state": self.guard_state.value,
            "owner": self.owner,
            "status": self.status.value,
            "reason_code": self.reason_code.value,
        }


@dataclass(frozen=True)
class TelegramSiblingHealth:
    state: TelegramSiblingState
    members: tuple[TelegramSiblingMemberHealth, ...]
    status: TelegramResourceStatus
    reason_code: TelegramReasonCode
    message: str

    def to_mapping(self) -> dict[str, Any]:
        return {
            "resource_type": TelegramResourceKind.SIBLINGS.value,
            "state": self.state.value,
            "members": [
                member.to_mapping()
                for member in sorted(self.members, key=lambda item: item.desktop_id)
            ],
            "status": self.status.value,
            "reason_code": self.reason_code.value,
            "message": self.message,
        }


@dataclass(frozen=True)
class TelegramResourcesHealth:
    managed: bool | None
    status: TelegramResourceStatus
    dbus_services: tuple[TelegramDBusServiceHealth, ...]
    autostart: TelegramAutostartHealth
    siblings: TelegramSiblingHealth
    contract_version: int = TELEGRAM_RESOURCE_CONTRACT_VERSION

    @property
    def blocks_managed_health(self) -> bool:
        return self.managed is not False and self.status in {
            TelegramResourceStatus.UNHEALTHY,
            TelegramResourceStatus.UNKNOWN,
        }

    def to_mapping(self) -> dict[str, Any]:
        return {
            "contract_version": self.contract_version,
            "managed": self.managed,
            "status": self.status.value,
            "dbus_services": [
                service.to_mapping()
                for service in sorted(
                    self.dbus_services,
                    key=lambda item: (item.identity or "", item.provider_path or ""),
                )
            ],
            "autostart": self.autostart.to_mapping(),
            "siblings": self.siblings.to_mapping(),
        }


def aggregate_telegram_resource_status(
    statuses: tuple[TelegramResourceStatus, ...],
) -> TelegramResourceStatus:
    if TelegramResourceStatus.UNKNOWN in statuses:
        return TelegramResourceStatus.UNKNOWN
    if TelegramResourceStatus.UNHEALTHY in statuses:
        return TelegramResourceStatus.UNHEALTHY
    return TelegramResourceStatus.HEALTHY


def unavailable_telegram_resources(message: str) -> TelegramResourcesHealth:
    """Return a stable unknown contract when persistent state cannot be loaded."""

    return TelegramResourcesHealth(
        managed=None,
        status=TelegramResourceStatus.UNKNOWN,
        dbus_services=(
            TelegramDBusServiceHealth(
                identity=None,
                provider_path=None,
                guard_state=TelegramGuardState.UNKNOWN,
                owners=(),
                status=TelegramResourceStatus.UNKNOWN,
                reason_code=TelegramReasonCode.DBUS_UNKNOWN,
                message=message,
                applied_hash_matches=None,
                externally_edited=None,
            ),
        ),
        autostart=TelegramAutostartHealth(
            state=TelegramAutostartState.UNKNOWN,
            paths=(),
            status=TelegramResourceStatus.UNKNOWN,
            reason_code=TelegramReasonCode.AUTOSTART_UNKNOWN,
            message=message,
        ),
        siblings=TelegramSiblingHealth(
            state=TelegramSiblingState.UNKNOWN,
            members=(),
            status=TelegramResourceStatus.UNKNOWN,
            reason_code=TelegramReasonCode.SIBLINGS_UNKNOWN,
            message=message,
        ),
    )


__all__ = [
    "TELEGRAM_RESOURCE_CONTRACT_VERSION",
    "TelegramAutostartHealth",
    "TelegramAutostartState",
    "TelegramDBusServiceHealth",
    "TelegramGuardState",
    "TelegramReasonCode",
    "TelegramResourceKind",
    "TelegramResourceStatus",
    "TelegramResourcesHealth",
    "TelegramSiblingHealth",
    "TelegramSiblingMemberHealth",
    "TelegramSiblingState",
    "aggregate_telegram_resource_status",
    "unavailable_telegram_resources",
]
