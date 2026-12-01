#!/usr/bin/env python3
"""Prints the version in an ESP32 app image: what the node's updater compares (esp_app_desc_t).

    app_version.py <app.bin> [expected]      # with `expected`, fails if it's different
    app_version.py --same-secure-version <app.bin> <recovery.bin>

The last one is for anti-rollback. A recovery image with a higher secure version than the apps could
lock them all out for good; one with a lower version could not start.
"""

from __future__ import annotations

import sys

# After the 24-byte image header and the 8-byte first segment header come a
# magic word, secure_version, 8 reserved bytes, then 32 bytes of version text.
DESC, MAGIC = 32, 0xABCD5432


def describe(image: bytes) -> tuple[str, int]:
    """(version text, secure version)"""
    if len(image) < DESC + 48 or image[0] != 0xE9:
        raise ValueError("not an app image")
    if int.from_bytes(image[DESC:DESC + 4], "little") != MAGIC:
        raise ValueError("the image has no app description")
    version = image[DESC + 16:DESC + 48].split(b"\0", 1)[0].decode("ascii", "replace")
    return version, int.from_bytes(image[DESC + 4:DESC + 8], "little")


def app_version(image: bytes) -> str:
    return describe(image)[0]


def read(path: str) -> bytes:
    with open(path, "rb") as f:
        return f.read(DESC + 48)


def main(argv: list[str]) -> int:
    if len(argv) == 3 and argv[0] == "--same-secure-version":
        app, recovery = (describe(read(path))[1] for path in argv[1:])
        print(f"secure version: app {app}, recovery {recovery}")
        if app != recovery:
            print("FAILED: they must be the same", file=sys.stderr)
            return 1
        return 0
    if len(argv) not in (1, 2):
        print(__doc__, file=sys.stderr)
        return 2
    version = app_version(read(argv[0]))
    print(version)
    if len(argv) == 2 and version != argv[1]:
        print(f"FAILED: expected version {argv[1]}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
