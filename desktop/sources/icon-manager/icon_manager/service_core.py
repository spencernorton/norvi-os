"""Headless, bounded Settings service adapter over Icon Manager's domain engine.

This module deliberately imports no GTK or D-Bus library. The transport owns
session authentication; all actual icon changes remain domain transactions.
"""

from __future__ import annotations

import contextlib
import fcntl
import hashlib
import json
import logging
import os
import re
import stat
import tempfile
import threading
import time
import uuid
from collections import Counter, OrderedDict
from collections.abc import Callable
from concurrent.futures import ThreadPoolExecutor
from dataclasses import dataclass, field
from datetime import datetime
from functools import partial
from pathlib import Path
from typing import Any

from . import STATE_SCHEMA_VERSION, __version__
from .artwork import list_app_icons, list_library, parse_favorite_apps, resolve_library_bytes
from .discovery_watch import discovery_snapshot
from .entries import (
    Entry,
    EntryAssessment,
    application_directories,
    assess_entry,
    read_launcher_source,
    scan_all,
)
from .history import HistoryStore
from .identity import IdentityInfo, identity_for
from .images import (
    MAX_DIMENSION,
    MAX_PIXELS,
    MAX_SOURCE_BYTES,
    ImageValidationError,
    PreparedImage,
    prepare_image,
    render_preview,
)
from .launcher_policies import TELEGRAM_POLICY_ID
from .overrides import (
    ExternallyEditedShadowError,
    MutationPrecondition,
    OverrideManager,
    PreconditionError,
    sha256_bytes,
)
from .safe_files import read_regular_file_no_follow
from .service_workflows import CAPABILITIES as WORKFLOW_CAPABILITIES
from .service_workflows import METHODS as WORKFLOW_METHODS
from .service_workflows import sets_snapshot
from .state import StateCorruptionError, UnsupportedStateVersionError, atomic_write
from .sync_status import build_sync_status, installed_version
from .upstream_icons import active_icon_theme, resolve_icon_file

ROOT = "/tech/norvi/IconManager1"
MANAGER = "tech.norvi.IconManager1"
OPERATIONS = "tech.norvi.SettingsOperations1"
OPERATION = "tech.norvi.SettingsOperation1"
RESOURCE = "tech.norvi.SettingsResource1"
ASSET = "tech.norvi.SettingsAsset1"
APPLICATION = "tech.norvi.IconApplication1"
PREPARED = "tech.norvi.IconPreparedArtwork1"
HEALTH = "tech.norvi.IconHealth1"
TERMINAL = {"succeeded", "failed", "cancelled", "interrupted"}
CAPABILITIES = [
    "service.snapshot.v1",
    "operations.v1",
    "assets.fd.v1",
    "icons.catalog.v1",
    "icons.detail.v1",
    "icons.health.v1",
    "icons.library.read.v1",
    "icons.theme.read.v1",
    "icons.history.read.v1",
    "icons.sets.read.v1",
    "icons.prepare.v1",
    "icons.apply.v1",
    "icons.restore.v1",
    *WORKFLOW_CAPABILITIES,
]
# Bump when icon_preview output changes so stale cached previews are ignored.
PREVIEW_CACHE_VERSION = 1
PREVIEW_CACHE_FILES = 4096
PNG_SIGNATURE = b"\x89PNG\r\n\x1a\n"

LIMITS = {
    "page-items": 100,
    "message-bytes": 4096,
    "label-bytes": 255,
    "query-bytes": 512,
    "active-operations": 1,
    "queued-operations": 8,
    "pending-requests": 64,
    "retained-requests": 4096,
    "resource-count": 128,
    "resource-ttl-ms": 300000,
    "preview-edge": 512,
    "preview-bytes": 8388608,
    "image-source-bytes": MAX_SOURCE_BYTES,
    "plan-items": 1000,
    "plan-warning-items": 64,
    "bundle-source-bytes": 268435456,
    "set-name-bytes": 64,
}


def milliseconds() -> int:
    return time.time_ns() // 1_000_000


def timestamp(value: Any) -> int:
    if not isinstance(value, str) or not value:
        return 0
    try:
        return int(datetime.fromisoformat(value.replace("Z", "+00:00")).timestamp() * 1000)
    except ValueError:
        return 0


def text(value: str, limit: int, label: str) -> str:
    if not isinstance(value, str) or "\0" in value or len(value.encode()) > limit:
        raise ServiceError("InvalidArgument", f"Invalid {label}")
    return value


def file_hash(path: Path) -> str | None:
    try:
        data, _mode = read_regular_file_no_follow(path, max_bytes=1024 * 1024)
    except FileNotFoundError:
        return None
    return sha256_bytes(data)



def _search_rank(name: str, needle: str) -> int:
    """Rank a case-folded application name for an as-you-type query."""
    if not needle or name.startswith(needle):
        return 0
    if any(word.startswith(needle) for word in re.split(r"[\s._-]+", name)):
        return 1
    return 2 if needle in name else 3

class ServiceError(Exception):
    def __init__(self, code: str, message: str):
        super().__init__(message[:4096])
        self.code = code


class Cancelled(Exception):
    pass


@dataclass
class Resource:
    interface: str
    properties: dict[str, Any]
    owner: str
    expires: int
    payload: Any = None
    pins: int = 0
    released: bool = False
    cleanup: Callable[[], None] | None = None


@dataclass
class Operation:
    properties: dict[str, Any]
    cancelled: threading.Event = field(default_factory=threading.Event)
    feedback: list[str] = field(default_factory=list)
    final_state: str | None = None
    final_code: str | None = None
    batch_rows: list[Any] | None = None


