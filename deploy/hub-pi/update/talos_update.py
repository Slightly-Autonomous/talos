#!/usr/bin/env python3
"""Switches the Pi's hub to a staged release, or puts the old one back (ADR 0021). Runs as root.

    talos_update.py stage <commit> <sha256> < talos_hub
    talos_update.py apply <commit> [--hub-down]
    talos_update.py resolve [--restart-hub]
    talos_update.py status

A release is /opt/talos/releases/<commit>/{talos_hub,SHA256SUMS}; /opt/talos/current links to the one
that runs. Nothing else is in it: no units, no hooks, no updater.

`apply` writes a durable `pending` record, moves the link, restarts the hub and watches its health.
Removing `pending` is the commit point. Until then, whatever stops the update (a failed check, a
killed updater, a power cut), `resolve` puts the old release back: systemd runs it when the updater
ends, and at boot before the hub starts. Rolling back changes the binary only, never the database.
To go back later, `apply` the older release: it must pass the same checks, so it must be able to
read today's data.

--hub-down: the running hub doesn't answer and this update is meant to fix that.
Exit codes: 0 done, 1 refused (nothing changed), 2 the update failed and was undone, 3 needs a person.
"""

from __future__ import annotations

import argparse
import contextlib
import fcntl
import hashlib
import json
import os
import pathlib
import re
import shutil
import subprocess
import sys
import tempfile
import time
import urllib.request
from typing import BinaryIO, Callable, Optional

COMMIT = re.compile(r"[0-9a-f]{40}")
RELEASE_FILES = {"talos_hub", "SHA256SUMS"}
MAX_BINARY_BYTES = 256 * 1024 * 1024
FREE_BYTES = 512 * 1024 * 1024  # the hub's own disk_low threshold
# Not caused by a release. Used when there is no running hub to compare with.
ENVIRONMENT_PROBLEMS = {"clock_untrusted", "journal_ahead_of_clock", "disk_low",
                        "radio_interface_missing"}


class Refused(Exception):
    """Not safe to update. Nothing was changed."""


class Failed(Exception):
    """The new release did not work. The old one is back."""


class NeedsPerson(Exception):
    """The update's state can't be worked out safely."""


class System:
    """Everything outside this program. Tests replace it."""

    def __init__(self, config: str = "/etc/talos/hub.yaml", user: str = "talos",
                 database: str = "/var/lib/talos/journal.db",
                 health_url: str = "http://127.0.0.1:8080/v1/health"):
        self.config, self.user, self.database, self.url = config, user, database, health_url

    def step(self, name: str) -> None:
        """Called before every change. Tests cut the power here."""

    def health(self) -> Optional[dict]:
        try:
            with urllib.request.urlopen(self.url, timeout=5) as r:
                return json.loads(r.read(65536))
        except (OSError, ValueError):
            return None

    def restart_hub(self) -> None:
        # Earlier crashes must not make systemd refuse this start.
        subprocess.run(["systemctl", "reset-failed", "talos-hub.service"], check=False, timeout=30)
        subprocess.run(["systemctl", "restart", "talos-hub.service"], check=True, timeout=120)

    def has_database(self) -> bool:
        return os.path.exists(self.database)

    def check_data(self, binary: pathlib.Path) -> None:
        """Asks the new build whether it can run on the stored data. Not as root: it isn't trusted
        with more than the hub's own rights."""
        with tempfile.TemporaryDirectory(dir=os.path.dirname(self.database)) as scratch:
            shutil.chown(scratch, self.user)
            r = subprocess.run(["runuser", "-u", self.user, "--", str(binary), "check-data",
                                self.config, scratch], text=True, capture_output=True, timeout=600)
        if r.returncode != 0:
            raise Refused(f"it can't run on the stored data: {printable(r.stderr)}")

    def free_bytes(self) -> int:
        return shutil.disk_usage(os.path.dirname(self.database)).free

    def database_bytes(self) -> int:
        return sum(os.path.getsize(p) for p in (self.database, self.database + "-wal")
                   if os.path.exists(p))

    def now(self) -> float:
        return time.monotonic()

    def sleep(self, seconds: float) -> None:
        time.sleep(seconds)


