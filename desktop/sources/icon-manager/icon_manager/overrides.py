"""Transactional application icon overrides and reconciliation."""

from __future__ import annotations

import ctypes
import errno
import hashlib
import os
import platform
import re
import stat
import subprocess
import tempfile
from collections.abc import Callable, Iterable, Sequence
from contextlib import suppress
from dataclasses import dataclass, replace
from enum import StrEnum
from pathlib import Path

from .desktop_document import desktop_entry_value, set_desktop_entry_value
from .entries import (
    ApplicationDirectory,
    Entry,
    application_directories,
    find_system_original,
    launcher_body_without_icon,
    launcher_body_without_icon_bytes,
    read_launcher_source,
    scan_all,
    user_applications_dir,
    xdg_config_home,
    xdg_data_home,
)
from .history import read_prior_artwork, retain_prior_artwork
from .images import ImageValidationError, PreparedImage, prepare_image
from .launcher_policies import (
    TELEGRAM_POLICY_ID,
    LauncherPolicyError,
    PolicyOffer,
    apply_policy,
    apply_telegram_dbus_service_policy,
    detect_policy,
    is_telegram_dbus_service_name,
    policy_is_applied,
    remove_policy,
    remove_telegram_dbus_service_policy,
    telegram_dbus_service_identity,
    telegram_dbus_service_legacy_compatible_edit,
    telegram_dbus_service_policy_is_applied,
)
from .safe_files import read_regular_file_no_follow
from .state import (
    LoadedState,
    OverrideRecord,
    StateError,
    StateStore,
    TelegramDBusServiceRecord,
    atomic_write,
    durable_unlink,
    fsync_directory,
    utc_now,
)
from .telegram_health import (
    TelegramAutostartHealth,
    TelegramAutostartState,
    TelegramDBusServiceHealth,
    TelegramGuardState,
    TelegramReasonCode,
    TelegramResourcesHealth,
    TelegramResourceStatus,
    TelegramSiblingHealth,
    TelegramSiblingMemberHealth,
    TelegramSiblingState,
    aggregate_telegram_resource_status,
)
from .telegram_inspection import (
    TelegramInspectionError,
    discover_effective_telegram_launchers,
    find_telegram_autostart_bypass,
    list_telegram_autostart_bypasses,
)


class TransactionError(StateError):
    pass


class ExternallyEditedShadowError(TransactionError):
    """Unattended repair refused a created shadow changed since apply."""


class PreconditionError(TransactionError):
    """A client's reviewed state/launcher snapshot is no longer current."""


@dataclass(frozen=True)
class MutationPrecondition:
    state_sha256: str | None
    target_sha256: str | None
    source_sha256: str | None = None


_DBUS_COMPILED_SERVICE_DIR = Path("/usr/share/dbus-1/services")


class ReconciliationStatus(StrEnum):
    ACTIVE = "active"
    DRIFTED = "drifted"
    MISSING = "missing"
    ORPHANED = "orphaned"


@dataclass(frozen=True)
class ReconciliationItem:
    desktop_id: str
    status: ReconciliationStatus
    reason: str
    record: OverrideRecord
    entry: Entry | None
    externally_edited: bool = False
    launcher_path_safe: bool = True


@dataclass(frozen=True)
class ResetResult:
    changed: bool
    preserved_external_edits: bool = False


FaultHook = Callable[[str], None]