class ManagerCore:
    def __init__(
        self,
        manager: OverrideManager | None = None,
        *,
        state_dir: Path | None = None,
        notify: Callable[[str, str, dict[str, Any]], None] | None = None,
        health_runner: Callable[..., Any] | None = None,
        favorite_provider: Callable[[], list[str]] | None = None,
        cache_dir: Path | None = None,
    ):
        self.manager = manager or OverrideManager()
        if self.manager.application_dirs is None:
            self.manager.application_dirs = application_directories()
        self.application_dirs = list(self.manager.application_dirs)
        base = Path(os.environ.get("XDG_STATE_HOME") or Path.home() / ".local/state")
        self.state_dir = state_dir or base / "icon-manager-service"
        self.state_dir.mkdir(mode=0o700, parents=True, exist_ok=True)
        if self.state_dir.is_symlink() or self.state_dir.stat().st_uid != os.getuid():
            raise ServiceError("PermissionDenied", "Unsafe service metadata directory")
        os.chmod(self.state_dir, 0o700)
        self._lock_fd = os.open(
            self.state_dir / "service.lock", os.O_CREAT | os.O_RDWR | os.O_NOFOLLOW, 0o600
        )
        try:
            fcntl.flock(self._lock_fd, fcntl.LOCK_EX | fcntl.LOCK_NB)
        except OSError:
            os.close(self._lock_fd)
            raise ServiceError("Busy", "Another Icon Manager service owns this metadata") from None
        self.ledger_path = self.state_dir / "requests-v1.json"
        cache_base = Path(os.environ.get("XDG_CACHE_HOME") or Path.home() / ".cache")
        self.preview_dir = (
            cache_dir
            or (self.state_dir / "cache" if state_dir else cache_base / "icon-manager-service")
        ) / f"previews-v{PREVIEW_CACHE_VERSION}"
        self._preview_dir_ready = False
        # Theme icons whose preview cannot be rendered; the library hides them.
        self._preview_failures: set[str] = set()
        self._warm_thread: threading.Thread | None = None
        self._warm_generation = 0
        self.lock = threading.RLock()
        self.notify = notify or (lambda *_args: None)
        self.health_runner = health_runner
        self.favorite_provider = favorite_provider
        self.dock_ids: frozenset[str] | None = None
        self.capabilities = [*CAPABILITIES, *(["icons.dock.v1"] if favorite_provider else [])]
        self.instance = str(uuid.uuid4())
        self.revision = 0
        self.requests: dict[str, dict[str, Any]] = {}
        self.operations: dict[str, Operation] = {}
        self.resources: dict[str, Resource] = {}
        self.resource_tracking = threading.local()
        self.catalog: dict[str, dict[str, Any]] = {}
        self._preview_cache: OrderedDict[Any, bytes] = OrderedDict()
        self.artwork: list[Any] = []
        self.themes: dict[str, Any] | None = None
        self._theme_index_lock = threading.Lock()
        self.history: dict[str, list[Any]] = {}
        self.sets: list[Any] = []
        self.set_hashes: dict[str, str] = {}
        self.last_discovery_ms = 0
        self.health: dict[str, Any] = {}
        self.state, self.message = "starting", "Loading application and icon state"
        self.ready = False
        self.family_errors: dict[str, str] = {}
        self.state_hash: str | None = None
        self._closed = False
        self._fingerprint: Any = None
        self._watch_files: list[Path] = []
        self._pending_refresh = False
        self._temps = tempfile.TemporaryDirectory(prefix="icon-manager-service-")
        self.temp_dir = Path(self._temps.name)
        self.executor = ThreadPoolExecutor(max_workers=1, thread_name_prefix="icon-manager-service")
        try:
            self._load_ledger()
            self.revision += 1
            self._save()
        except (OSError, ValueError, TypeError, KeyError, ServiceError) as exc:
            self.state, self.message = (
                "state-corrupt",
                f"Service request ledger cannot be loaded: {exc}",
            )
        else:
            self.executor.submit(self.refresh)

    def close(self) -> None:
        with self.lock:
            if self._closed:
                return
            self._closed = True
            for operation in self.operations.values():
                if operation.properties["CanCancel"]:
                    operation.cancelled.set()
            warm = self._warm_thread
        self.executor.shutdown(wait=True, cancel_futures=False)
        if warm is not None:
            warm.join(timeout=5)
        self._temps.cleanup()
        fcntl.flock(self._lock_fd, fcntl.LOCK_UN)
        os.close(self._lock_fd)

    def _load_ledger(self) -> None:
        try:
            data, _mode = read_regular_file_no_follow(self.ledger_path, max_bytes=16 * 1024 * 1024)
        except FileNotFoundError:
            return
        raw = json.loads(data)
        if not isinstance(raw, dict) or raw.get("schema") != 1:
            raise ServiceError("StateCorrupt", "Unsupported service ledger")
        revision, requests = raw.get("revision"), raw.get("requests")
        if (
            type(revision) is not int
            or revision < 0
            or not isinstance(requests, dict)
            or len(requests) > 4096
        ):
            raise ServiceError("StateCorrupt", "Malformed service ledger")
        self.revision = revision
        for request_id, record in requests.items():
            if (
                not isinstance(record, dict)
                or type(record.get("expires")) is not int
                or type(record.get("reserved_bytes", 0)) is not int
                or not 0 <= record.get("reserved_bytes", 0) <= 16384 + 1000 * 4096
            ):
                raise ServiceError("StateCorrupt", "Malformed request receipt")
            if record["expires"] < milliseconds():
                continue
            properties = record.get("operation")
            if properties:
                required = {"Id", "RequestId", "Kind", "State", "Result", "CanCancel"}
                if (
                    not isinstance(properties, dict)
                    or not required <= properties.keys()
                    or properties["RequestId"] != request_id
                ):
                    raise ServiceError("StateCorrupt", "Malformed operation receipt")
                if properties["State"] not in TERMINAL:
                    properties.update(
                        State="interrupted",
                        Phase="complete",
                        CanCancel=False,
                        ResultCode="outcome-unknown",
                        Message="Service stopped before the result was recorded",
                        FinishedAtMs=milliseconds(),
                    )
                properties.update(Result="/", ResultInterface="")
                rows = properties.get("_batch_rows")
                if rows is not None and (
                    not isinstance(rows, list)
                    or len(rows) > 1000
                    or any(
                        not isinstance(item, list)
                        or len(item) != 5
                        or not all(isinstance(value, str) for value in item[:4])
                        or any(len(value.encode()) > 512 for value in item[:4])
                        or not isinstance(item[4], list)
                        or len(item[4]) > 8
                        or not all(
                            isinstance(value, str) and len(value.encode()) <= 255
                            for value in item[4]
                        )
                        for item in rows
                    )
                ):
                    raise ServiceError("StateCorrupt", "Malformed batch receipt")
                self.operations[self.operation_path(properties["Id"])] = Operation(properties)
            self.requests[request_id] = record

    def _save(self) -> None:
        data = json.dumps(
            {"schema": 1, "revision": self.revision, "requests": self.requests},
            sort_keys=True,
            ensure_ascii=False,
        ).encode()
        reserved = sum(
            row.get("reserved_bytes", 0)
            for row in self.requests.values()
            if row.get("operation") and row["operation"]["State"] not in TERMINAL
        )
        if len(data) + reserved > 16 * 1024 * 1024:
            raise ServiceError("Busy", "Receipt storage is full; retry after receipts expire")
        atomic_write(
            self.ledger_path,
            data,
            0o600,
        )

    @staticmethod
    def operation_path(identity: str) -> str:
        return f"{ROOT}/operations/o{identity}"

    def _changed(self, path: str, interface: str, properties: dict[str, Any]) -> None:
        self.notify(path, interface, properties)

    def snapshot(self) -> tuple[Any, ...]:
        with self.lock:
            ready = self.ready and self.state in ("ready", "degraded")
            installed = installed_version(Path(__file__).resolve().parent.parent) or __version__
            return (
                self.instance,
                self.revision,
                ready,
                self.state,
                self.message[:4096],
                __version__,
                installed,
                installed != __version__,
            )

    def _require_ready(self) -> None:
        if not self.ready or self.state not in ("ready", "degraded"):
            raise ServiceError("NotReady", self.message)

    def create_request(self, purpose: str) -> tuple[str, int]:
        if purpose not in WORKFLOW_METHODS | {
            "Refresh",
            "PrepareArtwork",
            "PrepareStoredArtwork",
            "ApplyArtwork",
            "RecoverIcon",
        }:
            raise ServiceError("Unsupported", "This service does not implement that operation")
        with self.lock:
            self.collect_resources()
            self._require_ready()
            now = milliseconds()
            self.requests = {
                key: value for key, value in self.requests.items() if value["expires"] >= now
            }
            retained_paths = {
                self.operation_path(row["operation"]["Id"])
                for row in self.requests.values()
                if row.get("operation")
            }
            self.operations = {
                path: operation
                for path, operation in self.operations.items()
                if path in retained_paths
            }
            if (
                len(self.requests) >= 4096
                or sum(not row.get("operation") for row in self.requests.values()) >= 64
            ):
                raise ServiceError(
                    "Busy", "Request capacity reached; retry after existing receipts expire"
                )
            identity = uuid.uuid4().hex
            self.requests[identity] = {
                "purpose": purpose,
                "submit_before": now + 300000,
                "expires": now + 300000,
                "operation": None,
            }
            try:
                self._save()
            except BaseException:
                del self.requests[identity]
                raise
            return identity, now + 300000

    def lookup(self, request_id: str, owner: str | None = None) -> tuple[bool, str]:
        with self.lock:
            row = self.requests.get(request_id)
            if not row or row["expires"] < milliseconds():
                return False, "/"
            operation = row.get("operation")
            if owner and operation and operation.get("_batch_rows") is not None:
                result = self.resources.get(operation["Result"])
                if (
                    result is None
                    or result.released
                    or result.expires < milliseconds()
                    or result.owner != owner
                ):
                    from .service_workflows import BATCH

                    operation.update(
                        Result=self.resource(BATCH, {}, owner, operation["_batch_rows"]),
                        ResultInterface=BATCH,
                    )
            return True, self.operation_path(operation["Id"]) if operation else "/"

    def submit(
        self,
        request_id: str,
        purpose: str,
        args: Any,
        work: Callable[[Operation], tuple[str, str]],
        *,
        duplicate: Callable[[], None] | None = None,
        cleanup: Callable[[], None] | None = None,
        reserve_bytes: int = 16384,
    ) -> str:
        fingerprint = hashlib.sha256(json.dumps(args, sort_keys=True).encode()).hexdigest()
        with self.lock:
            row = self.requests.get(request_id)
            if not row or row["expires"] < milliseconds():
                raise ServiceError("UnknownRequest", "Use a current service-issued request ID")
            if row["purpose"] != purpose or (
                row.get("fingerprint") and row["fingerprint"] != fingerprint
            ):
                raise ServiceError("RequestMismatch", "This request ID belongs to different inputs")
            if row.get("operation"):
                if duplicate:
                    duplicate()
                return self.operation_path(row["operation"]["Id"])
            self._require_ready()
            if row["submit_before"] < milliseconds():
                raise ServiceError("RequestExpired", "Request submission window expired")
            if sum(op.properties["State"] not in TERMINAL for op in self.operations.values()) >= 8:
                raise ServiceError("Busy", "Operation queue is full")
            identity = uuid.uuid4().hex
            properties = dict(
                Id=identity,
                RequestId=request_id,
                Kind=purpose,
                State="queued",
                Phase="queued",
                Progress=0,
                CompletedUnits=0,
                TotalUnits=0,
                CanCancel=True,
                Partial=False,
                ResultCode="",
                Message="Queued",
                Result="/",
                ResultInterface="",
                StartedAtMs=0,
                FinishedAtMs=0,
            )
            operation = Operation(properties)
            path = self.operation_path(identity)
            self.operations[path] = operation
            old_row = row.copy()
            row.update(
                operation=properties,
                fingerprint=fingerprint,
                expires=milliseconds() + 86400000,
                reserved_bytes=reserve_bytes,
            )
            try:
                self._save()
            except BaseException:
                row.clear()
                row.update(old_row)
                del self.operations[path]
                raise
            self._changed(path, OPERATION, properties.copy())
            self.executor.submit(self._run, path, operation, work, cleanup)
            return path

    def _run(
        self,
        path: str,
        operation: Operation,
        work: Callable[[Operation], tuple[str, str]],
        cleanup: Callable[[], None] | None = None,
    ) -> None:
        try:
            self.checkpoint(operation, "validate")
            result, interface = work(operation)
            if (
                operation.cancelled.is_set()
                and operation.properties["CanCancel"]
                and operation.final_state is None
            ):
                raise Cancelled
            state = operation.final_state or "succeeded"
            code = operation.final_code or ("ok-with-warnings" if operation.feedback else "ok")
            message = "; ".join(["Operation completed", *operation.feedback])[:4096]
        except Cancelled:
            state, code, message, result, interface = (
                "cancelled",
                "cancelled",
                "Operation cancelled",
                "/",
                "",
            )
        except Exception as exc:
            state, code, message, result, interface = (
                "failed",
                self.error_code(exc),
                str(exc)[:4096],
                "/",
                "",
            )
        finally:
            if cleanup:
                cleanup()
        with self.lock:
            operation.properties.update(
                State=state,
                Phase="complete",
                CanCancel=False,
                Progress=10000 if state == "succeeded" else operation.properties["Progress"],
                ResultCode=code,
                Message=message,
                Result=result,
                ResultInterface=interface,
                FinishedAtMs=milliseconds(),
            )
            if operation.batch_rows is not None:
                operation.properties["_batch_rows"] = operation.batch_rows
            self._save()
            self._changed(path, OPERATION, operation.properties.copy())

    @staticmethod
    def error_code(exc: Exception) -> str:
        if isinstance(exc, ServiceError):
            return exc.code
        if isinstance(exc, (PreconditionError, ExternallyEditedShadowError)):
            return "conflict"
        if isinstance(exc, FileNotFoundError):
            return "source-missing"
        return "domain-error"

    def checkpoint(self, operation: Operation, phase: str, *, commit: bool = False) -> None:
        with self.lock:
            if operation.cancelled.is_set() or self._closed:
                raise Cancelled
            operation.properties.update(
                State="running",
                Phase=phase,
                CanCancel=not commit,
                StartedAtMs=operation.properties["StartedAtMs"] or milliseconds(),
            )
            self._changed(
                self.operation_path(operation.properties["Id"]),
                OPERATION,
                operation.properties.copy(),
            )

    def cancel(self, path: str) -> bool:
        with self.lock:
            operation = self.operations[path]
            if not operation.properties["CanCancel"] or operation.properties["State"] in TERMINAL:
                return False
            operation.cancelled.set()
            return True

    def resource(
        self,
        interface: str,
        properties: dict[str, Any],
        owner: str,
        payload: Any = None,
        cleanup: Callable[[], None] | None = None,
    ) -> str:
        with self.lock:
            now = milliseconds()
            for path in [key for key, value in self.resources.items() if value.expires < now]:
                self.dispose_resource(path)
            if (
                len(self.resources) >= 512
                or sum(value.owner == owner for value in self.resources.values()) >= 128
            ):
                raise ServiceError("Busy", "Release older result resources before requesting more")
            path = f"{ROOT}/resources/r{uuid.uuid4().hex}"
            self.resources[path] = Resource(
                interface, properties, owner, now + 300000, payload, cleanup=cleanup
            )
            tracked = getattr(self.resource_tracking, "paths", None)
            if tracked is not None:
                tracked.append(path)
            self._changed(path, interface, {})
            return path

    def get_resource(self, path: str, owner: str, interface: str | None = None) -> Resource:
        with self.lock:
            resource = self.resources.get(path)
            if resource is None or resource.released or resource.expires < milliseconds():
                raise ServiceError(
                    "ResourceExpired", "This preview/result expired; prepare it again"
                )
            if resource.owner != owner:
                raise ServiceError(
                    "PermissionDenied", "Result belongs to a different client connection"
                )
            if interface and resource.interface != interface:
                raise ServiceError("InvalidArgument", "Wrong result resource type")
            return resource

    def release_owner(self, owner: str) -> None:
        with self.lock:
            for path in [key for key, value in self.resources.items() if value.owner == owner]:
                self.dispose_resource(path)

    def dispose_resource(self, path: str) -> None:
        with self.lock:
            resource = self.resources.get(path)
            if resource is None:
                return
            resource.released = True
            if resource.pins:
                return
            del self.resources[path]
            if resource.cleanup:
                resource.cleanup()
            elif (
                resource.interface == ASSET
                and isinstance(resource.payload, Path)
                and not any(
                    item.interface == ASSET and item.payload == resource.payload
                    for item in self.resources.values()
                )
            ):
                resource.payload.unlink(missing_ok=True)

    def collect_resources(self) -> None:
        with self.lock:
            for path, resource in list(self.resources.items()):
                if resource.expires < milliseconds():
                    self.dispose_resource(path)

    def pin_resource(self, path: str, owner: str, interface: str) -> Resource:
        with self.lock:
            resource = self.get_resource(path, owner, interface)
            resource.pins += 1
            return resource

    def unpin_resource(self, path: str) -> None:
        with self.lock:
            resource = self.resources.get(path)
            if resource is not None:
                resource.pins -= 1
                if resource.released or resource.expires < milliseconds():
                    self.dispose_resource(path)

    def asset(self, data: bytes, width: int, height: int, owner: str) -> str:
        if len(data) > LIMITS["preview-bytes"]:
            raise ServiceError("InputTooLarge", "Preview exceeds the byte limit")
        digest = sha256_bytes(data)
        path = self.temp_dir / f"{digest}.png"
        if not path.exists():
            if (
                sum(item.stat().st_size for item in self.temp_dir.glob("*.png")) + len(data)
                > 128 * 1024 * 1024
            ):
                raise ServiceError("Busy", "Transient artwork cache is full")
            atomic_write(path, data, 0o600)
        return self.resource(
            ASSET,
            dict(
                Kind="image",
                MimeType="image/png",
                SizeBytes=len(data),
                Sha256=digest,
                Width=width,
                Height=height,
            ),
            owner,
            path,
        )

    def _precondition(self, entry: Entry, record: Any = None) -> MutationPrecondition:
        target = self.manager._target_for(entry, record)
        target_hash = file_hash(target)
        source_hash = (
            target_hash
            if target_hash is not None
            else sha256_bytes(read_launcher_source(entry.path))
        )
        return MutationPrecondition(
            file_hash(self.manager.store.state_file), target_hash, source_hash
        )

    @staticmethod
    def icon_preview(source: Path) -> bytes:
        try:
            prepared = prepare_image(source, fast_encode=True)
        except KeyError:
            if source.suffix.casefold() != ".xpm" or source.stat().st_size > MAX_SOURCE_BYTES:
                raise
            # Pillow rejects the valid whitespace color key in Ubuntu's Python
            # XPM icon. GNOME's preview loader handles it without relaxing
            # uploaded artwork validation or allocating a full-size preview.
            import gi

            gi.require_version("GdkPixbuf", "2.0")
            from gi.repository import GdkPixbuf

            image_format, width, height = GdkPixbuf.Pixbuf.get_file_info(str(source))
            if (
                image_format is None
                or width <= 0
                or height <= 0
                or max(width, height) > MAX_DIMENSION
                or width * height > MAX_PIXELS
            ):
                raise ValueError("XPM preview dimensions exceed the image limits") from None
            pixbuf = GdkPixbuf.Pixbuf.new_from_file_at_scale(str(source), 128, 128, True)
            saved, data = pixbuf.save_to_bufferv("png", [], [])
            if not saved or len(data) > LIMITS["preview-bytes"]:
                raise ValueError("XPM preview could not be normalized") from None
            prepared = PreparedImage(data, ".png", pixbuf.get_width(), pixbuf.get_height(), data)
        # Transparent: native Settings shows current and stored icons on its
        # own surface instead of a pale square.
        return render_preview(prepared, 128, None)

    def cached_icon_preview(self, source: Path) -> bytes:
        info = source.stat()
        key = (str(source), info.st_dev, info.st_ino, info.st_size, info.st_mtime_ns)
        return self.cached_preview(key, lambda: self.icon_preview(source), persist=True)

    def _preview_file(self, key: Any) -> Path:
        return self.preview_dir / f"{hashlib.sha256(repr(key).encode()).hexdigest()}.png"

    def _ensure_preview_dir(self) -> bool:
        if self._preview_dir_ready:
            return True
        try:
            self.preview_dir.mkdir(mode=0o700, parents=True, exist_ok=True)
            info = self.preview_dir.lstat()
            if not stat.S_ISDIR(info.st_mode) or info.st_uid != os.getuid():
                return False
            os.chmod(self.preview_dir, 0o700)
        except OSError:
            return False
        self._preview_dir_ready = True
        return True

    def _read_disk_preview(self, key: Any) -> bytes | None:
        if not self._ensure_preview_dir():
            return None
        try:
            data, _mode = read_regular_file_no_follow(
                self._preview_file(key), max_bytes=LIMITS["preview-bytes"]
            )
        except (OSError, ValueError):
            return None
        return data if data.startswith(PNG_SIGNATURE) else None

    def _write_disk_preview(self, key: Any, payload: bytes, *, suffix: str = ".png") -> None:
        """Best effort: a cache write never fails the preview it is caching."""
        if not self._ensure_preview_dir():
            return
        target = self._preview_file(key).with_suffix(suffix)
        temporary = target.with_name(f".{target.name}.{uuid.uuid4().hex}.tmp")
        try:
            descriptor = os.open(
                temporary, os.O_WRONLY | os.O_CREAT | os.O_EXCL | os.O_NOFOLLOW, 0o600
            )
            with os.fdopen(descriptor, "wb") as stream:
                stream.write(payload)
            os.replace(temporary, target)
        except OSError:
            temporary.unlink(missing_ok=True)

    def _prune_disk_previews(self) -> None:
        try:
            files = [
                entry
                for entry in os.scandir(self.preview_dir)
                if entry.is_file(follow_symlinks=False)
            ]
        except OSError:
            return
        if len(files) <= PREVIEW_CACHE_FILES:
            return
        files.sort(key=lambda entry: entry.stat(follow_symlinks=False).st_mtime_ns)
        for entry in files[: len(files) - PREVIEW_CACHE_FILES]:
            with contextlib.suppress(OSError):
                os.unlink(entry.path)

    def _warm_previews(self, generation: int, sources: list[tuple[str, Path]]) -> None:
        """Render missing theme previews once, at low priority, so browsing the
        library later (even after an idle restart) reads them from disk."""
        with contextlib.suppress(OSError, AttributeError):
            os.setpriority(os.PRIO_PROCESS, threading.get_native_id(), 15)
        for identity, path in sources:
            with self.lock:
                if self._closed or generation != self._warm_generation:
                    return
            try:
                self.cached_icon_preview(path)
            except Exception:
                with self.lock:
                    self._preview_failures.add(identity)
        self._prune_disk_previews()

    def _theme_catalog(self) -> dict[str, Any]:
        """Discover optional artwork on its read worker, once per catalog revision."""

        with self._theme_index_lock:
            with self.lock:
                self._require_ready()
                if self.themes is not None:
                    return self.themes
                if "theme" in self.family_errors:
                    raise ServiceError("StateCorrupt", self.family_errors["theme"])
                revision = self.revision
            try:
                catalog = {sha256_bytes(str(item.path).encode()): item for item in list_app_icons()}
            except Exception as exc:
                with self.lock:
                    if self.revision == revision:
                        self.family_errors["theme"] = str(exc)[:4096]
                raise ServiceError("StateCorrupt", str(exc)[:4096]) from exc
            with self.lock:
                if self._closed or self.revision != revision:
                    raise ServiceError(
                        "StaleSnapshot", "Catalog changed while loading theme artwork"
                    )
                self.themes = catalog
                if catalog:
                    self._start_warm()
                return catalog

    def _start_warm(self) -> None:
        with self.lock:
            if self._closed or not self.themes:
                return
            self._warm_generation += 1
            generation = self._warm_generation
            sources = [(identity, item.path) for identity, item in self.themes.items()]
        thread = threading.Thread(
            target=self._warm_previews,
            args=(generation, sources),
            name="icon-manager-preview-warm",
            daemon=True,
        )
        with self.lock:
            self._warm_thread = thread
        thread.start()

    def stored_preview(self, identity: str, reader: Callable[[], bytes]) -> bytes:
        def load():
            data = reader()
            temporary = self.temp_dir / f"library-preview-{uuid.uuid4().hex}.png"
            try:
                temporary.write_bytes(data)
                return self.icon_preview(temporary)
            finally:
                temporary.unlink(missing_ok=True)

        return self.cached_preview(("stored", identity), load)

    def cached_preview(
        self, key: Any, loader: Callable[[], bytes], *, persist: bool = False
    ) -> bytes:
        with self.lock:
            payload = self._preview_cache.get(key)
        if payload is None and persist:
            payload = self._read_disk_preview(key)
            if payload is None and self._preview_file(key).with_suffix(".bad").exists():
                raise ImageValidationError("artwork was previously rejected")
        if payload is None:
            try:
                payload = loader()
            except ImageValidationError:
                # Deterministic for this exact file (the key includes its inode
                # and mtime), so a restarted service skips it immediately.
                if persist:
                    self._write_disk_preview(key, b"", suffix=".bad")
                raise
            if len(payload) > LIMITS["preview-bytes"]:
                raise ServiceError("InputTooLarge", "Artwork preview exceeds the byte limit")
            if persist:
                self._write_disk_preview(key, payload)
        with self.lock:
            self._preview_cache[key] = payload
            self._preview_cache.move_to_end(key)
            while (
                len(self._preview_cache) > 1024
                or sum(map(len, self._preview_cache.values())) > 48 * 1024 * 1024
            ):
                self._preview_cache.popitem(last=False)
        return payload

    def prepare_application(self, identity: str, owner: str) -> str:
        """Worker-only detail preparation; discovery pages never decode artwork."""
        with self.lock:
            self._require_ready()
            row = self.catalog.get(identity)
            if row is None:
                raise ServiceError("NotFound", "Application is not in the current catalog")
        if not row["images_loaded"]:
            images = {}
            issues = list(row["properties"]["Issues"])
            for key, icon in row["image_sources"]:
                if not icon:
                    continue
                try:
                    source = resolve_icon_file(icon, theme=row["image_theme"])
                    if source is not None:
                        images[key] = self.cached_icon_preview(source)
                except Exception as exc:
                    issues.append(("icon-preview-unavailable", "warning", str(exc)[:4096]))
            with self.lock:
                if self.catalog.get(identity) is not row:
                    raise ServiceError(
                        "StaleSnapshot", "Application changed while preparing details"
                    )
                row["images"], row["images_loaded"] = images, True
                row["properties"]["Issues"] = issues
        return self.application(identity, owner)

    def refresh(self) -> None:
        try:
            entries = scan_all(include_no_display=True, directories=self.manager.application_dirs)
            if len(entries) > 20000:
                raise ServiceError("InputTooLarge", "Application catalog exceeds 20000 entries")
            state_hash = file_hash(self.manager.store.state_file)
            loaded = self.manager.store.load()
            if state_hash != file_hash(self.manager.store.state_file):
                raise ServiceError("Conflict", "Application state changed during discovery; retry")
            if loaded.migrated:
                raise UnsupportedStateVersionError(
                    "Open the existing application to complete its backed-up legacy migration first"
                )
            reconciled = {item.desktop_id: item for item in self.manager.reconcile(entries)}
            by_id = {entry.desktop_id: entry for entry in entries}
            for identity, orphan_item in reconciled.items():
                if identity not in by_id:
                    by_id[identity] = Entry(
                        identity,
                        Path(orphan_item.record.target_path),
                        orphan_item.record.original_source,
                        identity,
                        orphan_item.record.managed_icon_path,
                        "",
                        False,
                        False,
                        False,
                    )
            theme = active_icon_theme(timeout=1)
            catalog: dict[str, dict[str, Any]] = {}
            family_errors: dict[str, str] = {}
            optional_problems = 0
            for identity, entry in by_id.items():
                item = reconciled.get(identity)
                record = loaded.records.get(identity)
                issues = (
                    [("reconciliation", "warning", item.reason)]
                    if item and item.status != "active"
                    else []
                )
                try:
                    info = identity_for(entry)
                    visibility = assess_entry(entry)
                except Exception as exc:
                    info = IdentityInfo(identity, "unknown", "", False, "unknown", ())
                    visibility = EntryAssessment(True, ("metadata_unknown",))
                    issues.append(("metadata-unavailable", "warning", str(exc)[:4096]))
                    optional_problems += 1
                # Previews are rendered on demand for the application being
                # viewed (prepare_application); rendering every icon here made
                # a cold start take tens of seconds.
                images: dict[str, bytes] = {}
                image_sources = [
                    ("CurrentIcon", entry.icon),
                    ("OriginalIcon", record.original_icon if record else entry.icon),
                    ("ManagedIcon", record.managed_icon_path if record else ""),
                ]
                try:
                    precondition = self._precondition(entry, record)
                except Exception as exc:
                    precondition = None
                    issues.append(("launcher-unsafe", "error", str(exc)[:4096]))
                    optional_problems += 1
                try:
                    offer = (
                        self.manager.available_launcher_policy(entry)
                        if entry.path.exists()
                        else None
                    )
                except Exception as exc:
                    offer = None
                    issues.append(("policy-unavailable", "warning", str(exc)[:4096]))
                    optional_problems += 1
                actions = ["apply"] if precondition is not None and entry.path.exists() else []
                if record and precondition is not None:
                    actions.append("restore")
                    if item and str(item.status) in ("drifted", "missing"):
                        actions.append("repair")
                    if item and str(item.status) == "drifted":
                        actions.append("adopt")
                    if offer is not None or record.launcher_policy:
                        actions.append("policy")
                if record and item and str(item.status) == "drifted" and "adopt" not in actions:
                    actions.append("adopt")
                if record and item and str(item.status) == "orphaned" and item.entry is None:
                    actions.append("forget")
                catalog[identity] = dict(
                    entry=entry,
                    images=images,
                    images_loaded=False,
                    image_sources=image_sources,
                    image_theme=theme,
                    precondition=precondition,
                    properties=dict(
                        DesktopId=identity,
                        Name=entry.name,
                        Kind=info.kind,
                        Visibility="visible" if visibility.visible else "hidden",
                        VisibilityReason=", ".join(visibility.reasons),
                        Managed=record is not None,
                        Status=str(item.status) if item else "unmanaged",
                        Actions=actions,
                        PolicyId=record.launcher_policy if record else "",
                        PolicyEnabled=bool(record and record.launcher_policy),
                        PolicyOffered=offer is not None,
                        Issues=issues,
                        Identity=[
                            ("desktop-id", identity),
                            ("kind", info.kind),
                            ("startup-wm-class", info.wm_class),
                            ("dbus-service", info.dbus_service),
                        ],
                    ),
                )

            def optional(name, reader, fallback):
                try:
                    return reader()
                except Exception as exc:
                    family_errors[name] = str(exc)[:4096]
                    return fallback

            artwork = optional("library", lambda: list_library(self.manager), [])
            dock_ids = optional("dock", self.read_dock_ids, None)
            history = optional("history", lambda: HistoryStore(self.manager.store).list_all(), {})
            sets, set_hashes = optional("sets", lambda: sets_snapshot(self.manager), ([], {}))
            health = optional(
                "health",
                lambda: build_sync_status(
                    self.manager,
                    runner=self.health_runner,
                    app_dir=Path(__file__).resolve().parent.parent,
                ),
                {},
            )
            watch_files = [
                self.manager.store.state_file,
                self.manager.store.data_dir / "history/index.json",
                self.manager.store.data_dir / "library/index.json",
                self.manager.store.data_dir / "maintain-last.json",
                self.manager.store.data_dir / "sets",
                Path(__file__).parent / "__init__.py",
                *(Path(record.managed_icon_path) for record in loaded.records.values()),
                *(Path(entry.icon) for entry in entries if Path(entry.icon).is_absolute()),
                *(self.manager.store.data_dir / "sets" / f"{item.name}.zip" for item in sets),
            ]
            fingerprint, _watches = discovery_snapshot(
                [directory.path for directory in self.application_dirs],
                watch_files,
            )
            with self.lock:
                self.catalog, self.artwork, self.history, self.sets, self.health = (
                    catalog,
                    artwork,
                    history,
                    sets,
                    health,
                )
                self.themes = None
                self._warm_generation += 1
                self.set_hashes = set_hashes
                self.family_errors = family_errors
                self.dock_ids = dock_ids
                self.state_hash = state_hash
                self._fingerprint = fingerprint
                self._watch_files = watch_files
                self.last_discovery_ms = milliseconds()
                self.revision += 1
                self.ready = True
                if optional_problems or family_errors:
                    self.state, self.message = (
                        "degraded",
                        "Application state loaded; some previews or optional data need attention",
                    )
                else:
                    self.state, self.message = "ready", "Application and icon state loaded"
                self._save()
        except Exception as exc:
            with self.lock:
                self.ready = False
                if isinstance(exc, UnsupportedStateVersionError):
                    self.state = "state-unsupported"
                elif isinstance(exc, StateCorruptionError):
                    self.state = "state-corrupt"
                else:
                    self.state = "degraded"
                    logging.getLogger(__name__).exception("Required catalog refresh failed")
                self.message = str(exc)[:4096]
                self.revision += 1
                self._save()
        finally:
            with self.lock:
                self._pending_refresh = False
                self._changed(ROOT, MANAGER, {"revision": self.revision})

    def check_external_changes(self) -> None:
        with self.lock:
            if (
                self._closed
                or self._pending_refresh
                or any(op.properties["State"] not in TERMINAL for op in self.operations.values())
            ):
                return
            self._pending_refresh = True

        def check():
            fingerprint, _watches = discovery_snapshot(
                [directory.path for directory in self.application_dirs],
                self._watch_files,
            )
            try:
                dock_changed = self.read_dock_ids() != self.dock_ids
            except Exception:
                dock_changed = "dock" not in self.family_errors
            if fingerprint != self._fingerprint or dock_changed:
                self.refresh()
            else:
                with self.lock:
                    self._pending_refresh = False

        self.executor.submit(check)

    def read_dock_ids(self) -> frozenset[str] | None:
        if self.favorite_provider is None:
            return None
        values = self.favorite_provider()
        if len(values) > 1000:
            raise ServiceError("InputTooLarge", "Dock favorites exceed 1000 applications")
        for value in values:
            text(value, 263, "Dock favorite")
        return parse_favorite_apps(values)

    def _page(self, rows: list[Any], cursor: str, limit: int, key: Any) -> tuple[list[Any], str]:
        if not 1 <= limit <= 100:
            raise ServiceError("InvalidArgument", "Page limit must be 1..100")
        digest = hashlib.sha256(
            json.dumps([self.instance, self.revision, key], sort_keys=True).encode()
        ).hexdigest()[:24]
        offset = 0
        if cursor:
            try:
                token, raw_offset = cursor.split(":")
                offset = int(raw_offset)
            except (ValueError, TypeError):
                raise ServiceError("InvalidArgument", "Malformed page cursor") from None
            if token != digest or offset < 0 or offset > len(rows):
                raise ServiceError("StaleSnapshot", "Catalog or query changed; restart paging")
        page = rows[offset : offset + limit]
        next_cursor = f"{digest}:{offset + limit}" if offset + limit < len(rows) else ""
        return page, next_cursor

    def applications(
        self, query: str, filters: list[str], cursor: str, limit: int, owner: str
    ) -> tuple[Any, ...]:
        text(query, 512, "application query")
        allowed = {
            "current-desktop",
            "all-launchers",
            "attention",
            "managed",
            "unmanaged",
            "show-hidden",
            "dock",
        }
        if (
            set(filters) - allowed
            or {"current-desktop", "all-launchers"} <= set(filters)
            or {"managed", "unmanaged"} <= set(filters)
        ):
            raise ServiceError("Unsupported", "Unsupported or contradictory catalog filter")
        with self.lock:
            self._require_ready()
            if "dock" in filters and self.dock_ids is None:
                raise ServiceError(
                    "NotReady" if self.favorite_provider else "Unsupported",
                    self.family_errors.get("dock", "GNOME Shell favorites are unavailable"),
                )
            needle = query.casefold()
            ranked = []
            for identity, row in self.catalog.items():
                props, entry = row["properties"], row["entry"]
                if "dock" in filters and identity not in (self.dock_ids or ()):
                    continue
                if needle not in f"{props['Name']} {identity}".casefold():
                    continue
                if (
                    "all-launchers" not in filters
                    and not props["Managed"]
                    and props["Visibility"] != "visible"
                ):
                    continue
                if entry.no_display and "show-hidden" not in filters and not props["Managed"]:
                    continue
                if "attention" in filters and props["Status"] in ("active", "unmanaged"):
                    continue
                if ("managed" in filters and not props["Managed"]) or (
                    "unmanaged" in filters and props["Managed"]
                ):
                    continue
                name = props["Name"].casefold()
                ranked.append((_search_rank(name, needle), name, identity))
            # Search-as-you-type: names starting with the text first, then words
            # starting with it, then other name matches, then identity matches.
            rows = [identity for _rank, _name, identity in sorted(ranked)]
            page, next_cursor = self._page(rows, cursor, limit, [query, filters])
            items = []
            for identity in page:
                props = self.catalog[identity]["properties"]
                detail = self.application(identity, owner, include_images=False)
                items.append(
                    (
                        identity,
                        props["Name"],
                        props["Kind"],
                        props["Status"],
                        props["Visibility"] == "visible",
                        props["Managed"],
                        detail,
                    )
                )
            return self.revision, items, next_cursor, len(rows)

    def application(self, identity: str, owner: str, *, include_images: bool = True) -> str:
        with self.lock:
            self._require_ready()
            if identity not in self.catalog:
                raise ServiceError("NotFound", "Application is not in the current catalog")
            row = self.catalog[identity]
            props = dict(row["properties"], Revision=self.revision)
            for name in ("CurrentIcon", "OriginalIcon", "ManagedIcon"):
                data = row["images"].get(name) if include_images else None
                props[name] = self.asset(data, 128, 128, owner) if data else "/"
            return self.resource(APPLICATION, props, owner, row["precondition"])

    def prepare_fd(self, request: str, descriptor: int, name: str, owner: str) -> str:
        text(name, 255, "artwork name")

        def work(operation):
            path = self.temp_dir / f"source-{uuid.uuid4().hex}"
            try:
                metadata = os.fstat(descriptor)
                if (
                    not stat.S_ISREG(metadata.st_mode)
                    or not 0 < metadata.st_size <= MAX_SOURCE_BYTES
                ):
                    raise ServiceError("InputTooLarge", "Artwork must be a bounded regular file")
                with path.open("xb") as stream:
                    offset = 0
                    while chunk := os.pread(
                        descriptor, min(65536, MAX_SOURCE_BYTES + 1 - offset), offset
                    ):
                        offset += len(chunk)
                        if offset > MAX_SOURCE_BYTES:
                            raise ServiceError("InputTooLarge", "Artwork exceeds the source limit")
                        stream.write(chunk)
                        self.checkpoint(operation, "decode")
                try:
                    provenance = Path(os.readlink(f"/proc/self/fd/{descriptor}"))
                    if not provenance.is_absolute() or not provenance.is_file():
                        provenance = Path("settings-prepared.png")
                except OSError:
                    provenance = Path("settings-prepared.png")
                return self._prepare(path, owner, operation, provenance=provenance)
            finally:
                path.unlink(missing_ok=True)

        try:
            return self.submit(
                request,
                "PrepareArtwork",
                [name],
                work,
                duplicate=lambda: os.close(descriptor),
                cleanup=lambda: os.close(descriptor),
            )
        except Exception:
            os.close(descriptor)
            raise

    def _prepare(
        self,
        path: Path,
        owner: str,
        operation: Operation,
        *,
        provenance: Path | None = None,
        stored_kind: str = "file",
    ) -> tuple[str, str]:
        prepared = prepare_image(path)
        self.checkpoint(operation, "preview")
        canonical = self.asset(prepared.data, 512, 512, owner)
        frames = []
        for size in (128, 64, 32):
            for background, rgb in [("light", (250, 250, 250)), ("dark", (45, 45, 45))]:
                self.checkpoint(operation, "preview")
                frames.append(
                    (
                        size,
                        size,
                        background,
                        self.asset(render_preview(prepared, size, rgb), size, size, owner),
                    )
                )
        result = self.resource(
            PREPARED,
            dict(
                CanonicalImage=canonical,
                PreviewFrames=frames,
                SourceWidth=prepared.width,
                SourceHeight=prepared.height,
                Advisories=[(item.code, item.message) for item in prepared.advisories],
            ),
            owner,
            (prepared, provenance or path, stored_kind),
        )
        return result, PREPARED

    def prepare_stored(
        self, request: str, kind: str, identity: str, desktop_id: str, owner: str
    ) -> str:
        def work(operation):
            self.checkpoint(operation, "decode")
            if kind == "theme":
                themes = self._theme_catalog()
                if identity not in themes:
                    raise ServiceError("NotFound", "Theme artwork not found")
                return self._prepare(themes[identity].path, owner, operation, stored_kind=kind)
            if kind == "history":
                store = HistoryStore(self.manager.store)
                item = store.find(desktop_id, identity)
                if item is None:
                    raise ServiceError("NotFound", "History item not found")
                data = store.read_entry_bytes(item)
            elif kind == "library":
                data = resolve_library_bytes(self.manager, identity)
            else:
                raise ServiceError("Unsupported", "Unknown stored artwork kind")
            path = self.temp_dir / f"source-{uuid.uuid4().hex}.png"
            try:
                atomic_write(path, data, 0o600)
                return self._prepare(path, owner, operation, stored_kind=kind)
            finally:
                path.unlink(missing_ok=True)

        return self.submit(request, "PrepareStoredArtwork", [kind, identity, desktop_id], work)

    def apply(
        self,
        request: str,
        identity: str,
        prepared_path: str,
        protect: bool,
        revision: int,
        owner: str,
    ) -> str:
        args = [identity, prepared_path, protect, revision]
        if self.lookup(request)[1] != "/":
            return self.submit(request, "ApplyArtwork", args, lambda _operation: ("/", ""))
        prepared, provenance, stored_kind = self.get_resource(
            prepared_path, owner, PREPARED
        ).payload
        with self.lock:
            row = self.catalog.get(identity)
            precondition = row["precondition"] if row else None

        def work(operation):
            with self.lock:
                if revision != self.revision or row is None or precondition is None:
                    raise ServiceError(
                        "Conflict", "Application state changed; review the current selection"
                    )
            if stored_kind in ("history", "library") and any(
                item.desktop_id == identity and item.externally_edited
                for item in self.manager.reconcile()
            ):
                raise ServiceError("Conflict", "Launcher was edited outside Icon Manager")
            self.checkpoint(operation, "commit", commit=True)
            self.manager.last_warnings.clear()
            self.manager.apply_prepared_override(
                row["entry"],
                prepared,
                provenance,
                launcher_policy=TELEGRAM_POLICY_ID if protect else None,
                precondition=precondition,
            )
            self.refresh()
            operation.feedback.extend(self.manager.last_warnings)
            return "/", ""

        return self.submit(request, "ApplyArtwork", args, work)

    def recover(self, request: str, identity: str, action: str, revision: int) -> str:
        if action not in ("restore", "repair", "adopt", "forget"):
            raise ServiceError("Unsupported", "Unknown recovery action")
        with self.lock:
            row = self.catalog.get(identity)
            precondition = row["precondition"] if row else None
            unsafe = precondition is None
            if unsafe and row is not None and action in ("adopt", "forget"):
                precondition = MutationPrecondition(self.state_hash, None)

        def work(operation):
            with self.lock:
                if revision != self.revision or precondition is None:
                    raise ServiceError("Conflict", "Application state changed; refresh first")
            self.checkpoint(operation, "commit", commit=True)
            self.manager.last_warnings.clear()
            if action == "restore":
                result = self.manager.reset_override(identity, precondition=precondition)
            elif action == "repair":
                self.manager.repair(identity, precondition=precondition)
                result = None
            elif action == "adopt":
                self.manager.adopt_current(
                    identity, precondition=precondition, preserve_managed=unsafe
                )
                result = None
            else:
                self.manager.forget_orphan(identity, precondition=precondition)
                result = None
            operation.feedback.extend(self.manager.last_warnings)
            if result is not None and result.preserved_external_edits:
                operation.feedback.append("Unrelated launcher edits were preserved")
            self.refresh()
            return "/", ""

        return self.submit(request, "RecoverIcon", [identity, action, revision], work)

    def artwork_page(
        self, kind: str, query: str, cursor: str, limit: int, *, owner: str
    ) -> tuple[Any, ...]:
        text(query, 512, "artwork query")
        themes = self._theme_catalog() if kind == "theme" else {}
        with self.lock:
            self._require_ready()
            family = "theme" if kind == "theme" else "library"
            if family in self.family_errors:
                raise ServiceError("StateCorrupt", self.family_errors[family])
            if kind == "theme":
                if self.themes is not themes:
                    raise ServiceError("StaleSnapshot", "Theme catalog changed before paging")
                rows = [
                    (identity, item.name[:255], "theme", False, "/")
                    for identity, item in themes.items()
                    if identity not in self._preview_failures
                ]
            elif kind in ("library", "favorites"):
                rows = [
                    (
                        item.sha256,
                        ", ".join(item.desktop_ids)[:255] or item.sha256[:12],
                        ",".join(item.sources),
                        item.favorite,
                        "/",
                    )
                    for item in self.artwork
                    if kind != "favorites" or item.favorite
                ]
            else:
                raise ServiceError("Unsupported", "Unknown artwork source")
            rows = [row for row in rows if query.casefold() in f"{row[0]} {row[1]}".casefold()]
            rows.sort(key=lambda row: (row[1].casefold(), row[0]))
            page, next_cursor = self._page(rows, cursor, limit, [kind, query])
        created = []
        try:
            result = []
            deadline = time.monotonic() + 20
            for identity, label, source_kind, favorite, _preview in page:
                if time.monotonic() > deadline:
                    raise ServiceError(
                        "Busy", "Preview page exceeded its time budget; request a smaller page"
                    )
                try:
                    if kind == "theme":
                        payload = self.cached_icon_preview(themes[identity].path)
                    else:
                        payload = self.stored_preview(
                            identity,
                            partial(resolve_library_bytes, self.manager, identity),
                        )
                except Exception:
                    # One unreadable icon must not hide the rest of the page;
                    # it is listed without artwork and left out of later pages.
                    if kind == "theme":
                        with self.lock:
                            self._preview_failures.add(identity)
                    result.append((identity, label, source_kind, favorite, "/"))
                    continue
                asset = self.asset(payload, 128, 128, owner)
                created.append(asset)
                result.append((identity, label, source_kind, favorite, asset))
            return result, next_cursor, len(rows)
        except BaseException:
            for path in created:
                self.dispose_resource(path)
            raise

    def history_items(self, identity: str, *, owner: str) -> list[tuple[Any, ...]]:
        with self.lock:
            self._require_ready()
            if "history" in self.family_errors:
                raise ServiceError("StateCorrupt", self.family_errors["history"])
            entries = list(self.history.get(identity, []))
        created = []
        try:
            result = []
            for item in entries:
                payload = self.stored_preview(
                    item.sha256,
                    partial(HistoryStore(self.manager.store).read_entry_bytes, item),
                )
                asset = self.asset(payload, 128, 128, owner)
                created.append(asset)
                result.append((item.sha256, item.source[:255], timestamp(item.captured_at), asset))
            return result
        except BaseException:
            for path in created:
                self.dispose_resource(path)
            raise

    def sets_page(self, cursor: str, limit: int) -> tuple[Any, ...]:
        with self.lock:
            self._require_ready()
            if "sets" in self.family_errors:
                raise ServiceError("StateCorrupt", self.family_errors["sets"])
            if any(item.error for item in self.sets):
                raise ServiceError("StateCorrupt", "One or more saved sets cannot be read")
            rows = [
                (item.name, item.name, item.items or 0, timestamp(item.created_at))
                for item in self.sets
            ]
            return self._page(rows, cursor, limit, "sets")

    def health_resource(self, owner: str) -> str:
        with self.lock:
            self._require_ready()
            if "health" in self.family_errors:
                raise ServiceError("StateCorrupt", self.family_errors["health"])
            status = self.health
            maintenance, automation = status["maintenance"], status["automation"]
            counts = Counter(row["properties"]["Status"] for row in self.catalog.values())
            properties = dict(
                ObservedAtMs=timestamp(status["checked_at"]),
                StateSchema=STATE_SCHEMA_VERSION,
                AttentionNeeded=status["attention_needed"],
                HealthComplete=status["health_complete"],
                LastDiscoveryAtMs=self.last_discovery_ms,
                MaintenanceState=maintenance["state"],
                LastMaintenanceAtMs=timestamp(maintenance["checked_at"]),
                NextMaintenanceAtMs=timestamp(automation.get("next_maintenance")),
                AutomationState=automation["state"],
                AutomationIssues=[
                    ("automation", "warning", str(problem)[:4096])
                    for problem in automation["problems"][:100]
                ],
                ManagedCount=sum(row["properties"]["Managed"] for row in self.catalog.values()),
                ActiveCount=counts["active"],
                DriftedCount=counts["drifted"],
                MissingCount=counts["missing"],
                OrphanedCount=counts["orphaned"],
                ReviewCount=maintenance["review_needed"],
                RestartNeeded=status["restart"]["restart_needed"],
            )
            return self.resource(HEALTH, properties, owner, maintenance)
