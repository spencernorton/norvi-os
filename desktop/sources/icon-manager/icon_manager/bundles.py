"""Portable backup bundles: managed artwork plus stable application IDs.

A bundle is a zip holding one ``manifest.json`` and content-addressed
PNG artwork. It carries no launcher files and no absolute paths, so it
can move between machines: import matches on the desktop-file ID, the
one identity that is stable across installs.

Bundles are untrusted input. Inspection is strict — bounded sizes, an
allowlist of member names, no links, hash verification — and import is
always previewed first. Applying goes through the ordinary apply
transaction (so prior artwork lands in history and remains undoable)
and refuses to overwrite a launcher edited outside Icon Manager.
"""
from __future__ import annotations

import contextlib
import json
import os
import re
import stat
import tempfile
import zipfile
import zlib
from collections.abc import Iterator, Mapping, Sequence
from dataclasses import dataclass
from pathlib import Path
from typing import Any, TextIO

from . import __version__
from .entries import Entry, scan_all
from .history import sha256_bytes
from .overrides import OverrideManager, ReconciliationStatus, _Mutation
from .safe_files import read_regular_file_no_follow
from .state import StateError, atomic_write, utc_now

BUNDLE_FORMAT = "icon-manager-bundle"
MAX_BUNDLE_BYTES = 256 * 1024 * 1024
MAX_MEMBERS = 1000
MAX_ITEMS = 1000
MAX_MEMBER_BYTES = 64 * 1024 * 1024
MAX_MANIFEST_BYTES = 8 * 1024 * 1024
MAX_TOTAL_BYTES = 512 * 1024 * 1024
_ARTWORK_RE = re.compile(r"^artwork/([0-9a-f]{64})\.png$")
_DESKTOP_ID_RE = re.compile(r"^[A-Za-z0-9_][A-Za-z0-9_.\-]{0,254}$")
try:
    import lzma

    _DECOMPRESS_ERRORS: tuple[type[Exception], ...] = (
        zlib.error,
        lzma.LZMAError,
    )
except ImportError:  # pragma: no cover - lzma is present on supported hosts
    _DECOMPRESS_ERRORS = (zlib.error,)
_MEMBER_READ_ERRORS: tuple[type[BaseException], ...] = (
    OSError,
    RuntimeError,
    EOFError,
    zipfile.BadZipFile,
    zipfile.LargeZipFile,
    *_DECOMPRESS_ERRORS,
)


class BundleError(RuntimeError):
    """Bundle failure that must be shown to the user."""


@dataclass(frozen=True)
class BundleItem:
    desktop_id: str
    sha256: str
    original_icon: str


@dataclass(frozen=True)
class BundleManifest:
    created_at: str
    app_version: str
    items: tuple[BundleItem, ...]


@dataclass(frozen=True)
class ImportPlanItem:
    desktop_id: str
    action: str  # apply | unchanged | conflict | not_installed
    detail: str


