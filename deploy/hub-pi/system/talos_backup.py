#!/usr/bin/env python3
"""Writes an encrypted backup of the hub to stdout (ADR 0021). Runs as root on the Pi.

    talos_backup.py > hub.tar.age

It holds a consistent copy of the database and everything in /etc/talos (configuration, device keys
and the Thread dataset), and is encrypted on the Pi to the owner's public key in
/etc/talos/backup-recipient (an age recipient). Nothing unencrypted leaves the Pi, and the Pi can't
read its own backups. Restoring is the owner's job: docs/operations/hub-pi.md.
"""

from __future__ import annotations

import contextlib
import os
import pathlib
import re
import shutil
import subprocess
import sys
import tarfile
import tempfile
from typing import BinaryIO

# Native age recipients (bech32). An SSH key or a file of recipients isn't accepted.
RECIPIENT = re.compile(r"age1[02-9ac-hj-np-z]{58}")


class Error(Exception):
    pass


def read_recipient(path: pathlib.Path) -> str:
    try:
        text = path.read_text().strip()
    except (OSError, UnicodeDecodeError):
        raise Error(f"{path} can't be read: it must hold the owner's public backup key") from None
    if text.upper().startswith("AGE-SECRET-KEY"):
        raise Error("that is the PRIVATE key. Delete it from the Pi, make a new key pair, and put "
                    "only the public key here")
    if not RECIPIENT.fullmatch(text):
        raise Error(f"{path} does not hold one age public key (age1...)")
    return text


def backup(etc: pathlib.Path, state: pathlib.Path, hub: pathlib.Path, user: str, out: BinaryIO,
           age: str = "age", as_user=("runuser", "-u")) -> None:
    recipient = read_recipient(etc / "backup-recipient")
    # On the hub's own disk, not in a memory-backed /tmp. Only root and the hub's user can enter it.
    with tempfile.TemporaryDirectory(prefix=".backup-", dir=state) as work:
        shutil.chown(work, user)
        copy = pathlib.Path(work) / "journal.db"
        r = subprocess.run([*as_user, user, "--", str(hub), "snapshot", str(etc / "hub.yaml"),
                            str(copy)], stdout=subprocess.DEVNULL, timeout=900)
        if r.returncode != 0:
            raise Error("the database could not be copied")
        # Straight into age: the keys in /etc/talos never reach the disk unencrypted again.
        # Not a `with` block: that closes stdin again after a failure, and hides the first error.
        enc = subprocess.Popen([age, "--encrypt", "--recipient", recipient],
                               stdin=subprocess.PIPE, stdout=out)
        assert enc.stdin
        try:
            with tarfile.open(fileobj=enc.stdin, mode="w|") as tar:
                tar.add(copy, "journal.db")
                tar.add(etc, "etc-talos")
            enc.stdin.close()
        except BaseException as e:
            # Killed before its input ends, so age can't finish a backup that looks whole.
            enc.kill()
            enc.wait()
            with contextlib.suppress(OSError):
                enc.stdin.close()
            if isinstance(e, OSError):
                raise Error("the backup could not be written") from None
            raise
        if enc.wait() != 0:
            raise Error("age failed")


def main() -> int:
    if os.isatty(sys.stdout.fileno()):
        print("refusing to write a backup to a terminal", file=sys.stderr)
        return 2
    try:
        backup(pathlib.Path("/etc/talos"), pathlib.Path("/var/lib/talos"),
               pathlib.Path("/opt/talos/current/talos_hub"), "talos", sys.stdout.buffer)
    except Error as e:
        print(f"backup failed: {e}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