def sha256_bytes(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


def sha256_file(path: Path) -> str:
    digest = hashlib.sha256()
    with path.open("rb") as stream:
        for chunk in iter(lambda: stream.read(1024 * 1024), b""):
            digest.update(chunk)
    return digest.hexdigest()


def _read_dbus_service_no_follow(path: Path) -> tuple[bytes, int]:
    """Read one bounded regular activation file without following its final link."""

    return read_regular_file_no_follow(
        path,
        label="D-Bus activation service",
    )


_RENAMEAT2_SYSCALL = {"x86_64": 316, "aarch64": 276}.get(platform.machine())
_RENAME_NOREPLACE = 1
_RENAME_EXCHANGE = 2
_AT_FDCWD = -100


def _renameat2(source: Path, destination: Path, flags: int) -> None:
    if _RENAMEAT2_SYSCALL is None:
        raise OSError(errno.ENOSYS, "renameat2 is unavailable on this platform")
    libc = ctypes.CDLL(None, use_errno=True)
    result = libc.syscall(
        _RENAMEAT2_SYSCALL,
        _AT_FDCWD,
        os.fsencode(source),
        _AT_FDCWD,
        os.fsencode(destination),
        flags,
    )
    if result != 0:
        error = ctypes.get_errno()
        raise OSError(error, os.strerror(error))


class _RetirementError(OSError):
    """A verified inode was retired but its cleanup failed."""


class _GuardedReplacementError(OSError):
    """A guarded replacement took effect before a later step failed.

    Distinguishes errors where the target was actually exchanged (the
    transaction must roll it back) from refusals where nothing changed.
    When an exchange-back also failed, ``recovery_path`` holds the
    displaced external content and rollback restores *it* to the target
    instead of the older transaction snapshot.
    """

    def __init__(self, *args: object, recovery_path: Path | None = None) -> None:
        super().__init__(*args)
        self.recovery_path = recovery_path


def _regular_file_sha256(path: Path, max_bytes: int = 1024 * 1024) -> str | None:
    """Hash a regular file without following links; None for anything else."""

    try:
        data, _mode = read_regular_file_no_follow(path, label="guarded target", max_bytes=max_bytes)
    except (OSError, ValueError):
        return None
    return sha256_bytes(data)


def _target_snapshot(path: Path) -> bytes | None:
    """Read one bounded, regular target; only an absent path means no data."""

    try:
        data, _mode = read_regular_file_no_follow(path, label="launcher target")
    except FileNotFoundError:
        return None
    except OSError as exc:
        raise TransactionError(f"cannot safely read launcher target: {exc}") from exc
    return data


def _verified_file(path: Path, max_bytes: int = 1024 * 1024) -> tuple[tuple[int, int], str] | None:
    """Return (device/inode identity, sha256) for one regular file.

    Both values come from a single no-follow descriptor, so they always
    describe the same inode even if the pathname is being raced.
    """

    try:
        descriptor = os.open(
            path, os.O_RDONLY | os.O_NOFOLLOW | os.O_CLOEXEC | os.O_NONBLOCK
        )
    except OSError:
        return None
    try:
        info = os.fstat(descriptor)
        if not stat.S_ISREG(info.st_mode) or info.st_size > max_bytes:
            return None
        digest = hashlib.sha256()
        total = 0
        while chunk := os.read(descriptor, 65536):
            total += len(chunk)
            if total > max_bytes:
                return None
            digest.update(chunk)
        return (info.st_dev, info.st_ino), digest.hexdigest()
    except OSError:
        return None
    finally:
        os.close(descriptor)


def _retire_verified(
    path: Path, identity: tuple[int, int], expected_sha256: str | None = None,
    max_bytes: int = 1024 * 1024,
) -> bool:
    """Remove ``path`` iff it is the verified inode, via a private dir.

    POSIX has no conditional unlink, so a verified object is never
    deleted at its meaningful pathname: it is renamed into a private
    per-call directory (mode 0700, unpredictable name), identity-checked
    there, and only then unlinked — concurrent editors racing the
    original pathname cannot reach into the retirement directory. A
    foreign object caught by the rename is moved back; if that fails it
    stays in the retirement directory rather than being lost. Returns
    True only when the verified inode was retired.
    """

    try:
        retirement_dir = Path(
            tempfile.mkdtemp(prefix=f".{path.name}.retire-", dir=path.parent)
        )
    except OSError:
        return False
    retired = retirement_dir / "item"
    try:
        _renameat2(path, retired, _RENAME_NOREPLACE)
        moved = os.lstat(retired)
    except OSError:
        with suppress(OSError):
            retirement_dir.rmdir()
        return False
    if (
        (moved.st_dev, moved.st_ino) == identity
        and (
            expected_sha256 is None
            or _regular_file_sha256(retired, max_bytes) == expected_sha256
        )
    ):
        try:
            retired.unlink()
        except OSError as exc:
            raise _RetirementError(
                f"retired content at {retired} could not be deleted: {exc}"
            ) from exc
        try:
            retirement_dir.rmdir()
        except OSError as exc:
            raise _RetirementError(
                f"retirement directory {retirement_dir} could not be "
                f"removed (retired content was deleted): {exc}"
            ) from exc
        return True
    with suppress(OSError):
        _renameat2(retired, path, _RENAME_NOREPLACE)
        retirement_dir.rmdir()
    return False


def _guarded_remove(
    path: Path, expected_sha256: str, max_bytes: int = 1024 * 1024,
    *, require_present: bool = False,
) -> None:
    """Remove ``path`` only if it still holds the transaction's own bytes.

    Atomic counterpart of :func:`_guarded_atomic_write` for rollback of a
    file the transaction created: exchange the target with an empty stage,
    verify the displaced object is the expected regular file, and only
    then drop it; anything else is exchanged back and refused.
    Explicit reviewed deletions also require the target to remain present;
    rollback cleanup keeps absence idempotent.
    """

    from .state import fsync_directory

    if not os.path.lexists(path):
        if require_present:
            raise ExternallyEditedShadowError(
                f"{path} disappeared after review; refusing to report a guarded removal"
            )
        return
    descriptor, temporary_name = tempfile.mkstemp(
        prefix=f".{path.name}.", suffix=".tmp", dir=path.parent
    )
    temporary = Path(temporary_name)
    keep_temporary = False
    try:
        stage_stat = os.fstat(descriptor)
        os.close(descriptor)
        stage_identity = (stage_stat.st_dev, stage_stat.st_ino)
        try:
            _renameat2(temporary, path, _RENAME_EXCHANGE)
            keep_temporary = True
        except OSError as exc:
            if exc.errno == errno.ENOENT and require_present:
                raise ExternallyEditedShadowError(
                    f"{path} disappeared before atomic removal; refresh its status"
                ) from exc
            if exc.errno in {errno.ENOSYS, errno.EINVAL}:
                raise ExternallyEditedShadowError(
                    f"{path}: atomic exchange is unavailable on this "
                    "filesystem; refusing a non-atomic guarded removal"
                ) from exc
            raise
        verified = _verified_file(temporary, max_bytes)
        displaced_retired = False
        if verified is not None and verified[1] == expected_sha256:
            try:
                displaced_retired = _retire_verified(
                    temporary, verified[0], expected_sha256, max_bytes
                )
            except _RetirementError as exc:
                keep_temporary = True
                raise _GuardedReplacementError(
                    f"{path} removal retirement cleanup failed: {exc}"
                ) from exc
        if displaced_retired:
            keep_temporary = True
            # The exchange left the empty staging file at the target;
            # retire it by identity so a replacement landing after the
            # exchange survives instead of being deleted by pathname.
            try:
                stage_retired = _retire_verified(path, stage_identity, sha256_bytes(b""))
            except _RetirementError as exc:
                raise _GuardedReplacementError(
                    f"{path} was removed but retirement cleanup "
                    f"failed: {exc}"
                ) from exc
            if stage_retired:
                fsync_directory(path.parent)
                return
            if os.path.lexists(path):
                raise ExternallyEditedShadowError(
                    f"{path} was replaced during guarded removal; "
                    "preserving the replacement"
                )
            raise _GuardedReplacementError(
                f"{path} was replaced during guarded removal and the "
                "replacement could not be restored to its pathname; "
                "it is preserved in a .retire- directory alongside it"
            )
        try:
            _renameat2(temporary, path, _RENAME_EXCHANGE)
        except OSError as exchange_error:
            recovery = _preserve_displaced(temporary, path)
            raise _GuardedReplacementError(
                f"{path} changed after this transaction wrote it and "
                f"could not be restored; displaced content preserved "
                f"at {recovery}",
                recovery_path=recovery,
            ) from exchange_error
        # Exchange-back may itself displace a newer edit. Retain everything
        # captured on a refused operation; it is no longer safe to treat this
        # pathname as our disposable empty stage.
        recovery = _preserve_displaced(temporary, path)
        raise ExternallyEditedShadowError(
            f"{path} changed after this transaction wrote it; "
            f"preserving it instead of removing it; additional exchanged "
            f"content preserved at {recovery}"
        )
    finally:
        if not keep_temporary:
            with suppress(OSError):
                temporary.unlink(missing_ok=True)


def _preserve_displaced(temporary: Path, path: Path) -> Path:
    """Move displaced content to a collision-free recovery path.

    On any failure the temporary file itself is the preservation location:
    it is never unlinked by the caller on this path.
    """

    try:
        descriptor, recovery_name = tempfile.mkstemp(
            prefix=f".{path.name}.displaced-", dir=path.parent
        )
        os.close(descriptor)
        recovery = Path(recovery_name)
        os.replace(temporary, recovery)
        return recovery
    except OSError:
        return temporary


def _guarded_atomic_write(
    path: Path, data: bytes, mode: int, expected_sha256: str,
    max_bytes: int = 1024 * 1024,
) -> None:
    """Replace path only if its current content is the approved snapshot.

    Validation and replacement are made indivisible with
    renameat2(RENAME_EXCHANGE): the staged new file is exchanged with
    the target, the displaced content is hashed, and on mismatch the pair
    is exchanged back before refusing.  Where atomic exchange is
    unavailable this fails closed: a check followed by a separate replace
    cannot provide compare-and-swap semantics.
    """

    from .state import fsync_directory

    path.parent.mkdir(parents=True, exist_ok=True)
    descriptor, temporary_name = tempfile.mkstemp(
        prefix=f".{path.name}.", suffix=".tmp", dir=path.parent
    )
    temporary = Path(temporary_name)
    keep_temporary = False
    try:
        os.fchmod(descriptor, mode)
        with os.fdopen(descriptor, "wb", closefd=True) as stream:
            stream.write(data)
            stream.flush()
            os.fsync(stream.fileno())
        try:
            if expected_sha256 == "":
                _renameat2(temporary, path, _RENAME_NOREPLACE)
            else:
                _renameat2(temporary, path, _RENAME_EXCHANGE)
                keep_temporary = True
                # The displaced object could be a symlink someone swapped in
                # for the regular file: verify it through one no-follow
                # descriptor, so only an actual regular file with approved
                # bytes matches, and identity/hash name the same inode.
                verified = _verified_file(temporary, max_bytes)
                displaced_matches = (
                    verified is not None and verified[1] == expected_sha256
                )
                if not displaced_matches:
                    try:
                        _renameat2(temporary, path, _RENAME_EXCHANGE)
                    except OSError as exchange_error:
                        recovery = _preserve_displaced(temporary, path)
                        raise _GuardedReplacementError(
                            f"{path} changed after validation and could "
                            f"not be restored; displaced content "
                            f"preserved at {recovery}",
                            recovery_path=recovery,
                        ) from exchange_error
                    # Another editor can replace the target before this
                    # exchange-back. Preserve its displaced object rather
                    # than unconditionally unlinking the former stage.
                    recovery = _preserve_displaced(temporary, path)
                    raise ExternallyEditedShadowError(
                        f"{path} changed after validation; "
                        f"refusing to replace it; additional exchanged "
                        f"content preserved at {recovery}"
                    )
                assert verified is not None
                keep_temporary = True
                try:
                    retired = _retire_verified(temporary, verified[0], expected_sha256, max_bytes)
                except _RetirementError as exc:
                    raise _GuardedReplacementError(
                        f"{path} was replaced but retirement cleanup "
                        f"failed: {exc}"
                    ) from exc
                if not retired:
                    raise _GuardedReplacementError(
                        f"{path} was replaced but the displaced copy "
                        f"could not be retired intact; preserved at {temporary}",
                        recovery_path=temporary if os.path.lexists(temporary) else None,
                    )
        except FileExistsError as exc:
            raise ExternallyEditedShadowError(
                f"{path} appeared after validation; refusing to replace it"
            ) from exc
        except _GuardedReplacementError:
            raise
        except ExternallyEditedShadowError:
            raise
        except OSError as exc:
            if exc.errno in {errno.ENOSYS, errno.EINVAL}:
                raise ExternallyEditedShadowError(
                    f"{path}: atomic exchange is unavailable on this "
                    "filesystem; refusing a non-atomic guarded replacement"
                ) from exc
            raise
        try:
            fsync_directory(path.parent)
        except OSError as exc:
            raise _GuardedReplacementError(
                f"{path} was replaced but its directory could not be "
                f"synced: {exc}"
            ) from exc
    finally:
        # Cleanup must never mask the outcome above: an error here would
        # otherwise replace a _GuardedReplacementError with a plain
        # OSError and the transaction would skip rolling back the write.
        if not keep_temporary:
            with suppress(OSError):
                temporary.unlink(missing_ok=True)


@dataclass(frozen=True)
class _Mutation:
    path: Path
    data: bytes | None
    mode: int
    stage: str
    # When set, the transaction refuses to replace a file whose current
    # bytes no longer hash to this value ("" requires the path be absent),
    # so an edit landing between validation and write cannot be adopted.
    expected_sha256: str | None = None
    max_bytes: int = 1024 * 1024
    # Reviewed user deletions must distinguish an external removal from ours;
    # rollback cleanup retains its existing absent-target idempotency.
    require_present: bool = False


@dataclass(frozen=True)
class _DBusServiceProvider:
    service_name: str
    path: Path
    data: bytes
    mode: int


class OverrideManager:
    def __init__(
        self,
        *,
        data_dir: Path | None = None,
        user_applications: Path | None = None,
        application_dirs: Sequence[ApplicationDirectory] | None = None,
        autostart_dir: Path | None = None,
        dbus_service_dir: Path | None = None,
        dbus_service_search_dirs: Sequence[Path] | None = None,
        fault_hook: FaultHook | None = None,
    ):
        self.store = StateStore(data_dir or xdg_data_home() / "icon-manager")
        self.user_applications = user_applications or user_applications_dir()
        self.application_dirs = application_dirs
        self.autostart_dir = autostart_dir or xdg_config_home() / "autostart"
        self.dbus_service_dir = (
            dbus_service_dir or xdg_data_home() / "dbus-1/services"
        )
        if dbus_service_search_dirs is None:
            search_dirs: list[Path] = []
            runtime = os.environ.get("XDG_RUNTIME_DIR")
            if runtime:
                search_dirs.append(Path(runtime) / "dbus-1/services")
            search_dirs.append(self.dbus_service_dir)
            raw_system_data_dirs = (
                os.environ.get("XDG_DATA_DIRS")
                or "/usr/local/share:/usr/share"
            )
            for raw in raw_system_data_dirs.split(":"):
                if raw:
                    search_dirs.append(Path(raw) / "dbus-1/services")
            # dbus-daemon appends its compiled ${datadir} service directory
            # even when a nonempty XDG_DATA_DIRS omits it. Icon Manager targets
            # Ubuntu, whose dbus-daemon uses /usr/share as that datadir.
            search_dirs.append(_DBUS_COMPILED_SERVICE_DIR)
        else:
            search_dirs = list(dbus_service_search_dirs)
        self.dbus_service_search_dirs = tuple(dict.fromkeys(search_dirs))
        self.fault_hook = fault_hook
        self.last_warnings: list[str] = []
        self.last_commit_state_sha256: str | None = None

    def _fault(self, stage: str) -> None:
        if self.fault_hook is not None:
            self.fault_hook(stage)

    def _run_transaction(self, mutations: Iterable[_Mutation]) -> None:
        ordered = list(mutations)
        snapshots: dict[Path, tuple[bytes | None, int]] = {}
        limits = {mutation.path: mutation.max_bytes for mutation in ordered}
        for mutation in ordered:
            if mutation.path in snapshots:
                continue
            if (
                mutation.expected_sha256 is not None
                and mutation.stage != "after_dbus_service"
            ):
                # Guarded targets are snapshotted without following links,
                # so a symlink raced in after validation is a refusal,
                # never a read of whatever it points at.
                try:
                    snapshots[mutation.path] = read_regular_file_no_follow(
                        mutation.path, label="guarded launcher", max_bytes=mutation.max_bytes
                    )
                except FileNotFoundError:
                    snapshots[mutation.path] = (None, mutation.mode)
                except (OSError, ValueError) as exc:
                    raise ExternallyEditedShadowError(
                        f"{mutation.path} is not a plain regular file; "
                        "refusing a guarded replacement"
                    ) from exc
                continue
            if mutation.stage == "after_dbus_service":
                try:
                    snapshots[mutation.path] = _read_dbus_service_no_follow(
                        mutation.path
                    )
                except FileNotFoundError:
                    snapshots[mutation.path] = (None, mutation.mode)
            elif mutation.path.exists():
                snapshots[mutation.path] = (
                    mutation.path.read_bytes(),
                    mutation.path.stat().st_mode & 0o777,
                )
            else:
                snapshots[mutation.path] = (None, mutation.mode)
        completed: list[Path] = []
        guarded_written: dict[Path, bytes] = {}
        guarded_deleted: set[Path] = set()
        displaced_recovery: dict[Path, Path] = {}
        try:
            for mutation in ordered:
                if mutation.data is None and mutation.expected_sha256 is not None:
                    try:
                        _guarded_remove(
                            mutation.path, mutation.expected_sha256, mutation.max_bytes,
                            require_present=mutation.require_present,
                        )
                    except _GuardedReplacementError:
                        completed.append(mutation.path)
                        guarded_deleted.add(mutation.path)
                        raise
                    completed.append(mutation.path)
                    guarded_deleted.add(mutation.path)
                elif mutation.data is not None and mutation.expected_sha256 is not None:
                    # A refused compare-and-swap changed nothing, so this
                    # path must stay out of generic rollback: rolling back
                    # would overwrite the concurrent edit the guard just
                    # preserved with the pre-transaction snapshot.  Only a
                    # replacement that demonstrably took effect joins it.
                    try:
                        _guarded_atomic_write(
                            mutation.path,
                            mutation.data,
                            mutation.mode,
                            mutation.expected_sha256,
                            mutation.max_bytes,
                        )
                    except _GuardedReplacementError as guarded_exc:
                        completed.append(mutation.path)
                        guarded_written[mutation.path] = mutation.data
                        if guarded_exc.recovery_path is not None:
                            displaced_recovery[mutation.path] = (
                                guarded_exc.recovery_path
                            )
                        raise
                    completed.append(mutation.path)
                    guarded_written[mutation.path] = mutation.data
                else:
                    # Mark the path before the operation. Both replace and
                    # unlink may have changed it even if a subsequent
                    # directory fsync raises, so rollback must include it.
                    completed.append(mutation.path)
                    if mutation.data is None:
                        durable_unlink(mutation.path)
                    else:
                        atomic_write(
                            mutation.path, mutation.data, mutation.mode
                        )
                self._fault(mutation.stage)
        except BaseException as exc:
            rollback_errors: list[str] = []
            for path in reversed(list(dict.fromkeys(completed))):
                original, mode = snapshots[path]
                try:
                    recovery = displaced_recovery.get(path)
                    if recovery is not None:
                        # Put the displaced content back only while the
                        # target still holds exactly what this transaction
                        # wrote; a still-newer edit wins and both copies
                        # are preserved for manual recovery.
                        written_bytes = guarded_written.get(path)
                        if recovery.is_symlink():
                            # Exchange the link back atomically and verify
                            # the displaced object is what we wrote; a
                            # newer edit is exchanged back and preserved.
                            _renameat2(recovery, path, _RENAME_EXCHANGE)
                            if written_bytes is not None and (
                                _regular_file_sha256(recovery)
                                == sha256_bytes(written_bytes)
                            ):
                                recovery.unlink(missing_ok=True)
                                fsync_directory(path.parent)
                            else:
                                _renameat2(
                                    recovery, path, _RENAME_EXCHANGE
                                )
                                rollback_errors.append(
                                    f"{path}: changed after displaced "
                                    f"content was preserved at {recovery}; "
                                    "both copies kept"
                                )
                        else:
                            recovery_bytes, _recovery_mode = (
                                read_regular_file_no_follow(
                                    recovery, label="displaced launcher"
                                )
                            )
                            _guarded_atomic_write(
                                path,
                                recovery_bytes,
                                mode,
                                (
                                    sha256_bytes(written_bytes)
                                    if written_bytes is not None
                                    else ""
                                ),
                                limits[path],
                            )
                            recovery.unlink(missing_ok=True)
                        continue
                    if path in guarded_deleted:
                        if original is not None:
                            _guarded_atomic_write(path, original, mode, "", limits[path])
                        continue
                    written = guarded_written.get(path)
                    if written is None:
                        if original is None:
                            durable_unlink(path)
                        else:
                            atomic_write(path, original, mode)
                    elif original is None:
                        # Atomically remove only the file this transaction
                        # wrote; concurrent content of any kind (including
                        # a dangling symlink) is preserved and reported.
                        _guarded_remove(path, sha256_bytes(written), limits[path])
                    else:
                        _guarded_atomic_write(
                            path,
                            original,
                            mode,
                            sha256_bytes(written),
                            limits[path],
                        )
                except ExternallyEditedShadowError as rollback_exc:
                    rollback_errors.append(
                        f"{path}: changed after this transaction wrote "
                        f"it; preserved instead of rolled back: {rollback_exc}"
                    )
                except OSError as rollback_exc:
                    rollback_errors.append(f"{path}: {rollback_exc}")
            if rollback_errors:
                detail = (
                    f"transaction failed and rollback was incomplete: {exc}"
                    "; rollback errors: "
                    + "; ".join(rollback_errors)
                )
            else:
                detail = f"transaction failed and was rolled back: {exc}"
            if any(
                mutation.stage == "after_dbus_service"
                and mutation.path in completed
                for mutation in ordered
            ):
                # The session bus may have observed the intermediate file.
                # Reload after rollback so its activation cache matches disk.
                self._reload_user_dbus_config()
            if isinstance(exc, ExternallyEditedShadowError):
                raise ExternallyEditedShadowError(detail) from exc
            raise TransactionError(detail) from exc

        for mutation in ordered:
            if mutation.path == self.store.state_file and mutation.data is not None:
                self.last_commit_state_sha256 = sha256_bytes(mutation.data)

    def _assert_reviewed(
        self, precondition: MutationPrecondition | None, target: Path, *, check_target: bool = True
    ) -> None:
        if precondition is None:
            return
        if _regular_file_sha256(self.store.state_file) != precondition.state_sha256:
            raise PreconditionError("application state changed since review")
        if check_target:
            current = _target_snapshot(target)
            if (
                sha256_bytes(current) if current is not None else None
            ) != precondition.target_sha256:
                raise PreconditionError("launcher changed since review")

    def ensure_migrated(self) -> bool:
        """Rewrite valid v0.1 top-level state into the versioned schema."""

        with self.store.locked():
            loaded = self.store.load()
            if not loaded.migrated:
                return False
            original = self.store.state_file.read_bytes()
            if self.store.v01_backup_file.exists():
                if self.store.v01_backup_file.read_bytes() != original:
                    raise TransactionError(
                        "a different state.v0.1.backup.json already exists; "
                        "refusing to overwrite the only migration backup"
                    )
                mutations = []
            else:
                mutations = [
                    _Mutation(
                        self.store.v01_backup_file,
                        original,
                        0o600,
                        "after_migration_backup",
                    )
                ]
            mutations.append(
                _Mutation(
                    self.store.state_file,
                    self.store.serialize(
                        loaded.records,
                        telegram_dbus_services=loaded.telegram_dbus_services,
                    ),
                    0o600,
                    "after_state",
                )
            )
            self._run_transaction(mutations)
            return True

    def records(self) -> dict[str, OverrideRecord]:
        return self.store.load().records

    def get_record(self, desktop_id: str) -> OverrideRecord | None:
        return self.records().get(desktop_id)

    def is_overridden(self, desktop_id: str) -> bool:
        return desktop_id in self.records()

    def _safe_managed_path(self, path: Path) -> Path:
        icon_root = self.store.icon_store.expanduser().absolute()
        candidate = path.expanduser().absolute()
        try:
            candidate.relative_to(icon_root)
        except ValueError as exc:
            raise StateErrorForPath(
                f"refusing to modify unmanaged icon path {candidate}"
            ) from exc
        if candidate.parent != icon_root:
            raise StateErrorForPath(
                f"refusing nested managed icon path {candidate}"
            )
        if candidate.parent.resolve(strict=False) != icon_root.resolve(strict=False):
            raise StateErrorForPath(
                f"refusing managed icon path through an external symlink: {candidate}"
            )
        if candidate.is_symlink():
            raise StateErrorForPath(f"refusing symlink managed icon path: {candidate}")
        return candidate

    def _safe_target_path(self, path: Path) -> Path:
        """Validate a state-derived launcher path without following it outside XDG."""

        lexical_root = self.user_applications.expanduser().absolute()
        candidate = path.expanduser().absolute()
        try:
            candidate.relative_to(lexical_root)
        except ValueError as exc:
            raise StateErrorForPath(
                f"refusing launcher path outside user applications: {candidate}"
            ) from exc

        resolved_root = lexical_root.resolve(strict=False)
        resolved_parent = candidate.parent.resolve(strict=False)
        try:
            resolved_parent.relative_to(resolved_root)
        except ValueError as exc:
            raise StateErrorForPath(
                f"refusing launcher path through an external symlink: {candidate}"
            ) from exc
        if candidate.is_symlink():
            raise StateErrorForPath(
                f"refusing symlink launcher path: {candidate}"
            )
        return candidate

    def _safe_dbus_service_path(self, service_name: str) -> Path:
        """Return the one Telegram-owned user service path without following links."""

        if not is_telegram_dbus_service_name(service_name):
            raise StateErrorForPath(
                f"refusing invalid Telegram D-Bus service name {service_name!r}"
            )
        root = self.dbus_service_dir.expanduser().absolute()
        if root.is_symlink():
            raise StateErrorForPath(
                f"refusing symlink D-Bus service directory: {root}"
            )
        candidate = root / f"{service_name}.service"
        if candidate.parent.resolve(strict=False) != root.resolve(strict=False):
            raise StateErrorForPath(
                f"refusing D-Bus service path through an external symlink: {candidate}"
            )
        if candidate.is_symlink():
            raise StateErrorForPath(
                f"refusing symlink D-Bus service path: {candidate}"
            )
        return candidate

    def _discover_telegram_dbus_services(
        self,
    ) -> dict[str, _DBusServiceProvider]:
        """Find effective Telegram providers using session-bus directory precedence.

        Icon Manager only mutates Telegram's canonical file in the user's XDG
        data directory. A higher-priority, ambiguously named, or duplicate
        provider is an unguardable activation path and therefore fails closed.
        """

        marker = b"org.telegram.desktop._"
        declared_name_re = re.compile(
            rb"(?m)^[ \t]*Name[ \t]*=[ \t]*"
            rb"(org\.telegram\.desktop\._[0-9a-f]{32})[ \t]*\r?$"
        )
        effective: dict[str, tuple[int, _DBusServiceProvider]] = {}
        for priority, directory in enumerate(self.dbus_service_search_dirs):
            try:
                directory_metadata = directory.lstat()
            except FileNotFoundError:
                continue
            except OSError as exc:
                raise TransactionError(
                    f"cannot inspect D-Bus activation directory {directory}: {exc}"
                ) from exc
            if stat.S_ISLNK(directory_metadata.st_mode):
                raise TransactionError(
                    f"D-Bus activation directory is a symlink: {directory}"
                )
            if not stat.S_ISDIR(directory_metadata.st_mode):
                raise TransactionError(
                    f"D-Bus activation search path is not a directory: {directory}"
                )
            try:
                with os.scandir(directory) as entries:
                    paths = sorted(
                        Path(entry.path)
                        for entry in entries
                        if entry.name.endswith(".service")
                    )
            except OSError as exc:
                raise TransactionError(
                    f"cannot inspect D-Bus activation directory {directory}: {exc}"
                ) from exc
            for path in paths:
                filename_is_telegram = is_telegram_dbus_service_name(path.stem)
                if path.is_symlink():
                    try:
                        resolved = path.resolve(strict=True)
                        data, mode = _read_dbus_service_no_follow(resolved)
                    except (OSError, RuntimeError) as exc:
                        raise TransactionError(
                            "cannot safely classify symlinked D-Bus activation "
                            f"service {path}: {exc}"
                        ) from exc
                else:
                    try:
                        data, mode = _read_dbus_service_no_follow(path)
                    except OSError as exc:
                        # Arbitrary service filenames can declare Telegram's
                        # bus identity. Until their bytes are safely inspected,
                        # they cannot be classified as unrelated.
                        raise TransactionError(
                            "cannot safely inspect D-Bus activation service "
                            f"{path}: {exc}"
                        ) from exc
                if not filename_is_telegram and marker not in data:
                    # Root-owned system service directories commonly contain
                    # unrelated compatibility symlinks. Their bounded target
                    # bytes have ruled out Telegram, and they are never a
                    # mutation target.
                    continue
                hints = {
                    match.decode("ascii")
                    for match in declared_name_re.findall(data)
                }
                if filename_is_telegram:
                    hints.add(path.stem)

                masked_by_higher_priority = bool(hints) and all(
                    name in effective and effective[name][0] < priority
                    for name in hints
                )

                try:
                    service_name = telegram_dbus_service_identity(data)
                except (LauncherPolicyError, ValueError) as exc:
                    if masked_by_higher_priority:
                        continue
                    raise TransactionError(
                        f"Telegram D-Bus activation service is unsafe ({path}): {exc}"
                    ) from exc
                provider = _DBusServiceProvider(
                    service_name,
                    path.absolute(),
                    data,
                    mode,
                )
                selected = effective.get(service_name)
                if selected is not None:
                    selected_priority, _selected_provider = selected
                    if selected_priority < priority:
                        continue
                    # Search directories are de-duplicated, so equal priority
                    # means two files in one directory claim the same name.
                    assert selected_priority == priority
                    raise TransactionError(
                        "multiple D-Bus activation files can provide "
                        f"{service_name}; D-Bus selection would be ambiguous"
                    )
                effective[service_name] = (priority, provider)

        result: dict[str, _DBusServiceProvider] = {}
        for service_name, (_priority, provider) in effective.items():
            expected = self._safe_dbus_service_path(service_name)
            if provider.path != expected:
                raise TransactionError(
                    "Telegram's effective D-Bus activation service is outside its "
                    f"canonical user path: {provider.path}"
                )
            result[service_name] = provider
        return result

    @staticmethod
    def _telegram_policy_is_owned(records: dict[str, OverrideRecord]) -> bool:
        return any(
            record.launcher_policy == TELEGRAM_POLICY_ID
            for record in records.values()
        )

    def _prepare_telegram_dbus_services(
        self,
        records: dict[str, OverrideRecord],
        resources: dict[str, TelegramDBusServiceRecord],
    ) -> tuple[dict[str, TelegramDBusServiceRecord], list[_Mutation]]:
        """Reconcile the one shared activation layer for all protected launchers."""

        mutations: list[_Mutation] = []
        if self._telegram_policy_is_owned(records):
            providers = self._discover_telegram_dbus_services()
            updated: dict[str, TelegramDBusServiceRecord] = {}
            for service_name, provider in providers.items():
                previous = resources.get(service_name)
                prior_edits = (previous.exec_edit,) if previous else ()
                applied = apply_telegram_dbus_service_policy(
                    provider.data,
                    service_name,
                    prior_edits,
                )
                try:
                    exec_edit = telegram_dbus_service_legacy_compatible_edit(
                        applied.edits[0]
                    )
                except LauncherPolicyError:
                    # The live service carries third-party assignments that
                    # schema-v4 state cannot record.  When the file needs no
                    # change, keep the previously recorded edit: it still
                    # loads in a downgrade and its hash mismatch already
                    # reports the external edit truthfully.  A file that
                    # *would* need mutation fails closed instead.
                    if previous is not None and applied.data == provider.data:
                        updated[service_name] = previous
                        continue
                    raise
                updated[service_name] = TelegramDBusServiceRecord(
                    service_name=service_name,
                    applied_sha256=sha256_bytes(applied.data),
                    exec_edit=exec_edit,
                )
                if applied.data != provider.data:
                    mutations.append(
                        _Mutation(
                            provider.path,
                            applied.data,
                            provider.mode,
                            "after_dbus_service",
                        )
                    )
            # A disappeared service has no activation path. Drop stale
            # ownership; a later regenerated raw provider is detected as drift.
            return updated, mutations

        # Only the last Telegram policy owner restores shared service edits.
        for service_name, resource in resources.items():
            path = self._safe_dbus_service_path(service_name)
            try:
                current, mode = _read_dbus_service_no_follow(path)
            except FileNotFoundError:
                continue
            if telegram_dbus_service_identity(current) != service_name:
                raise TransactionError(
                    f"D-Bus activation service identity changed at {path}"
                )
            restored = remove_telegram_dbus_service_policy(
                current,
                (resource.exec_edit,),
            )
            if restored != current:
                mutations.append(
                    _Mutation(
                        path,
                        restored,
                        mode,
                        "after_dbus_service",
                    )
                )
        return {}, mutations

    def _telegram_dbus_bypass_reason(
        self,
        resources: dict[str, TelegramDBusServiceRecord],
    ) -> str | None:
        try:
            providers = self._discover_telegram_dbus_services()
        except (OSError, StateError, LauncherPolicyError, ValueError) as exc:
            return f"Telegram's D-Bus activation service is unsafe: {exc}"
        for service_name, provider in providers.items():
            resource = resources.get(service_name)
            if resource is None:
                return (
                    "Telegram's D-Bus activation service is not transactionally "
                    "protected. Repair the icon override."
                )
            if not telegram_dbus_service_policy_is_applied(
                provider.data,
                service_name,
                (resource.exec_edit,),
            ):
                return (
                    "Telegram's D-Bus activation service bypasses icon protection. "
                    "Repair the icon override."
                )
        return None

    def _managed_path(self, desktop_id: str, image: PreparedImage) -> Path:
        readable = re.sub(r"[^A-Za-z0-9._-]+", "_", desktop_id).strip("._")
        readable = (readable or "application")[:72]
        id_digest = hashlib.sha256(desktop_id.encode()).hexdigest()[:10]
        image_digest = sha256_bytes(image.data)[:12]
        return self.store.icon_store / (
            f"{readable}-{id_digest}-{image_digest}{image.suffix}"
        )

    def _refresh_desktop_database(self) -> None:
        self.last_warnings.clear()
        try:
            result = subprocess.run(
                ["update-desktop-database", str(self.user_applications)],
                check=False,
                capture_output=True,
                text=True,
                timeout=10,
            )
        except FileNotFoundError:
            self.last_warnings.append(
                "update-desktop-database is not installed; launcher caches may refresh later"
            )
        except subprocess.TimeoutExpired:
            self.last_warnings.append("update-desktop-database timed out")
        else:
            if result.returncode:
                message = result.stderr.strip() or f"exit status {result.returncode}"
                self.last_warnings.append(
                    f"desktop database refresh failed: {message}"
                )
        try:
            watch_limit = int(
                Path("/proc/sys/fs/inotify/max_user_watches").read_text().strip()
            )
        except (OSError, ValueError):
            watch_limit = 0
        if watch_limit and watch_limit < 262_144:
            self.last_warnings.append(
                "GNOME's inotify watch budget is low; the new icon may require "
                "logging out and back in before it appears"
            )

    def _reload_user_dbus_config(self) -> None:
        """Make committed activation-service changes effective immediately."""

        command = [
            "busctl",
            "--user",
            "call",
            "org.freedesktop.DBus",
            "/org/freedesktop/DBus",
            "org.freedesktop.DBus",
            "ReloadConfig",
        ]
        try:
            result = subprocess.run(
                command,
                check=False,
                capture_output=True,
                text=True,
                timeout=10,
            )
        except FileNotFoundError:
            self.last_warnings.append(
                "busctl is not installed; log out before launching Telegram so "
                "D-Bus reloads the protected activation service"
            )
        except subprocess.TimeoutExpired:
            self.last_warnings.append(
                "D-Bus activation-cache reload timed out; log out before launching "
                "Telegram"
            )
        else:
            if result.returncode:
                message = result.stderr.strip() or f"exit status {result.returncode}"
                self.last_warnings.append(
                    "D-Bus activation-cache reload failed; log out before launching "
                    f"Telegram ({message})"
                )

    def _refresh_after_commit(self, *, dbus_changed: bool) -> None:
        self._refresh_desktop_database()
        if dbus_changed:
            self._reload_user_dbus_config()

    def _target_for(self, entry: Entry, existing: OverrideRecord | None) -> Path:
        if existing and existing.target_path:
            return self._safe_target_path(Path(existing.target_path))
        try:
            entry.path.absolute().relative_to(self.user_applications.absolute())
            return self._safe_target_path(entry.path)
        except ValueError:
            return self._safe_target_path(
                self.user_applications / f"{entry.desktop_id}.desktop"
            )

    def _assert_unattended_repair_allowed(
        self,
        record: OverrideRecord,
        target: Path,
        target_bytes: bytes | None,
    ) -> str:
        """Refuse unattended repair that would adopt an external edit.

        Must be called under ``store.locked()`` with the locked record and
        the exact target bytes the repair will base on.  Returns the hash
        of those bytes (``""`` when the target is absent) for the caller to
        pin as the transaction's expected value, so nothing validated here
        is re-read later.  Repair records the resulting file hash as Icon
        Manager's last write, so a created shadow changed since apply may
        only be repaired unattended when it is provably a vendor
        regeneration — identical to the current system original apart from
        ``Icon=``.  A missing shadow has nothing to clobber and is
        recreated from the discovered entry.  Adopted launchers are never
        gated: no upstream takeover can overwrite them later.
        """

        expected = "" if target_bytes is None else sha256_bytes(target_bytes)
        if not record.created_override_file:
            return expected
        if target_bytes is None:
            return expected
        if record.applied_desktop_sha256 == expected:
            return expected
        original = find_system_original(
            record.desktop_id, directories=self.application_dirs
        )
        try:
            regenerated = original is not None and (
                launcher_body_without_icon_bytes(target_bytes)
                == launcher_body_without_icon(original.path, source=True)
            )
        except (OSError, ValueError):
            regenerated = False
        if not regenerated:
            raise ExternallyEditedShadowError(
                "the shadow launcher was edited after Icon Manager wrote "
                "it; unattended repair will not adopt those edits"
            )
        return expected

    def available_launcher_policy(self, entry: Entry) -> PolicyOffer | None:
        """Return an explicitly supported policy for the launcher's current bytes."""

        try:
            existing = self.get_record(entry.desktop_id)
            target = self._target_for(entry, existing)
            source = target if target.is_file() else entry.path
            return detect_policy(entry, source.read_bytes())
        except (OSError, StateError):
            return None

    def _policy_bypass_reason(self, policy_id: str) -> str | None:
        if policy_id != TELEGRAM_POLICY_ID:
            return None
        try:
            bypass = find_telegram_autostart_bypass(self.autostart_dir)
        except TelegramInspectionError as exc:
            return f"Telegram autostart inspection is unsafe: {exc}"
        if bypass is not None:
            return (
                "Telegram's Launch at system startup entry bypasses icon "
                "protection. Disable that Telegram setting before protecting "
                f"the icon ({bypass})."
            )
        return None

    def _sibling_policy_bypass_reason(
        self,
        desktop_id: str,
        *,
        include_unprotected: bool,
    ) -> str | None:
        """Report another effective native Telegram launcher without its guard."""

        directories = list(
            self.application_dirs
            if self.application_dirs is not None
            else application_directories()
        )
        try:
            candidates = discover_effective_telegram_launchers(directories)
        except TelegramInspectionError as exc:
            return f"Telegram sibling launcher inspection is unsafe: {exc}"
        for candidate in candidates:
            if candidate.desktop_id == desktop_id:
                continue
            if include_unprotected and not policy_is_applied(
                candidate.data,
                TELEGRAM_POLICY_ID,
            ):
                return (
                    "Another native Telegram launcher "
                    f"({candidate.desktop_id}) bypasses protection. Protect it too."
                )
        return None

    def inspect_telegram_resources(
        self,
        loaded: LoadedState | None = None,
    ) -> TelegramResourcesHealth:
        """Return one immutable, versioned view of Telegram's launch resources."""

        current = loaded or self.store.load()
        records = current.records
        service_records = current.telegram_dbus_services
        owners = tuple(
            sorted(
                desktop_id
                for desktop_id, record in records.items()
                if record.launcher_policy == TELEGRAM_POLICY_ID
            )
        )
        owner_ids = set(owners)
        managed = bool(owners)

        services: list[TelegramDBusServiceHealth] = []
        try:
            providers = self._discover_telegram_dbus_services()
        except (OSError, StateError, LauncherPolicyError, ValueError) as exc:
            unknown_identities: list[str | None] = []
            unknown_identities.extend(sorted(service_records))
            if not unknown_identities:
                unknown_identities.extend(
                    owner for owner in owners if is_telegram_dbus_service_name(owner)
                )
            if not unknown_identities:
                unknown_identities.append(None)
            services.extend(
                TelegramDBusServiceHealth(
                    identity=identity,
                    provider_path=None,
                    guard_state=TelegramGuardState.UNKNOWN,
                    owners=owners,
                    status=TelegramResourceStatus.UNKNOWN,
                    reason_code=TelegramReasonCode.DBUS_UNKNOWN,
                    message=f"D-Bus activation-service inspection failed: {exc}",
                    applied_hash_matches=None,
                    externally_edited=None,
                )
                for identity in unknown_identities
            )
        else:
            effective_identities: list[str | None] = []
            effective_identities.extend(sorted(set(providers) | set(service_records)))
            if not effective_identities and managed:
                inferred = sorted(
                    owner for owner in owners if is_telegram_dbus_service_name(owner)
                )
                if inferred:
                    effective_identities.extend(inferred)
                else:
                    effective_identities.append(None)
            for identity in effective_identities:
                provider = providers.get(identity) if identity is not None else None
                resource = (
                    service_records.get(identity) if identity is not None else None
                )
                if provider is None:
                    services.append(
                        TelegramDBusServiceHealth(
                            identity=identity,
                            provider_path=None,
                            guard_state=TelegramGuardState.ABSENT,
                            owners=owners,
                            status=TelegramResourceStatus.ABSENT,
                            reason_code=TelegramReasonCode.DBUS_ABSENT,
                            message=(
                                "No effective D-Bus activation service is present; "
                                "there is no activation bypass."
                            ),
                            applied_hash_matches=None,
                            externally_edited=None,
                        )
                    )
                    continue

                prior_edits = (resource.exec_edit,) if resource else ()
                guarded = telegram_dbus_service_policy_is_applied(
                    provider.data,
                    provider.service_name,
                    prior_edits,
                )
                hash_matches = (
                    sha256_bytes(provider.data) == resource.applied_sha256
                    if resource is not None
                    else None
                )
                externally_edited = (
                    hash_matches is False if hash_matches is not None else None
                )
                if resource is None:
                    status = TelegramResourceStatus.UNHEALTHY
                    reason_code = TelegramReasonCode.DBUS_UNTRACKED
                    message = (
                        "The effective D-Bus activation service is not owned by "
                        "transactional Telegram protection."
                    )
                elif not guarded:
                    status = TelegramResourceStatus.UNHEALTHY
                    reason_code = TelegramReasonCode.DBUS_UNGUARDED
                    message = "The effective D-Bus activation service is unguarded."
                elif externally_edited:
                    status = TelegramResourceStatus.HEALTHY
                    reason_code = TelegramReasonCode.DBUS_EXTERNAL_EDIT
                    message = (
                        "The D-Bus activation service remains guarded but its "
                        "unrelated bytes changed after protection."
                    )
                else:
                    status = TelegramResourceStatus.HEALTHY
                    reason_code = TelegramReasonCode.DBUS_GUARDED
                    message = "The D-Bus activation service is guarded."
                services.append(
                    TelegramDBusServiceHealth(
                        identity=provider.service_name,
                        provider_path=str(provider.path),
                        guard_state=(
                            TelegramGuardState.GUARDED
                            if guarded
                            else TelegramGuardState.UNGUARDED
                        ),
                        owners=owners,
                        status=status,
                        reason_code=reason_code,
                        message=message,
                        applied_hash_matches=hash_matches,
                        externally_edited=externally_edited,
                    )
                )

        try:
            autostart_paths = tuple(
                sorted(
                    str(path)
                    for path in list_telegram_autostart_bypasses(
                        self.autostart_dir
                    )
                )
            )
        except TelegramInspectionError as exc:
            autostart = TelegramAutostartHealth(
                state=TelegramAutostartState.UNKNOWN,
                paths=(),
                status=TelegramResourceStatus.UNKNOWN,
                reason_code=TelegramReasonCode.AUTOSTART_UNKNOWN,
                message=f"Telegram autostart inspection failed: {exc}",
            )
        else:
            if autostart_paths:
                autostart = TelegramAutostartHealth(
                    state=TelegramAutostartState.BYPASS,
                    paths=autostart_paths,
                    status=TelegramResourceStatus.UNHEALTHY,
                    reason_code=TelegramReasonCode.AUTOSTART_BYPASS,
                    message="One or more enabled autostart entries bypass protection.",
                )
            else:
                autostart = TelegramAutostartHealth(
                    state=TelegramAutostartState.CLEAR,
                    paths=(),
                    status=TelegramResourceStatus.HEALTHY,
                    reason_code=TelegramReasonCode.AUTOSTART_CLEAR,
                    message="No enabled Telegram autostart bypass is present.",
                )

        members: list[TelegramSiblingMemberHealth] = []
        try:
            launcher_files = discover_effective_telegram_launchers(
                list(
                    self.application_dirs
                    if self.application_dirs is not None
                    else application_directories()
                )
            )
        except TelegramInspectionError as exc:
            members.extend(
                TelegramSiblingMemberHealth(
                    desktop_id=owner,
                    provider_path=None,
                    guard_state=TelegramGuardState.UNKNOWN,
                    owner=True,
                    status=TelegramResourceStatus.UNKNOWN,
                    reason_code=TelegramReasonCode.SIBLINGS_UNKNOWN,
                )
                for owner in owners
            )
            siblings = TelegramSiblingHealth(
                state=TelegramSiblingState.UNKNOWN,
                members=tuple(members),
                status=TelegramResourceStatus.UNKNOWN,
                reason_code=TelegramReasonCode.SIBLINGS_UNKNOWN,
                message=f"Telegram sibling-launcher inspection failed: {exc}",
            )
        else:
            discovered_ids: set[str] = set()
            for launcher in launcher_files:
                discovered_ids.add(launcher.desktop_id)
                record = records.get(launcher.desktop_id)
                launcher_prior_edits = (
                    tuple(record.launcher_policy_edits)
                    if record is not None
                    and record.launcher_policy == TELEGRAM_POLICY_ID
                    else ()
                )
                guarded = policy_is_applied(
                    launcher.data,
                    TELEGRAM_POLICY_ID,
                    launcher_prior_edits,
                )
                members.append(
                    TelegramSiblingMemberHealth(
                        desktop_id=launcher.desktop_id,
                        provider_path=str(launcher.path),
                        guard_state=(
                            TelegramGuardState.GUARDED
                            if guarded
                            else TelegramGuardState.UNGUARDED
                        ),
                        owner=launcher.desktop_id in owner_ids,
                        status=(
                            TelegramResourceStatus.HEALTHY
                            if guarded
                            else TelegramResourceStatus.UNHEALTHY
                        ),
                        reason_code=(
                            TelegramReasonCode.MEMBER_GUARDED
                            if guarded
                            else TelegramReasonCode.MEMBER_UNGUARDED
                        ),
                    )
                )
            members.extend(
                TelegramSiblingMemberHealth(
                    desktop_id=owner,
                    provider_path=None,
                    guard_state=TelegramGuardState.ABSENT,
                    owner=True,
                    status=TelegramResourceStatus.ABSENT,
                    reason_code=TelegramReasonCode.MEMBER_ABSENT,
                )
                for owner in owners
                if owner not in discovered_ids
            )
            unguarded = [
                member
                for member in members
                if member.guard_state is TelegramGuardState.UNGUARDED
            ]
            if unguarded:
                siblings = TelegramSiblingHealth(
                    state=TelegramSiblingState.UNGUARDED,
                    members=tuple(members),
                    status=TelegramResourceStatus.UNHEALTHY,
                    reason_code=TelegramReasonCode.SIBLINGS_UNGUARDED,
                    message="One or more effective Telegram launchers are unguarded.",
                )
            else:
                siblings = TelegramSiblingHealth(
                    state=TelegramSiblingState.ALL_GUARDED,
                    members=tuple(members),
                    status=TelegramResourceStatus.HEALTHY,
                    reason_code=TelegramReasonCode.SIBLINGS_ALL_GUARDED,
                    message="Every effective Telegram launcher is guarded.",
                )

        status = aggregate_telegram_resource_status(
            (
                *(service.status for service in services),
                autostart.status,
                siblings.status,
            )
        )
        return TelegramResourcesHealth(
            managed=managed,
            status=status,
            dbus_services=tuple(services),
            autostart=autostart,
            siblings=siblings,
        )

    def apply_override(
        self,
        entry: Entry,
        new_icon_file: Path,
        *,
        launcher_policy: str | None = None,
    ) -> OverrideRecord:
        return self.apply_prepared_override(
            entry,
            prepare_image(new_icon_file),
            new_icon_file,
            launcher_policy=launcher_policy,
        )

    def apply_prepared_override(
        self,
        entry: Entry,
        prepared: PreparedImage,
        source_path: Path,
        *,
        launcher_policy: str | None = None,
        _base_path: Path | None = None,
        _require_unedited_shadow: bool = False,
        _unattended_repair: bool = False,
        precondition: MutationPrecondition | None = None,
    ) -> OverrideRecord:
        """Apply the previewed PNG and an optional launcher policy atomically.

        ``None`` preserves an existing policy, an empty string explicitly
        removes it, and a policy ID enables or rebases it.
        """

        if not prepared.data or prepared.suffix != ".png":
            raise ImageValidationError("prepared icon payload is invalid")
        with self.store.locked():
            loaded = self.store.load()
            records = dict(loaded.records)
            existing = records.get(entry.desktop_id)
            target = self._target_for(entry, existing)
            # Read the target once: validation, the base bytes, and the
            # transaction's expected hash all describe this same snapshot.
            target_bytes = _target_snapshot(target)
            target_existed = target_bytes is not None
            expected_target_sha: str | None = None
            if _unattended_repair and existing is not None:
                expected_target_sha = self._assert_unattended_repair_allowed(
                    existing, target, target_bytes
                )
            if _require_unedited_shadow and (
                existing is None
                or not existing.created_override_file
                or not existing.applied_desktop_sha256
                or target_bytes is None
                or sha256_bytes(target_bytes) != existing.applied_desktop_sha256
            ):
                raise TransactionError(
                    "the shadow launcher changed since Icon Manager "
                    "wrote it; refusing to take the upstream update"
                )
            if _require_unedited_shadow:
                expected_target_sha = (
                    existing.applied_desktop_sha256 if existing else None
                )
            if _base_path is not None and _base_path != target:
                try:
                    original_desktop = read_launcher_source(_base_path)
                except FileNotFoundError as exc:
                    raise FileNotFoundError(
                        f"launcher disappeared: {_base_path}"
                    ) from exc
            elif target_bytes is not None:
                original_desktop = target_bytes
            else:
                try:
                    original_desktop = read_launcher_source(entry.path)
                except FileNotFoundError as exc:
                    raise FileNotFoundError(
                        f"launcher disappeared: {entry.path}"
                    ) from exc

            if precondition is not None:
                if (
                    _regular_file_sha256(self.store.state_file) != precondition.state_sha256
                    or (sha256_bytes(target_bytes) if target_bytes is not None else None)
                    != precondition.target_sha256
                    or sha256_bytes(original_desktop) != precondition.source_sha256
                ):
                    raise PreconditionError("application state or launcher changed since preview")
                expected_target_sha = precondition.target_sha256 or ""

            managed_path = self._managed_path(entry.desktop_id, prepared)
            new_desktop = set_desktop_entry_value(
                original_desktop, "Icon", str(managed_path)
            )
            selected_policy = (
                launcher_policy
                if launcher_policy is not None
                else (existing.launcher_policy if existing else "")
            )
            policy_edits = []
            if (
                launcher_policy == ""
                and existing is not None
                and existing.launcher_policy
            ):
                new_desktop = remove_policy(
                    new_desktop,
                    existing.launcher_policy_edits,
                )
            elif selected_policy:
                bypass = self._policy_bypass_reason(selected_policy)
                if bypass:
                    raise TransactionError(bypass)
                sibling_safety = self._sibling_policy_bypass_reason(
                    entry.desktop_id,
                    include_unprotected=False,
                )
                if sibling_safety:
                    raise TransactionError(sibling_safety)
                offer = detect_policy(entry, new_desktop)
                if offer is None or offer.id != selected_policy:
                    raise TransactionError(
                        "the launcher no longer matches the selected protection policy"
                    )
                prior_edits = (
                    existing.launcher_policy_edits
                    if existing and existing.launcher_policy == selected_policy
                    else ()
                )
                protected = apply_policy(
                    new_desktop, selected_policy, prior_edits
                )
                new_desktop = protected.data
                policy_edits = list(protected.edits)
            original_icon = (
                existing.original_icon
                if existing
                else desktop_entry_value(original_desktop, "Icon") or entry.icon
            )
            record = OverrideRecord(
                desktop_id=entry.desktop_id,
                original_icon=original_icon,
                original_source=(
                    existing.original_source if existing else entry.source
                ),
                created_override_file=(
                    existing.created_override_file
                    if existing
                    else not target_existed
                ),
                managed_icon_path=str(managed_path),
                applied_icon_source=str(source_path),
                target_path=str(target),
                applied_desktop_sha256=sha256_bytes(new_desktop),
                managed_image_sha256=sha256_bytes(prepared.data),
                updated_at=utc_now(),
                launcher_policy=selected_policy,
                launcher_policy_edits=policy_edits,
            )
            records[entry.desktop_id] = record

            dbus_resources, dbus_mutations = self._prepare_telegram_dbus_services(
                records,
                dict(loaded.telegram_dbus_services),
            )

            mutations = [
                _Mutation(managed_path, prepared.data, 0o644, "after_icon"),
                _Mutation(
                    target,
                    new_desktop,
                    0o644,
                    "after_desktop",
                    expected_sha256=expected_target_sha,
                ),
                *dbus_mutations,
                _Mutation(
                    self.store.state_file,
                    self.store.serialize(
                        records,
                        telegram_dbus_services=dbus_resources,
                    ),
                    0o600,
                    "after_state",
                    expected_sha256=(precondition.state_sha256 or "") if precondition else None,
                ),
            ]
            prior_artwork: bytes | None = None
            if existing:
                old_path = self._safe_managed_path(Path(existing.managed_icon_path))
                # Capture keyed on content, not path: the managed filename
                # carries a truncated image digest, so distinct artwork
                # must be retained even if paths ever coincide. Reapplying
                # identical bytes retains nothing.
                if sha256_bytes(prepared.data) != existing.managed_image_sha256:
                    prior_artwork = read_prior_artwork(
                        existing, managed_path=old_path
                    )
                if existing.managed_icon_path != str(managed_path):
                    mutations.append(
                        _Mutation(old_path, None, 0o644, "after_cleanup")
                    )
            self._run_transaction(mutations)
            history_warning = retain_prior_artwork(
                self.store, existing, prior_artwork
            )
        self._refresh_after_commit(dbus_changed=bool(dbus_mutations))
        if history_warning:
            self.last_warnings.append(history_warning)
        return record

    def set_launcher_policy(
        self,
        desktop_id: str,
        policy_id: str | None,
        entries: Sequence[Entry] | None = None,
        *,
        precondition: MutationPrecondition | None = None,
    ) -> OverrideRecord:
        """Enable or three-way-remove a reversible policy on a managed launcher."""

        available = list(
            scan_all(directories=self.application_dirs)
            if entries is None
            else entries
        )
        entry = next((item for item in available if item.desktop_id == desktop_id), None)
        if entry is None:
            raise LookupError(f"application {desktop_id!r} is not installed")
        with self.store.locked():
            loaded = self.store.load()
            records = dict(loaded.records)
            record = records.get(desktop_id)
            if record is None:
                raise LookupError(
                    f"application {desktop_id!r} has no managed override"
                )
            target = self._target_for(entry, record)
            self._assert_reviewed(precondition, target)
            base_path = target if target.is_file() else entry.path
            current = base_path.read_bytes()
            if policy_id:
                bypass = self._policy_bypass_reason(policy_id)
                if bypass:
                    raise TransactionError(bypass)
                sibling_safety = self._sibling_policy_bypass_reason(
                    desktop_id,
                    include_unprotected=False,
                )
                if sibling_safety:
                    raise TransactionError(sibling_safety)
                offer = detect_policy(entry, current)
                if offer is None or offer.id != policy_id:
                    raise TransactionError(
                        "the launcher no longer matches the selected protection policy"
                    )
                prior = (
                    record.launcher_policy_edits
                    if record.launcher_policy == policy_id
                    else ()
                )
                protected = apply_policy(current, policy_id, prior)
                changed = protected.data
                edits = list(protected.edits)
                selected = policy_id
            else:
                changed = remove_policy(current, record.launcher_policy_edits)
                edits = []
                selected = ""
            updated = replace(
                record,
                target_path=str(target),
                applied_desktop_sha256=sha256_bytes(changed),
                updated_at=utc_now(),
                launcher_policy=selected,
                launcher_policy_edits=edits,
            )
            records[desktop_id] = updated
            dbus_resources, dbus_mutations = self._prepare_telegram_dbus_services(
                records,
                dict(loaded.telegram_dbus_services),
            )
            self._run_transaction(
                [
                    _Mutation(
                        target,
                        changed,
                        0o644,
                        "after_desktop",
                        expected_sha256=(precondition.target_sha256 or "")
                        if precondition
                        else None,
                    ),
                    *dbus_mutations,
                    _Mutation(
                        self.store.state_file,
                        self.store.serialize(
                            records,
                            telegram_dbus_services=dbus_resources,
                        ),
                        0o600,
                        "after_state",
                        expected_sha256=(precondition.state_sha256 or "") if precondition else None,
                    ),
                ]
            )
        self._refresh_after_commit(dbus_changed=bool(dbus_mutations))
        return updated

    def reset_override(
        self, desktop_id: str, *, precondition: MutationPrecondition | None = None
    ) -> ResetResult:
        with self.store.locked():
            loaded = self.store.load()
            records = dict(loaded.records)
            record = records.get(desktop_id)
            if record is None:
                return ResetResult(False)
            target = self._safe_target_path(
                Path(record.target_path)
                if record.target_path
                else self.user_applications / f"{desktop_id}.desktop"
            )
            current_snapshot = _target_snapshot(target) if precondition is not None else None
            if precondition is not None and (
                _regular_file_sha256(self.store.state_file) != precondition.state_sha256
                or (sha256_bytes(current_snapshot) if current_snapshot is not None else None)
                != precondition.target_sha256
            ):
                raise PreconditionError("application state or launcher changed since preview")
            preserved_external_edits = False
            mutations: list[_Mutation] = []
            if target.exists():
                current = current_snapshot if precondition is not None else target.read_bytes()
                assert current is not None
                unchanged_from_apply = bool(record.applied_desktop_sha256) and (
                    sha256_bytes(current) == record.applied_desktop_sha256
                )
                if record.created_override_file and unchanged_from_apply:
                    mutations.append(
                        _Mutation(
                            target, None, 0o644, "after_desktop_restore",
                            expected_sha256=(
                                precondition.target_sha256 if precondition else None
                            ),
                        )
                    )
                else:
                    # A legacy record has no applied hash, so it takes the
                    # conservative branch and retains the launcher. This is
                    # what preserves externally edited EasyEffects-style files.
                    restored = set_desktop_entry_value(
                        current,
                        "Icon",
                        record.original_icon if record.original_icon else None,
                    )
                    if record.launcher_policy:
                        restored = remove_policy(
                            restored, record.launcher_policy_edits
                        )
                    preserved_external_edits = record.created_override_file
                    mutations.append(
                        _Mutation(
                            target, restored, 0o644, "after_desktop_restore",
                            expected_sha256=precondition.target_sha256 if precondition else None,
                        )
                    )
            managed_path = self._safe_managed_path(Path(record.managed_icon_path))
            prior_artwork = read_prior_artwork(
                record, managed_path=managed_path
            )
            mutations.append(
                _Mutation(managed_path, None, 0o644, "after_icon_cleanup")
            )
            del records[desktop_id]
            dbus_resources, dbus_mutations = self._prepare_telegram_dbus_services(
                records,
                dict(loaded.telegram_dbus_services),
            )
            mutations.extend(dbus_mutations)
            mutations.append(
                _Mutation(
                    self.store.state_file,
                    self.store.serialize(
                        records,
                        telegram_dbus_services=dbus_resources,
                    ),
                    0o600,
                    "after_state",
                    expected_sha256=(precondition.state_sha256 or "") if precondition else None,
                )
            )
            self._run_transaction(mutations)
            history_warning = retain_prior_artwork(
                self.store, record, prior_artwork
            )
        self._refresh_after_commit(dbus_changed=bool(dbus_mutations))
        if history_warning:
            self.last_warnings.append(history_warning)
        return ResetResult(True, preserved_external_edits)

    def repair(
        self,
        desktop_id: str,
        entries: Sequence[Entry] | None = None,
        *,
        unattended: bool = False,
        precondition: MutationPrecondition | None = None,
    ) -> OverrideRecord:
        """Re-point the current launcher at the managed icon, preserving its bytes.

        With ``unattended``, a created shadow changed since apply is
        refused (see :meth:`_assert_unattended_repair_allowed`) instead of
        silently adopting its edits as the new recorded base.
        """

        return self._repoint_override(
            desktop_id,
            entries,
            take_upstream=False,
            unattended=unattended,
            precondition=precondition,
        )

    def take_upstream_update(
        self, desktop_id: str, entries: Sequence[Entry] | None = None
    ) -> OverrideRecord:
        """Rebase a created shadow copy onto its current system original.

        Same transaction as :meth:`repair`, but the base bytes are the system
        launcher's current content instead of the stale user copy.  The
        unedited-copy precondition is re-verified under the state lock, so a
        copy changed by anyone after the caller checked is never rebased.
        """

        return self._repoint_override(desktop_id, entries, take_upstream=True)

    def _repoint_override(
        self,
        desktop_id: str,
        entries: Sequence[Entry] | None,
        *,
        take_upstream: bool,
        unattended: bool = False,
        precondition: MutationPrecondition | None = None,
    ) -> OverrideRecord:
        available = list(
            scan_all(directories=self.application_dirs)
            if entries is None
            else entries
        )
        entry = next((item for item in available if item.desktop_id == desktop_id), None)
        if entry is None:
            raise LookupError(f"application {desktop_id!r} is not installed")
        record = self.get_record(desktop_id)
        if record is None:
            raise LookupError(f"application {desktop_id!r} has no managed override")
        managed_path = self._safe_managed_path(Path(record.managed_icon_path))
        managed_is_valid = managed_path.is_file()
        if managed_is_valid and record.managed_image_sha256:
            managed_is_valid = (
                sha256_file(managed_path) == record.managed_image_sha256
            )
        if not managed_is_valid:
            source = Path(record.applied_icon_source)
            if not source.is_file():
                raise FileNotFoundError(
                    "both the managed icon and its original source are missing"
                )
            if take_upstream:
                # Recover from the system original, with the unedited-copy
                # precondition re-verified inside the apply transaction's
                # lock — never record an unchecked copy as our last write.
                original = find_system_original(
                    desktop_id, directories=self.application_dirs
                )
                if original is None:
                    raise LookupError(
                        f"application {desktop_id!r} has no system original"
                    )
                return self.apply_prepared_override(
                    original,
                    prepare_image(source),
                    source,
                    _base_path=original.path,
                    _require_unedited_shadow=True,
                )
            if unattended:
                return self.apply_prepared_override(
                    entry,
                    prepare_image(source),
                    source,
                    _unattended_repair=True,
                    precondition=precondition,
                )
            return self.apply_prepared_override(
                entry, prepare_image(source), source, precondition=precondition
            )

        with self.store.locked():
            loaded = self.store.load()
            records = dict(loaded.records)
            record = records[desktop_id]
            target = self._target_for(entry, record)
            # One read of the target feeds validation, base bytes, and the
            # transaction's expected hash (see _Mutation.expected_sha256).
            target_bytes = _target_snapshot(target)
            self._assert_reviewed(precondition, target)
            expected_target_sha: str | None = None
            if take_upstream:
                # Re-verify under the lock, against the locked record: an
                # edit that landed after any caller-side check must abort
                # the takeover, never be silently overwritten by it.
                if not record.created_override_file:
                    raise TransactionError(
                        "upstream takeover applies only to shadow copies "
                        "Icon Manager created"
                    )
                if (
                    not record.applied_desktop_sha256
                    or target_bytes is None
                    or sha256_bytes(target_bytes)
                    != record.applied_desktop_sha256
                ):
                    raise TransactionError(
                        "the shadow launcher changed since Icon Manager "
                        "wrote it; refusing to take the upstream update"
                    )
                expected_target_sha = record.applied_desktop_sha256
                original = find_system_original(
                    desktop_id, directories=self.application_dirs
                )
                if original is None:
                    raise LookupError(
                        f"application {desktop_id!r} has no system original"
                    )
                current = read_launcher_source(original.path)
            else:
                if unattended:
                    expected_target_sha = (
                        self._assert_unattended_repair_allowed(
                            record, target, target_bytes
                        )
                    )
                if target_bytes is not None:
                    current = target_bytes
                else:
                    current = read_launcher_source(entry.path)
            if precondition is not None:
                expected_target_sha = precondition.target_sha256 or ""
            repaired = set_desktop_entry_value(
                current, "Icon", record.managed_icon_path
            )
            policy_edits = record.launcher_policy_edits
            if record.launcher_policy:
                bypass = self._policy_bypass_reason(record.launcher_policy)
                if bypass:
                    raise TransactionError(bypass)
                sibling_safety = self._sibling_policy_bypass_reason(
                    desktop_id,
                    include_unprotected=False,
                )
                if sibling_safety:
                    raise TransactionError(sibling_safety)
                offer = detect_policy(entry, repaired)
                if offer is None or offer.id != record.launcher_policy:
                    raise TransactionError(
                        "the regenerated launcher no longer matches its protection policy"
                    )
                protected = apply_policy(
                    repaired,
                    record.launcher_policy,
                    record.launcher_policy_edits,
                )
                repaired = protected.data
                policy_edits = list(protected.edits)
            updated = replace(
                record,
                target_path=str(target),
                applied_desktop_sha256=sha256_bytes(repaired),
                managed_image_sha256=sha256_file(managed_path),
                updated_at=utc_now(),
                launcher_policy_edits=policy_edits,
            )
            records[desktop_id] = updated
            dbus_resources, dbus_mutations = self._prepare_telegram_dbus_services(
                records,
                dict(loaded.telegram_dbus_services),
            )
            self._run_transaction(
                [
                    _Mutation(
                        target,
                        repaired,
                        0o644,
                        "after_desktop",
                        expected_sha256=expected_target_sha,
                    ),
                    *dbus_mutations,
                    _Mutation(
                        self.store.state_file,
                        self.store.serialize(
                            records,
                            telegram_dbus_services=dbus_resources,
                        ),
                        0o600,
                        "after_state",
                        expected_sha256=(precondition.state_sha256 or "") if precondition else None,
                    ),
                ]
            )
        self._refresh_after_commit(dbus_changed=bool(dbus_mutations))
        return updated

    def adopt_current(
        self,
        desktop_id: str,
        *,
        precondition: MutationPrecondition | None = None,
        preserve_managed: bool = False,
    ) -> bool:
        """Keep the current launcher untouched and stop managing the old icon."""

        record = self.get_record(desktop_id)
        if record is None:
            return False
        if record.launcher_policy:
            raise ValueError(
                "remove launcher protection before adopting the current launcher"
            )
        current = next(
            (
                entry
                for entry in scan_all(directories=self.application_dirs)
                if entry.desktop_id == desktop_id
            ),
            None,
        )
        if (
            current
            and current.icon == record.managed_icon_path
            and not Path(record.managed_icon_path).is_file()
        ):
            raise ValueError(
                "the launcher still references a missing managed icon; "
                "repair or restore it instead"
            )
        # If called outside the UI on an Active record, retain the managed
        # image because the adopted launcher still references it.
        delete_managed = not current or current.icon != record.managed_icon_path
        return self._forget(
            desktop_id,
            delete_managed=delete_managed and not preserve_managed,
            precondition=precondition,
            check_target=not preserve_managed,
        )

    def forget_orphan(
        self, desktop_id: str, *, precondition: MutationPrecondition | None = None
    ) -> bool:
        """Forget stale metadata and its exact managed icon, never a launcher."""

        if any(
            entry.desktop_id == desktop_id
            for entry in scan_all(directories=self.application_dirs)
        ):
            raise ValueError(
                f"{desktop_id!r} is still installed; adopt or restore it instead"
            )
        record = self.get_record(desktop_id)
        if record and record.launcher_policy:
            try:
                target = self._safe_target_path(
                    Path(record.target_path)
                    if record.target_path
                    else self.user_applications / f"{desktop_id}.desktop"
                )
            except StateErrorForPath as exc:
                raise ValueError(
                    "protected launcher state cannot be safely forgotten; "
                    "restore it first"
                ) from exc
            if target.exists():
                raise ValueError(
                    "the protected launcher still exists; restore it before forgetting"
                )
        return self._forget(desktop_id, delete_managed=True, precondition=precondition)

    def _forget(
        self,
        desktop_id: str,
        *,
        delete_managed: bool,
        precondition: MutationPrecondition | None = None,
        check_target: bool = True,
    ) -> bool:
        with self.store.locked():
            loaded = self.store.load()
            records = dict(loaded.records)
            record = records.get(desktop_id)
            if record is None:
                return False
            if precondition is not None:
                target = (
                    Path(record.target_path)
                    if record.target_path
                    else self.user_applications / f"{desktop_id}.desktop"
                )
                if check_target:
                    target = self._safe_target_path(target)
                self._assert_reviewed(precondition, target, check_target=check_target)
            managed = self._safe_managed_path(Path(record.managed_icon_path))
            del records[desktop_id]
            dbus_resources, dbus_mutations = self._prepare_telegram_dbus_services(
                records,
                dict(loaded.telegram_dbus_services),
            )
            mutations: list[_Mutation] = []
            if delete_managed:
                mutations.append(
                    _Mutation(managed, None, 0o644, "after_icon_cleanup"),
                )
            mutations.extend(dbus_mutations)
            mutations.append(
                _Mutation(
                    self.store.state_file,
                    self.store.serialize(
                        records,
                        telegram_dbus_services=dbus_resources,
                    ),
                    0o600,
                    "after_state",
                    expected_sha256=(precondition.state_sha256 or "") if precondition else None,
                )
            )
            self._run_transaction(mutations)
            if dbus_mutations:
                self._reload_user_dbus_config()
            return True

    def reconcile(
        self, entries: Sequence[Entry] | None = None
    ) -> list[ReconciliationItem]:
        loaded = self.store.load()
        records = loaded.records
        if not records:
            return []
        telegram_dbus_bypass = (
            self._telegram_dbus_bypass_reason(
                dict(loaded.telegram_dbus_services)
            )
            if self._telegram_policy_is_owned(records)
            else None
        )
        available = list(
            scan_all(directories=self.application_dirs)
            if entries is None
            else entries
        )
        # NoDisplay launchers are hidden from the normal application list but
        # remain invokable. Include them when checking for another Telegram
        # path that could run the same desktop-integration writer.
        policy_candidates = list(
            scan_all(
                include_no_display=True,
                directories=self.application_dirs,
            )
        )
        known_policy_ids = {entry.desktop_id for entry in policy_candidates}
        policy_candidates.extend(
            entry for entry in available if entry.desktop_id not in known_policy_ids
        )
        by_id = {entry.desktop_id: entry for entry in available}
        for candidate in policy_candidates:
            if candidate.desktop_id in records:
                by_id.setdefault(candidate.desktop_id, candidate)
        results: list[ReconciliationItem] = []
        for desktop_id, record in records.items():
            entry = by_id.get(desktop_id)
            missing_original = (
                record.created_override_file
                and record.original_source in {"system", "flatpak", "snap"}
                and find_system_original(
                    desktop_id, directories=self.application_dirs
                ) is None
            )
            if entry is None or missing_original:
                results.append(
                    ReconciliationItem(
                        desktop_id,
                        ReconciliationStatus.ORPHANED,
                        (
                            "The original application launcher is no longer installed; "
                            "only its managed copy remains."
                            if entry is not None else
                            "The application is no longer discoverable."
                        ),
                        record,
                        entry,
                    )
                )
                continue
            try:
                managed = self._safe_managed_path(Path(record.managed_icon_path))
            except StateErrorForPath:
                results.append(
                    ReconciliationItem(
                        desktop_id,
                        ReconciliationStatus.MISSING,
                        "The state record points outside the managed icon store.",
                        record,
                        entry,
                    )
                )
                continue
            if not managed.is_file():
                results.append(
                    ReconciliationItem(
                        desktop_id,
                        ReconciliationStatus.MISSING,
                        "The managed icon file is missing.",
                        record,
                        entry,
                    )
                )
                continue
            if record.managed_image_sha256:
                try:
                    image_matches = (
                        sha256_file(managed) == record.managed_image_sha256
                    )
                except OSError:
                    image_matches = False
                if not image_matches:
                    results.append(
                        ReconciliationItem(
                            desktop_id,
                            ReconciliationStatus.MISSING,
                            "The managed icon file was replaced or damaged.",
                            record,
                            entry,
                        )
                    )
                    continue
            if entry.icon != record.managed_icon_path:
                results.append(
                    ReconciliationItem(
                        desktop_id,
                        ReconciliationStatus.DRIFTED,
                        "The launcher no longer points to the managed icon.",
                        record,
                        entry,
                    )
                )
                continue
            try:
                target = self._safe_target_path(
                    Path(record.target_path) if record.target_path else entry.path
                )
            except StateErrorForPath:
                # Some application installers (notably Steam) publish a
                # user-level launcher as a symlink. Mutations through that
                # path remain forbidden, but one such record must not prevent
                # reconciliation of every other managed application.
                results.append(
                    ReconciliationItem(
                        desktop_id,
                        ReconciliationStatus.DRIFTED,
                        (
                            "The launcher is a symlink or resolves outside the "
                            "user applications directory. Adopt the current "
                            "launcher to keep it unchanged."
                        ),
                        record,
                        entry,
                        launcher_path_safe=False,
                    )
                )
                continue
            if record.launcher_policy:
                try:
                    policy_active = target.is_file() and policy_is_applied(
                        target.read_bytes(),
                        record.launcher_policy,
                        record.launcher_policy_edits,
                    )
                except OSError:
                    policy_active = False
                if not policy_active:
                    results.append(
                        ReconciliationItem(
                            desktop_id,
                            ReconciliationStatus.DRIFTED,
                            (
                                "The icon is present, but the launcher protection "
                                "policy is no longer active."
                            ),
                            record,
                            entry,
                        )
                    )
                    continue
                bypass = self._policy_bypass_reason(record.launcher_policy)
                if bypass:
                    results.append(
                        ReconciliationItem(
                            desktop_id,
                            ReconciliationStatus.DRIFTED,
                            bypass,
                            record,
                            entry,
                        )
                    )
                    continue
                if telegram_dbus_bypass:
                    results.append(
                        ReconciliationItem(
                            desktop_id,
                            ReconciliationStatus.DRIFTED,
                            telegram_dbus_bypass,
                            record,
                            entry,
                        )
                    )
                    continue
                sibling_bypass = self._sibling_policy_bypass_reason(
                    desktop_id,
                    include_unprotected=True,
                )
                if sibling_bypass:
                    results.append(
                        ReconciliationItem(
                            desktop_id,
                            ReconciliationStatus.DRIFTED,
                            sibling_bypass,
                            record,
                            entry,
                        )
                    )
                    continue
            externally_edited = False
            if record.applied_desktop_sha256 and target.is_file():
                externally_edited = (
                    sha256_file(target) != record.applied_desktop_sha256
                )
            results.append(
                ReconciliationItem(
                    desktop_id,
                    ReconciliationStatus.ACTIVE,
                    (
                        "The icon is active; unrelated launcher edits are preserved."
                        if externally_edited
                        else "The icon override is active."
                    ),
                    record,
                    entry,
                    externally_edited,
                )
            )
        results.sort(key=lambda item: item.desktop_id.casefold())
        return results


class StateErrorForPath(TransactionError):
    pass


# Backwards-compatible module helpers used by the imported UI and third-party
# launchers.  New code should keep one OverrideManager instance.
_DEFAULT_MANAGER = OverrideManager()
ICON_STORE = _DEFAULT_MANAGER.store.icon_store
STATE_FILE = _DEFAULT_MANAGER.store.state_file


def get_record(desktop_id: str) -> OverrideRecord | None:
    return _DEFAULT_MANAGER.get_record(desktop_id)


def is_overridden(desktop_id: str) -> bool:
    return _DEFAULT_MANAGER.is_overridden(desktop_id)


def apply_override(entry: Entry, new_icon_file: Path) -> OverrideRecord:
    return _DEFAULT_MANAGER.apply_override(entry, new_icon_file)


def reset_override(entry: Entry) -> bool:
    return _DEFAULT_MANAGER.reset_override(entry.desktop_id).changed


__all__ = [
    "ICON_STORE",
    "STATE_FILE",
    "ExternallyEditedShadowError",
    "ImageValidationError",
    "OverrideManager",
    "OverrideRecord",
    "ReconciliationItem",
    "ReconciliationStatus",
    "ResetResult",
    "TransactionError",
    "apply_override",
    "get_record",
    "is_overridden",
    "reset_override",
]