def export_bundle(
    manager: OverrideManager,
    destination: Path,
    *,
    desktop_ids: Sequence[str] | None = None,
    expected_destination_sha256: str | None = None,
) -> BundleManifest:
    """Write every (or the selected) managed icon(s) to ``destination``."""

    loaded = manager.store.load()
    records = loaded.records
    if desktop_ids is None:
        selected = sorted(records)
    else:
        # Repeated IDs would write a manifest the reader rejects as
        # duplicated; each application is exported once.
        selected = list(
            dict.fromkeys(item for item in desktop_ids if item in records)
        )
    if desktop_ids is not None:
        missing = [item for item in desktop_ids if item not in records]
        if missing:
            raise BundleError(
                "not managed, cannot export: " + ", ".join(sorted(missing))
            )
    if not selected:
        raise BundleError("no managed icons to export")
    # Export must never publish a bundle its own reader would reject,
    # and limits bite during collection so an oversized selection is
    # refused before it is fully retained in memory.
    if len(selected) > MAX_ITEMS:
        raise BundleError(
            f"too many icons to export safely (limit {MAX_ITEMS})"
        )
    items: list[BundleItem] = []
    payloads: dict[str, bytes] = {}
    retained_bytes = 0
    for desktop_id in selected:
        record = records[desktop_id]
        managed = manager._safe_managed_path(Path(record.managed_icon_path))
        try:
            data, _mode = read_regular_file_no_follow(
                managed, max_bytes=MAX_MEMBER_BYTES, label="managed icon"
            )
        except OSError as exc:
            raise BundleError(
                f"managed artwork for {desktop_id!r} is unreadable: {exc}"
            ) from exc
        digest = sha256_bytes(data)
        if record.managed_image_sha256 and digest != record.managed_image_sha256:
            raise BundleError(
                f"managed artwork for {desktop_id!r} does not match its "
                "recorded hash; repair it before exporting"
            )
        if digest not in payloads:
            if len(payloads) + 2 > MAX_MEMBERS:
                raise BundleError(
                    "too much distinct artwork to export safely "
                    f"(limit {MAX_MEMBERS})"
                )
            if retained_bytes + len(data) > MAX_TOTAL_BYTES:
                raise BundleError(
                    "managed artwork exceeds the bundle size limit"
                )
            payloads[digest] = data
            retained_bytes += len(data)
        items.append(BundleItem(desktop_id, digest, record.original_icon))
    manifest = BundleManifest(utc_now(), __version__, tuple(items))
    document = {
        "format": BUNDLE_FORMAT,
        "version": 1,
        "created_at": manifest.created_at,
        "app_version": manifest.app_version,
        "items": [
            {
                "desktop_id": item.desktop_id,
                "file": f"artwork/{item.sha256}.png",
                "sha256": item.sha256,
                "original_icon": item.original_icon,
            }
            for item in items
        ],
    }
    destination.parent.mkdir(parents=True, exist_ok=True)
    fd, temporary_name = tempfile.mkstemp(
        prefix=f".{destination.name}.", suffix=".tmp", dir=destination.parent
    )
    os.close(fd)
    temporary = Path(temporary_name)
    try:
        with zipfile.ZipFile(temporary, "w", zipfile.ZIP_DEFLATED) as archive:
            archive.writestr(
                "manifest.json",
                json.dumps(document, indent=2, sort_keys=True) + "\n",
            )
            for digest in sorted(payloads):
                archive.writestr(f"artwork/{digest}.png", payloads[digest])
        # Publish only after the exact reader accepts the finished
        # archive; any failure leaves an existing destination intact.
        if temporary.stat().st_size > MAX_BUNDLE_BYTES:
            raise BundleError("bundle exceeds the 256 MiB safety limit")
        inspect_bundle(temporary)
        if expected_destination_sha256 is None:
            atomic_write(destination, temporary.read_bytes(), 0o600)
        else:
            manager._run_transaction([_Mutation(
                destination, temporary.read_bytes(), 0o600, "after_set",
                expected_sha256=expected_destination_sha256, max_bytes=MAX_BUNDLE_BYTES,
            )])
    finally:
        temporary.unlink(missing_ok=True)
    return manifest


