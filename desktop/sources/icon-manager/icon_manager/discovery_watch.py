"""Read-only change detection for launcher discovery, independent of GTK.

Native watches provide low latency. This snapshot also supports a bounded
fallback when watches are unavailable, events are lost, or roots appear later.
"""
from __future__ import annotations

from collections.abc import Iterable
from pathlib import Path

Fingerprint = tuple[int, int, int, int, int] | None
Snapshot = dict[Path, Fingerprint]


def _fingerprint(path: Path) -> Fingerprint:
    try:
        stat = path.stat()
    except OSError:
        return None
    return (
        stat.st_dev, stat.st_ino, stat.st_size,
        stat.st_mtime_ns, stat.st_ctime_ns,
    )


def discovery_snapshot(
    roots: Iterable[Path],
    files: Iterable[Path] = (),
) -> tuple[Snapshot, set[Path]]:
    """Capture recursive launchers and explicit state/artwork dependencies.

    Watch the nearest existing parent of a missing root so a first app install
    can establish the real watch. Never recurse through directory symlinks.
    Reading a discovered desktop-file symlink matches normal XDG discovery.
    """
    snapshot: Snapshot = {}
    watches: set[Path] = set()

    def watch_parent(path: Path) -> None:
        while not path.is_dir() and path != path.parent:
            path = path.parent
        if path.is_dir():
            watches.add(path)

    for root in roots:
        snapshot[root] = _fingerprint(root)
        watch_parent(root)
        if not root.is_dir():
            continue
        try:
            for path in root.rglob("*"):
                if path.is_dir() and not path.is_symlink():
                    watches.add(path)
                    snapshot[path] = _fingerprint(path)
                elif path.suffix in {".desktop", ".service"}:
                    snapshot[path] = _fingerprint(path)
        except OSError:
            # Retain the partial snapshot; a later pass retries the tree.
            continue
    for path in files:
        snapshot[path] = _fingerprint(path)
        watch_parent(path.parent)
    return snapshot, watches
