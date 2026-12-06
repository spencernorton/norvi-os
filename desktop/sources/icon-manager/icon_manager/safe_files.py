"""Bounded no-follow reads for files that influence launcher safety."""
from __future__ import annotations

import errno
import os
import stat
from pathlib import Path

MAX_INSPECTED_FILE_BYTES = 1024 * 1024


def read_regular_file_no_follow(
    path: Path,
    *,
    max_bytes: int = MAX_INSPECTED_FILE_BYTES,
    label: str = "inspected file",
) -> tuple[bytes, int]:
    """Return bytes and mode for one bounded regular file without following it.

    ``O_NONBLOCK`` prevents a special file substituted at ``path`` from hanging
    the process before ``fstat`` can reject it.  The size check avoids needless
    reads while the bounded read also handles a file that grows after ``fstat``.
    """

    if max_bytes < 0:
        raise ValueError("max_bytes must be non-negative")
    flags = (
        os.O_RDONLY
        | getattr(os, "O_CLOEXEC", 0)
        | getattr(os, "O_NOFOLLOW", 0)
        | getattr(os, "O_NONBLOCK", 0)
    )
    descriptor = os.open(path, flags)
    try:
        metadata = os.fstat(descriptor)
        if not stat.S_ISREG(metadata.st_mode):
            raise OSError(errno.EINVAL, f"{label} is not a regular file", path)
        if metadata.st_size > max_bytes:
            raise OSError(
                errno.EFBIG,
                f"{label} exceeds the {max_bytes}-byte safety limit",
                path,
            )
        with os.fdopen(descriptor, "rb", closefd=True) as stream:
            descriptor = -1
            data = stream.read(max_bytes + 1)
        if len(data) > max_bytes:
            raise OSError(
                errno.EFBIG,
                f"{label} exceeds the {max_bytes}-byte safety limit",
                path,
            )
        return data, stat.S_IMODE(metadata.st_mode)
    finally:
        if descriptor >= 0:
            os.close(descriptor)


__all__ = ["MAX_INSPECTED_FILE_BYTES", "read_regular_file_no_follow"]