def _central_directory_bounds(
    descriptor: int, size: int
) -> tuple[int, int, int] | None:
    """(offset, byte size, declared entries) from the ZIP trailer.

    ``zipfile`` parses the whole central directory on construction —
    by byte size, not by the declared count — so both the declared
    count and the directory location are read from the bounded
    trailer first. ``None`` means unparseable here; construction
    will report it.
    """

    try:
        tail_size = min(size, 22 + 0xFFFF)
        tail = os.pread(descriptor, tail_size, size - tail_size)
        # Find the EOCD whose comment length accounts for the rest.
        position = tail.rfind(b"PK\x05\x06")
        while position >= 0:
            if position + 22 <= len(tail):
                comment = int.from_bytes(
                    tail[position + 20 : position + 22], "little"
                )
                if position + 22 + comment == len(tail):
                    break
            position = tail.rfind(b"PK\x05\x06", 0, position)
        if position < 0:
            return None
        entries = int.from_bytes(tail[position + 10 : position + 12], "little")
        cd_size = int.from_bytes(tail[position + 12 : position + 16], "little")
        cd_offset = int.from_bytes(tail[position + 16 : position + 20], "little")
        if entries == 0xFFFF or cd_size == 0xFFFFFFFF or cd_offset == 0xFFFFFFFF:
            # This format's limits (1000 members, 256 MiB) never need
            # ZIP64; refuse its extra offset indirection outright.
            raise BundleError("bundle uses an unsupported ZIP64 layout")
        eocd_position = size - tail_size + position
        # ZipFile locates the directory by adjusting for prepended data,
        # which places it immediately before the EOCD record. Trusting
        # the declared offset alone would let a forged offset skip the
        # preflight walk entirely.
        physical_offset = eocd_position - cd_size
        if physical_offset < 0:
            raise BundleError("bundle directory is inconsistent")
        return physical_offset, cd_size, entries
    except OSError:
        return None


def _check_central_directory(descriptor: int, size: int) -> None:
    """Reject archives whose actual record count exceeds the limit.

    Walks fixed-size record headers only (variable fields are skipped
    by offset), so the preflight itself is bounded by the limit.
    """

    bounds = _central_directory_bounds(descriptor, size)
    if bounds is None:
        return
    cd_offset, cd_size, declared = bounds
    if declared > MAX_MEMBERS:
        raise BundleError("bundle has too many entries")
    position = cd_offset
    end = cd_offset + cd_size
    count = 0
    try:
        while position + 46 <= end:
            header = os.pread(descriptor, 46, position)
            if len(header) != 46 or header[:4] != b"PK\x01\x02":
                raise BundleError("bundle directory is inconsistent")
            # Only the exporter's own methods are accepted. In
            # particular LZMA lets the archive dictate decoder memory
            # (dictionary size) before any output cap can apply.
            method = int.from_bytes(header[10:12], "little")
            if method not in (zipfile.ZIP_STORED, zipfile.ZIP_DEFLATED):
                raise BundleError("bundle uses unsupported compression")
            name = int.from_bytes(header[28:30], "little")
            extra = int.from_bytes(header[30:32], "little")
            comment = int.from_bytes(header[32:34], "little")
            position += 46 + name + extra + comment
            count += 1
            if count > MAX_MEMBERS:
                raise BundleError("bundle has too many entries")
    except OSError:
        return
    if position != end or count != declared:
        raise BundleError("bundle directory is inconsistent")


@contextlib.contextmanager
def _open_bundle(path: Path) -> Iterator[zipfile.ZipFile]:
    """Open a bundle once, preflighting the very file that gets parsed."""

    if path.is_symlink():
        raise BundleError("refusing to open a bundle through a symlink")
    try:
        # NONBLOCK so a FIFO/device path can never hang the open; the
        # regular-file requirement is then proven on this descriptor.
        descriptor = os.open(
            path,
            os.O_RDONLY | os.O_NOFOLLOW | os.O_CLOEXEC | os.O_NONBLOCK,
        )
    except OSError as exc:
        raise BundleError(f"cannot read bundle: {exc}") from exc
    try:
        stream = os.fdopen(descriptor, "rb")
    except OSError as exc:
        os.close(descriptor)
        raise BundleError(f"cannot read bundle: {exc}") from exc
    try:
        info = os.fstat(descriptor)
        if not stat.S_ISREG(info.st_mode):
            raise BundleError("bundle is not a regular file")
        size = info.st_size
        if size > MAX_BUNDLE_BYTES:
            raise BundleError("bundle exceeds the 256 MiB safety limit")
        _check_central_directory(descriptor, size)
        stream.seek(0)
        try:
            archive = zipfile.ZipFile(stream)
        except (OSError, zipfile.BadZipFile, zipfile.LargeZipFile) as exc:
            raise BundleError(f"not a readable bundle: {exc}") from exc
        try:
            yield archive
        finally:
            archive.close()
    finally:
        stream.close()