def printable(text: str) -> str:
    """Another program's words, for a terminal: one short line, no control characters."""
    return "".join(c if c.isprintable() else " " for c in text)[:300].strip()


class Updater:
    def __init__(self, system: System, root: pathlib.Path = pathlib.Path("/opt/talos"),
                 state: pathlib.Path = pathlib.Path("/var/lib/talos-update"),
                 settle_s: float = 30, wait_s: float = 180,
                 say: Callable[[str], None] = print):
        self.system, self.root, self.state = system, root, state
        self.settle_s, self.wait_s, self.say = settle_s, wait_s, say
        self.current, self.pending = root / "current", state / "pending"

    # --- durable changes --------------------------------------------------------------------------

    def _sync_dir(self, path: pathlib.Path) -> None:
        self.system.step(f"sync {path.name}")
        fd = os.open(path, os.O_RDONLY | os.O_DIRECTORY)
        try:
            os.fsync(fd)
        finally:
            os.close(fd)

    def _write_pending(self, record: dict) -> None:
        new = self.state / "pending.new"
        self.system.step("write pending.new")
        fd = os.open(new, os.O_WRONLY | os.O_CREAT | os.O_TRUNC, 0o600)
        with os.fdopen(fd, "w") as f:
            json.dump(record, f)
            f.flush()
            os.fsync(f.fileno())
        self.system.step("rename pending")
        os.replace(new, self.pending)
        self._sync_dir(self.state)

    def _remove_pending(self) -> None:
        self.system.step("remove pending")
        self.pending.unlink()
        self._sync_dir(self.state)

    def _point_current_at(self, commit: Optional[str]) -> None:
        if commit is None:
            self.system.step("remove current")
            self.current.unlink(missing_ok=True)
        else:
            new = self.root / "current.new"
            self.system.step("remove old current.new")
            new.unlink(missing_ok=True)
            self.system.step("create current.new")
            new.symlink_to(f"releases/{commit}")
            self.system.step("rename current")
            os.replace(new, self.current)
        self._sync_dir(self.root)

    # --- reading ----------------------------------------------------------------------------------

    def running_release(self) -> Optional[str]:
        """The commit `current` points at; None when nothing is installed yet."""
        if not os.path.lexists(self.current):
            return None
        target = os.readlink(self.current) if self.current.is_symlink() else ""
        m = re.fullmatch(r"releases/([0-9a-f]{40})", target)
        if not m:
            raise NeedsPerson(f"{self.current} does not point at a release")
        return m[1]

    def _pending_record(self) -> Optional[dict]:
        try:
            record = json.loads(self.pending.read_text())
            ok = (set(record) == {"from", "to"} and COMMIT.fullmatch(record["to"])
                  and (record["from"] is None or COMMIT.fullmatch(record["from"])))
        except FileNotFoundError:
            return None
        except (ValueError, TypeError):
            ok = False
        if not ok:
            raise NeedsPerson(f"{self.pending} can't be read")
        return record

    def _verify_release(self, commit: str) -> pathlib.Path:
        if not COMMIT.fullmatch(commit):
            raise Refused("a release is named by its full commit")
        release = self.root / "releases" / commit
        if release.is_symlink() or not release.is_dir():
            raise Refused(f"release {commit} is not staged")
        entries = {p.name for p in release.iterdir()}
        if "UNTESTED" in entries:
            raise Refused("this build skipped its tests")
        if entries != RELEASE_FILES:
            raise Refused(f"the release holds {sorted(entries)}, not {sorted(RELEASE_FILES)}")
        for name in RELEASE_FILES:
            path = release / name
            if path.is_symlink() or not path.is_file():
                raise Refused(f"{name} is not a plain file")
        want = (release / "SHA256SUMS").read_text().split()
        digest = hashlib.sha256()
        with open(release / "talos_hub", "rb") as f:
            for block in iter(lambda: f.read(1 << 20), b""):
                digest.update(block)
        if want != [digest.hexdigest(), "talos_hub"]:
            raise Refused("talos_hub does not match SHA256SUMS")
        return release

    @contextlib.contextmanager
    def _lock(self, wait: bool):
        self.state.mkdir(mode=0o700, parents=True, exist_ok=True)
        with open(self.state / "lock", "w") as f:
            try:
                fcntl.flock(f, fcntl.LOCK_EX | (0 if wait else fcntl.LOCK_NB))
            except BlockingIOError:
                raise Refused("another update is running") from None
            yield

    # --- commands ---------------------------------------------------------------------------------

    def stage(self, commit: str, digest: str, binary: BinaryIO) -> None:
        """Stores a release without switching to it. It appears whole or not at all."""
        if not COMMIT.fullmatch(commit) or not re.fullmatch(r"[0-9a-f]{64}", digest):
            raise Refused("stage needs the full commit and the binary's SHA-256")
        releases = self.root / "releases"
        with self._lock(wait=False):
            # A staged release is never changed. The same one again is fine.
            if os.path.lexists(releases / commit):
                self._verify_release(commit)
                if (releases / commit / "SHA256SUMS").read_text().split()[0] != digest:
                    raise Refused("a different build of this commit is already staged")
                self.say(f"{commit} is already staged")
                return
            if self.system.free_bytes() < FREE_BYTES + MAX_BINARY_BYTES:
                raise Refused("not enough free disk space")
            releases.mkdir(mode=0o755, parents=True, exist_ok=True)
            for old in releases.glob(".partial-*"):  # an upload that was cut short
                shutil.rmtree(old)
            partial = pathlib.Path(tempfile.mkdtemp(prefix=".partial-", dir=releases))
            try:
                got, size = hashlib.sha256(), 0
                with open(partial / "talos_hub", "wb") as f:
                    for block in iter(lambda: binary.read(1 << 20), b""):
                        size += len(block)
                        if size > MAX_BINARY_BYTES:
                            raise Refused("the binary is too big")
                        got.update(block)
                        f.write(block)
                    os.fchmod(f.fileno(), 0o755)
                    f.flush()
                    os.fsync(f.fileno())
                if got.hexdigest() != digest:
                    raise Refused("the upload does not match its SHA-256")
                with open(partial / "SHA256SUMS", "w") as f:
                    f.write(f"{digest}  talos_hub\n")
                    os.fchmod(f.fileno(), 0o644)
                    f.flush()
                    os.fsync(f.fileno())
                partial.chmod(0o755)
                self._sync_dir(partial)
                os.rename(partial, releases / commit)
                self._sync_dir(releases)
            except BaseException:
                shutil.rmtree(partial, ignore_errors=True)
                raise
            self.say(f"{commit} is staged")

    def apply(self, commit: str, hub_down: bool = False) -> None:
        with self._lock(wait=False):
            if self._pending_record() is not None:
                raise Refused("an earlier update is unfinished: run resolve first")
            release = self._verify_release(commit)
            old = self.running_release()
            if old == commit:
                self.say(f"{commit} is already installed")
                return
            # The check needs room for a copy of the database.
            if self.system.free_bytes() < FREE_BYTES + 2 * self.system.database_bytes():
                raise Refused("not enough free disk space")
            if self.system.has_database():
                self.system.check_data(release / "talos_hub")
            elif old is not None:
                raise Refused("the database is missing")

            accepted, seq = set(ENVIRONMENT_PROBLEMS), 0
            if old is not None:
                before = self.system.health()
                if before is None and not hub_down:
                    raise Refused("the hub doesn't answer; use --hub-down if this update fixes that")
                if before is not None:
                    if before.get("buildId") != old:
                        raise Refused("the running hub is not the installed release")
                    if before.get("updateBlockers"):
                        raise Refused(f"the hub is busy: {', '.join(before['updateBlockers'])}")
                    accepted, seq = set(before.get("problems", [])), int(before["journalSeq"])

            self._write_pending({"from": old, "to": commit})
            try:
                self._point_current_at(commit)
                self.system.step("restart hub")
                self.system.restart_hub()
                problem = self._watch(commit, accepted, seq)
            except (OSError, subprocess.SubprocessError) as e:
                problem = f"{type(e).__name__} while switching"
            if problem:
                self._undo({"from": old, "to": commit}, restart=True)
                raise Failed(f"{commit} was undone: {problem}")
            self._remove_pending()  # the commit point
            self.say(f"{commit} is installed (was {old or 'nothing'})")

    def _watch(self, commit: str, accepted: set, seq: int) -> Optional[str]:
        """None once the new hub has been healthy for settle_s without a break."""
        end = self.system.now() + self.wait_s
        good_since: Optional[float] = None
        reason = "the hub never answered"
        while self.system.now() < end:
            h = self.system.health()
            if h is None:
                reason = "the hub stopped answering" if good_since is not None else reason
            elif h.get("buildId") != commit:
                reason = "another build is running"
            elif set(h.get("problems", [])) - accepted:
                reason = "new problems: " + ", ".join(sorted(set(h["problems"]) - accepted))
            elif int(h["journalSeq"]) < seq:
                return "the hub lost journal entries"
            else:
                good_since = self.system.now() if good_since is None else good_since
                if self.system.now() - good_since >= self.settle_s:
                    return None
                self.system.sleep(1)
                continue
            good_since = None
            self.system.sleep(1)
        return reason if good_since is None else "the hub was not healthy for long enough"

    def _undo(self, record: dict, restart: bool) -> None:
        old = record["from"]
        if old is not None and not (self.root / "releases" / old / "talos_hub").is_file():
            raise NeedsPerson(f"the old release {old} is missing")
        self._point_current_at(old)
        # The hub must really run the old release before the record goes. At boot it hasn't
        # started yet. With nothing installed before, there is nothing to run.
        if restart and old is not None:
            self.system.step("restart hub (undo)")
            self.system.restart_hub()
        self._remove_pending()

    def resolve(self, restart: bool = False) -> None:
        with self._lock(wait=True):
            record = self._pending_record()
            if record is None:
                return
            self._undo(record, restart)
            self.say(f"unfinished update to {record['to']} undone; "
                     f"{record['from'] or 'nothing'} is installed")

    def status(self) -> dict:
        releases = self.root / "releases"
        return {
            "installed": self.running_release(),
            "pending": self._pending_record(),
            "staged": sorted(p.name for p in releases.iterdir() if COMMIT.fullmatch(p.name))
            if releases.is_dir() else [],
            "health": self.system.health(),
        }


