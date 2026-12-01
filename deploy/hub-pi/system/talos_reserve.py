#!/usr/bin/env python3
"""Keeps disk space in reserve for alerts (ADR 0021). A full disk means no alarm.

systemd runs this every minute, as root. While there is plenty of room it keeps a file that takes up
space. When room runs out it deletes the file, so the hub can keep recording alerts while someone
clears the disk. Health has been reporting `disk_low` since 512 MiB; this acts far below that.
"""

from __future__ import annotations

import os
import pathlib
import shutil
import sys
from typing import Callable

MIB = 1024 * 1024
RESERVE_BYTES = 256 * MIB
RELEASE_BELOW = 128 * MIB
# Only made when there is this much room even after it, so it never causes disk_low itself and
# isn't made again as soon as it has been released.
CREATE_ABOVE = RESERVE_BYTES + 1024 * MIB


def keep_reserve(path: pathlib.Path, free: int,
                 allocate: Callable[[int, int, int], None]) -> str:
    """Returns what it did: "", "released" or "created"."""
    # Left by a power cut while the file was being made.
    partial = path.with_suffix(".partial")
    partial.unlink(missing_ok=True)
    if path.exists():
        if free >= RELEASE_BELOW:
            return ""
        path.unlink()
        return "released"
    if free < CREATE_ABOVE:
        return ""
    fd = os.open(partial, os.O_WRONLY | os.O_CREAT | os.O_EXCL, 0o600)
    try:
        # Really takes the blocks: a sparse file would hold nothing back.
        allocate(fd, 0, RESERVE_BYTES)
        os.fsync(fd)
    except OSError:
        partial.unlink(missing_ok=True)
        raise
    finally:
        os.close(fd)
    os.replace(partial, path)
    return "created"


def main() -> int:
    # Its own root-only folder: nothing the hub's user controls. It must be on
    # the same filesystem as the hub's database, or it would reserve nothing.
    path, hub = pathlib.Path("/var/lib/talos-reserve/reserve"), pathlib.Path("/var/lib/talos")
    if path.parent.stat().st_dev != hub.stat().st_dev:
        print("the reserve is not on the hub's filesystem", file=sys.stderr)
        return 1
    did = keep_reserve(path, shutil.disk_usage(hub).free, os.posix_fallocate)
    if did == "released":
        print("DISK ALMOST FULL: the reserve was released. Free some space now.", file=sys.stderr)
    elif did:
        print("reserve created")
    return 0


if __name__ == "__main__":
    sys.exit(main())