def _read_member(
    archive: zipfile.ZipFile, info: zipfile.ZipInfo, limit: int
) -> bytes:
    """Read one member with a hard cap, ignoring its declared size.

    A crafted archive can understate ``file_size`` in the central
    directory, so the decompressed stream itself is bounded and the
    result must match the declared size exactly.
    """

    if info.compress_type not in (zipfile.ZIP_STORED, zipfile.ZIP_DEFLATED):
        raise BundleError("bundle uses unsupported compression")
    chunks: list[bytes] = []
    total = 0
    try:
        with archive.open(info) as stream:
            while True:
                chunk = stream.read(1024 * 1024)
                if not chunk:
                    break
                total += len(chunk)
                if total > limit:
                    raise BundleError("bundle member exceeds the size limit")
                chunks.append(chunk)
    except BundleError:
        raise
    except _MEMBER_READ_ERRORS as exc:
        raise BundleError(f"bundle member is unreadable: {exc}") from exc
    data = b"".join(chunks)
    if len(data) != info.file_size:
        raise BundleError("bundle member size does not match its directory entry")
    return data


def inspect_bundle(path: Path) -> BundleManifest:
    """Validate a bundle completely without extracting anything to disk."""

    with _open_bundle(path) as archive:
        infos = archive.infolist()
        if len(infos) > MAX_MEMBERS:
            raise BundleError("bundle has too many members")
        total = 0
        artwork: dict[str, zipfile.ZipInfo] = {}
        manifest_info: zipfile.ZipInfo | None = None
        for info in infos:
            if info.is_dir():
                continue
            mode = (info.external_attr >> 16) & 0o170000
            if mode == stat.S_IFLNK:
                raise BundleError("bundle contains a symbolic link")
            if info.file_size > MAX_MEMBER_BYTES:
                raise BundleError("bundle member exceeds the size limit")
            total += info.file_size
            if total > MAX_TOTAL_BYTES:
                raise BundleError("bundle contents exceed the total size limit")
            if info.filename == "manifest.json":
                manifest_info = info
                continue
            match = _ARTWORK_RE.fullmatch(info.filename)
            if match is None:
                raise BundleError(f"unexpected bundle member: {info.filename!r}")
            artwork[match.group(1)] = info
        if manifest_info is None:
            raise BundleError("bundle has no manifest.json")
        if manifest_info.file_size > MAX_MANIFEST_BYTES:
            raise BundleError("bundle manifest exceeds the size limit")
        try:
            raw = json.loads(
                _read_member(archive, manifest_info, MAX_MANIFEST_BYTES).decode(
                    "utf-8"
                )
            )
        except (KeyError, UnicodeError, ValueError) as exc:
            raise BundleError(f"bundle manifest is unreadable: {exc}") from exc
        if not isinstance(raw, Mapping) or raw.get("format") != BUNDLE_FORMAT:
            raise BundleError("bundle manifest has an unknown format")
        if raw.get("version") != 1:
            raise BundleError("bundle manifest version is unsupported")
        raw_items = raw.get("items")
        if not isinstance(raw_items, list) or not raw_items:
            raise BundleError("bundle contains no icons")
        if len(raw_items) > MAX_ITEMS:
            raise BundleError("bundle manifest has too many items")
        items: list[BundleItem] = []
        seen: set[str] = set()
        verified: set[str] = set()
        for raw_item in raw_items:
            if not isinstance(raw_item, Mapping):
                raise BundleError("bundle manifest item is malformed")
            desktop_id = raw_item.get("desktop_id")
            digest = raw_item.get("sha256")
            if (
                not isinstance(desktop_id, str)
                or not _DESKTOP_ID_RE.fullmatch(desktop_id)
                or desktop_id in seen
            ):
                raise BundleError("bundle manifest has an invalid desktop ID")
            if not isinstance(digest, str) or digest not in artwork:
                raise BundleError(
                    f"bundle is missing artwork for {desktop_id!r}"
                )
            if raw_item.get("file") != f"artwork/{digest}.png":
                raise BundleError("bundle manifest file path does not match hash")
            # Many items may share one blob; decompress and hash it once
            # so total untrusted-input work stays bounded by member count.
            if digest not in verified:
                data = _read_member(archive, artwork[digest], MAX_MEMBER_BYTES)
                if sha256_bytes(data) != digest:
                    raise BundleError(
                        f"artwork for {desktop_id!r} fails hash verification"
                    )
                verified.add(digest)
            seen.add(desktop_id)
            items.append(
                BundleItem(
                    desktop_id, digest, str(raw_item.get("original_icon", ""))
                )
            )
        return BundleManifest(
            str(raw.get("created_at", "")),
            str(raw.get("app_version", "")),
            tuple(items),
        )