def main(argv: Optional[list[str]] = None) -> int:
    ap = argparse.ArgumentParser(description="Switch the hub's release, or undo a switch")
    sub = ap.add_subparsers(dest="command", required=True)
    a = sub.add_parser("apply")
    a.add_argument("commit")
    a.add_argument("--hub-down", action="store_true")
    s = sub.add_parser("stage")
    s.add_argument("commit")
    s.add_argument("sha256")
    sub.add_parser("resolve").add_argument("--restart-hub", action="store_true")
    sub.add_parser("status")
    args = ap.parse_args(argv)
    updater = Updater(System())
    try:
        if args.command == "stage":
            updater.stage(args.commit, args.sha256, sys.stdin.buffer)
        elif args.command == "apply":
            updater.apply(args.commit, args.hub_down)
        elif args.command == "resolve":
            updater.resolve(args.restart_hub)
        else:
            print(json.dumps(updater.status(), indent=2))
    except Refused as e:
        print(f"refused: {e}", file=sys.stderr)
        return 1
    except Failed as e:
        print(f"failed: {e}", file=sys.stderr)
        return 2
    except (NeedsPerson, OSError, subprocess.SubprocessError) as e:
        print(f"needs a person: {type(e).__name__}: {e}", file=sys.stderr)
        return 3
    return 0


if __name__ == "__main__":
    sys.exit(main())
