#!/usr/bin/env python3
"""CI gates for the sensor's flash: the frozen layout, and room in every slot (ADR 0021 stage 1d).

    check_flash.py layout <partitions.csv> <sdkconfig>...
    check_flash.py efuse-test-layout <partitions_efuse_test.csv> <sdkconfig>...
    check_flash.py size app|recovery <image.bin>...

A wrong layout, or an image that outgrows its slot, can't be fixed over the air.
"""

from __future__ import annotations

import os
import sys

TABLE_OFFSET = 0xF000
FLASH_SIZE = 0x400000
# name, type, subtype, offset, size, flags. Never change a line once a board has been provisioned.
LAYOUT = [
    ("nvs", "data", "nvs", 0x10000, 0x10000, ""),
    ("otadata", "data", "ota", 0x20000, 0x2000, ""),
    ("phy_init", "data", "phy", 0x22000, 0x1000, ""),
    ("talos_id", "data", "nvs", 0x23000, 0x4000, ""),
    ("ota_proof", "data", "0x40", 0x27000, 0x8000, "encrypted"),
    ("ota_0", "app", "ota_0", 0x30000, 0x180000, ""),
    ("ota_1", "app", "ota_1", 0x1B0000, 0x180000, ""),
    ("ota_2", "app", "ota_2", 0x330000, 0xD0000, ""),
]
# The bench-only table with emulated eFuses: nothing else may differ.
EFUSE_TEST_LAYOUT = [
    row for old in LAYOUT for row in (
        [("ota_proof", "data", "0x40", 0x27000, 0x6000, "encrypted"),
         ("emul_efuse", "data", "efuse", 0x2D000, 0x2000, "")] if old[0] == "ota_proof" else [old])
]
EMULATION = ("CONFIG_BOOTLOADER_EFUSE_SECURE_VERSION_EMULATE=y", "CONFIG_EFUSE_VIRTUAL=y")
SLOT = {"app": 0x180000, "recovery": 0xD0000}
SIGNATURE = 4096    # Secure Boot v2 adds this after the image
MIN_FREE = 0.15     # of the slot (bench test S-M13)


def read_layout(text: str) -> list[tuple]:
    rows = []
    for line in text.splitlines():
        line = line.split("#", 1)[0].strip()
        if not line:
            continue
        f = [x.strip() for x in line.split(",")]
        f += [""] * (6 - len(f))
        rows.append((f[0], f[1], f[2], int(f[3], 0), int(f[4], 0), f[5]))
    return rows


def layout_problems(rows: list[tuple], expected: list[tuple] = LAYOUT) -> list[str]:
    problems = []
    if rows != expected:
        problems.append("the layout is frozen and this one is different: "
                        f"{[r for r in rows if r not in expected] or 'lines are missing or moved'}")
    end = TABLE_OFFSET + 0x1000
    for name, kind, _, offset, size, _ in rows:
        if offset < end:
            problems.append(f"{name} overlaps what is before it")
        if kind == "app" and (offset % 0x10000 or size % 0x10000):
            problems.append(f"{name} must start and end on a 64 KiB boundary (Secure Boot)")
        end = offset + size
    if end > FLASH_SIZE:
        problems.append("the layout is bigger than the flash")
    return problems


def sdkconfig_problems(text: str, emulated: bool = False) -> list[str]:
    want = [f"CONFIG_PARTITION_TABLE_OFFSET=0x{TABLE_OFFSET:X}",
            'CONFIG_ESPTOOLPY_FLASHSIZE="4MB"', "CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE=y"]
    lines = {line.lower() for line in text.splitlines()}
    problems = [f"missing {w}" for w in want if w.lower() not in lines]
    for option in EMULATION:
        if (option.lower() in lines) != emulated:
            problems.append(f"{option} must be {'on' if emulated else 'OFF: it disables real anti-rollback'}")
    return problems


def size_problem(kind: str, size: int) -> str:
    slot = SLOT[kind]
    free = (slot - size - SIGNATURE) / slot
    return "" if free >= MIN_FREE else (f"{size} bytes leaves {free:.0%} of the {kind} slot free; "
                                        f"it needs {MIN_FREE:.0%}")


def main(argv: list[str]) -> int:
    problems = []
    if len(argv) >= 3 and argv[0] in ("layout", "efuse-test-layout"):
        emulated = argv[0] == "efuse-test-layout"
        with open(argv[1]) as f:
            problems += layout_problems(read_layout(f.read()),
                                        EFUSE_TEST_LAYOUT if emulated else LAYOUT)
        for path in argv[2:]:
            with open(path) as f:
                problems += [f"{path}: {p}" for p in sdkconfig_problems(f.read(), emulated)]
    elif len(argv) >= 3 and argv[0] == "size" and argv[1] in SLOT:
        for path in argv[2:]:
            size = os.path.getsize(path)
            print(f"{path}: {size} bytes of a {SLOT[argv[1]]} byte slot")
            problem = size_problem(argv[1], size)
            problems += [f"{path}: {problem}"] if problem else []
    else:
        print(__doc__, file=sys.stderr)
        return 2
    for p in problems:
        print(f"FAILED: {p}", file=sys.stderr)
    return 1 if problems else 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
