#!/usr/bin/env python3
"""Prints the version in an ESP32 app image: what the node's updater compares (esp_app_desc_t).

    app_version.py <app.bin> [expected]      # with `expected`, fails if it's different
"""

import sys

# After the 24-byte image header and the 8-byte first segment header come a
# magic word, secure_version, 8 reserved bytes, then 32 bytes of version text.
DESC, MAGIC = 32, 0xABCD5432


def app_version(image: bytes) -> str:
    if len(image) < DESC + 48 or image[0] != 0xE9:
        raise ValueError("not an app image")
    if int.from_bytes(image[DESC:DESC + 4], "little") != MAGIC:
        raise ValueError("the image has no app description")
    return image[DESC + 16:DESC + 48].split(b"\0", 1)[0].decode("ascii", "replace")


if __name__ == "__main__":
    if len(sys.argv) not in (2, 3):
        sys.exit(__doc__)
    with open(sys.argv[1], "rb") as f:
        version = app_version(f.read(DESC + 48))
    print(version)
    if len(sys.argv) == 3 and version != sys.argv[2]:
        sys.exit(f"expected version {sys.argv[2]}")