def read_bundle_artwork(path: Path, sha256: str) -> bytes:
    with _open_bundle(path) as archive:
        try:
            info = archive.getinfo(f"artwork/{sha256}.png")
        except KeyError as exc:
            raise BundleError("bundle artwork member is missing") from exc
        data = _read_member(archive, info, MAX_MEMBER_BYTES)
    if sha256_bytes(data) != sha256:
        raise BundleError("bundle artwork failed verification")
    return data


def preview_import(
    manager: OverrideManager,
    manifest: BundleManifest,
    entries: Sequence[Entry] | None = None,
) -> list[ImportPlanItem]:
    """Classify every bundle item against current state; changes nothing."""

    available = list(
        scan_all(directories=manager.application_dirs)
        if entries is None
        else entries
    )
    installed = {entry.desktop_id for entry in available}
    reconciled = {
        item.desktop_id: item for item in manager.reconcile(available)
    }
    plan: list[ImportPlanItem] = []
    for item in manifest.items:
        if item.desktop_id not in installed:
            plan.append(
                ImportPlanItem(
                    item.desktop_id, "not_installed", "application not found"
                )
            )
            continue
        current = reconciled.get(item.desktop_id)
        if current is not None and current.externally_edited:
            plan.append(
                ImportPlanItem(
                    item.desktop_id,
                    "conflict",
                    "launcher edited outside Icon Manager",
                )
            )
            continue
        if (
            current is not None
            and current.status is ReconciliationStatus.ACTIVE
            and current.record.managed_image_sha256 == item.sha256
        ):
            plan.append(
                ImportPlanItem(
                    item.desktop_id, "unchanged", "already using this icon"
                )
            )
            continue
        plan.append(
            ImportPlanItem(item.desktop_id, "apply", "icon will be applied")
        )
    return plan


def apply_bundle(
    manager: OverrideManager,
    path: Path,
    entries: Sequence[Entry] | None = None,
) -> list[dict[str, Any]]:
    """Apply a bundle; conflicts are skipped, never overwritten."""

    manifest = inspect_bundle(path)
    available = list(
        scan_all(directories=manager.application_dirs)
        if entries is None
        else entries
    )
    # Re-preview under current conditions rather than trusting a stale plan.
    current_plan = preview_import(manager, manifest, available)
    by_entry = {entry.desktop_id: entry for entry in available}
    by_item = {item.desktop_id: item for item in manifest.items}
    artwork_cache: dict[str, bytes] = {}
    results: list[dict[str, Any]] = []
    for planned in current_plan:
        if planned.action != "apply":
            results.append(
                {
                    "desktop_id": planned.desktop_id,
                    "action": planned.action,
                    "detail": planned.detail,
                }
            )
            continue
        item = by_item[planned.desktop_id]
        temporary: Path | None = None
        try:
            if item.sha256 not in artwork_cache:
                artwork_cache[item.sha256] = read_bundle_artwork(
                    path, item.sha256
                )
            data = artwork_cache[item.sha256]
            manager.store.data_dir.mkdir(parents=True, exist_ok=True)
            descriptor, temporary_name = tempfile.mkstemp(
                prefix=".bundle-import-",
                suffix=".png",
                dir=manager.store.data_dir,
            )
            temporary = Path(temporary_name)
            try:
                stream = os.fdopen(descriptor, "wb")
            except OSError:
                os.close(descriptor)
                raise
            with stream:
                stream.write(data)
            manager.apply_override(by_entry[planned.desktop_id], temporary)
        except Exception as exc:  # Per-app isolation: report and continue.
            results.append(
                {
                    "desktop_id": planned.desktop_id,
                    "action": "failed",
                    "detail": str(exc),
                }
            )
        else:
            # History retention is best-effort inside apply; never claim
            # it happened when the manager reported it did not.
            result: dict[str, Any] = {
                "desktop_id": planned.desktop_id,
                "action": "applied",
                "detail": "icon applied",
            }
            history_warnings = [
                warning
                for warning in manager.last_warnings
                if "history" in warning
            ]
            if history_warnings:
                result["warning"] = "; ".join(history_warnings)
            results.append(result)
        finally:
            if temporary is not None:
                temporary.unlink(missing_ok=True)
    return results


def summarize_results(
    results: Sequence[Mapping[str, Any]],
    success_actions: Sequence[str] = ("applied",),
) -> dict[str, Any]:
    """Split bulk results so failures are never reported as plain skips."""

    succeeded = [i for i in results if i["action"] in success_actions]
    failed = [i for i in results if i["action"] == "failed"]
    skipped = [
        i
        for i in results
        if i["action"] not in success_actions and i["action"] != "failed"
    ]
    return {
        "succeeded": succeeded,
        "failed": failed,
        "skipped": skipped,
        "complete": not failed and not skipped,
    }


def run_backup_command(
    action: str,
    path: Path,
    *,
    json_output: bool = False,
    output: TextIO,
    manager: OverrideManager | None = None,
) -> int:
    """Headless ``backup export|preview|import`` driver."""

    manager = manager or OverrideManager()
    try:
        if action == "export":
            manifest = export_bundle(manager, path)
            payload: dict[str, Any] = {
                "action": "export",
                "path": str(path),
                "items": [item.desktop_id for item in manifest.items],
            }
            code = 0
        elif action == "preview":
            manifest = inspect_bundle(path)
            plan = preview_import(manager, manifest)
            payload = {
                "action": "preview",
                "path": str(path),
                "plan": [
                    {
                        "desktop_id": item.desktop_id,
                        "action": item.action,
                        "detail": item.detail,
                    }
                    for item in plan
                ],
            }
            code = 0
        elif action == "import":
            results = apply_bundle(manager, path)
            payload = {"action": "import", "path": str(path), "results": results}
            code = (
                1
                if any(
                    item["action"] in {"conflict", "failed"} for item in results
                )
                else 0
            )
        else:  # pragma: no cover - argparse restricts the choices
            raise BundleError(f"unknown backup action {action!r}")
    except (BundleError, OSError, ValueError, StateError) as exc:
        payload = {"action": action, "error": str(exc)}
        code = 1
    if json_output:
        json.dump(payload, output, indent=2, sort_keys=True)
        output.write("\n")
    elif "error" in payload:
        output.write(f"Backup {action} failed: {payload['error']}\n")
    elif action == "export":
        output.write(
            f"Exported {len(payload['items'])} icon(s) to {path}\n"
        )
    else:
        key = "plan" if action == "preview" else "results"
        for item in payload[key]:
            output.write(
                f"{item['desktop_id']}: {item['action']} ({item['detail']})\n"
            )
            if item.get("warning"):
                output.write(f"  warning: {item['warning']}\n")
    return code
