#!/usr/bin/env python3
"""talos_thread_up against a real ot-daemon with a simulated radio (ADR 0021 stage 2).

Runs inside the talos-thread-sim image (run.sh). It proves what unit tests with a fake daemon can't:
the socket protocol, what a restart loses, and that Linux really has the hub's address.

    lifecycle.py [--restarts 100]
"""

from __future__ import annotations

import argparse
import os
import pathlib
import secrets
import signal
import socket
import subprocess
import sys
import tempfile
import threading
import time

sys.path.insert(0, "/thread")
import talos_thread_up as up  # noqa: E402

STATE = pathlib.Path(tempfile.mkdtemp(prefix="ot-"))


def new_dataset() -> bytes:
    """A complete random operational dataset, as TLVs."""
    def tlv(t: int, value: bytes) -> bytes:
        return bytes([t, len(value)]) + value
    return b"".join([
        tlv(14, bytes.fromhex("0000000000010000")),         # active timestamp 1
        tlv(0, bytes.fromhex("00000f")),                    # channel 15
        tlv(53, bytes.fromhex("000407fff800")),             # channels 11-26
        tlv(2, secrets.token_bytes(8)),                     # extended PAN id
        tlv(up.TLV_MESH_LOCAL, b"\xfd" + secrets.token_bytes(7)),
        tlv(up.TLV_NETWORK_KEY, secrets.token_bytes(16)),
        tlv(3, b"talos-sim"),
        tlv(1, (secrets.randbelow(0xFFFE) + 1).to_bytes(2, "big")),
        tlv(4, secrets.token_bytes(16)),                    # PSKc
        tlv(12, bytes.fromhex("02a0f7f8")),                 # security policy
    ])


class OtDaemon:
    """ot-daemon under a supervisor, as systemd runs it on the Pi: Restart=always, RestartSec=1.

    Exits the test didn't cause are counted and reported, so a restart can't hide a fault.
    """

    RESTART_S = 1.0

    def __init__(self) -> None:
        self.proc: subprocess.Popen | None = None
        self.unplanned: list[int] = []
        self._lock = threading.Lock()
        self._planned = False
        self._stop = threading.Event()
        self._thread = threading.Thread(target=self._supervise, daemon=True)

    def start(self) -> None:
        self._thread.start()

    def _supervise(self) -> None:
        while not self._stop.is_set():
            with self._lock:
                self._planned = False
                self.proc = subprocess.Popen(
                    ["ot-daemon", "-I", "wpan0", "--data-path", str(STATE),
                     "--settings-file", "talos",
                     "spinel+hdlc+forkpty:///usr/local/bin/ot-rcp?forkpty-arg=1"],
                    cwd=STATE, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
            code = self.proc.wait()
            # systemd kills what is left of the service before starting it again.
            subprocess.run(["pkill", "-9", "ot-rcp"], check=False)
            with self._lock:
                if not self._planned and not self._stop.is_set():
                    self.unplanned.append(code)
            self._stop.wait(self.RESTART_S)

    def kill(self, sig: int) -> None:
        """Ends this run; the supervisor starts the next one."""
        with self._lock:
            assert self.proc
            self._planned = True
            self.proc.send_signal(sig)
            ended = self.proc
        ended.wait(timeout=10)

    def stop(self) -> None:
        self._stop.set()
        self.kill(signal.SIGTERM)


def kernel_has(address: str) -> bool:
    out = subprocess.run(["ip", "-6", "-o", "addr", "show", "dev", "wpan0"], text=True,
                         capture_output=True).stdout
    return f" {address}/" in out


def address_works(address: str) -> bool:
    """A UDP socket bound like the hub's ([::], V6ONLY) receives what is sent to the address."""
    with socket.socket(socket.AF_INET6, socket.SOCK_DGRAM) as hub, \
            socket.socket(socket.AF_INET6, socket.SOCK_DGRAM) as sender:
        hub.setsockopt(socket.IPPROTO_IPV6, socket.IPV6_V6ONLY, 1)
        hub.bind(("::", 0))
        hub.settimeout(2)
        try:
            sender.sendto(b"x", (address, hub.getsockname()[1]))
            return hub.recv(8) == b"x"
        except OSError:
            return False


def expect(condition: bool, what: str) -> None:
    if not condition:
        sys.exit(f"FAILED: {what}")


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--restarts", type=int, default=100)
    a = ap.parse_args()
    wanted, ctl, daemon = new_dataset(), up.Daemon(timeout_s=3), OtDaemon()
    linux = up.Linux()
    address = up.hub_address(wanted)

    daemon.start()
    changed = up.bring_up(ctl, linux, wanted)
    expect(changed == ["dataset", "interface", "thread", "address"], f"first start did {changed}")
    expect(kernel_has(address), "Linux does not have the hub's address")
    expect(address_works(address), "nothing arrives at the hub's address")
    expect(up.bring_up(ctl, linux, wanted) == [], "a second run changed something")
    expect(up.bring_up(ctl, linux, wanted, check=True) == [], "--check does not agree that it is up")
    print(f"first start: up as {ctl('state')[0]}, address {address}")

    try:
        up.bring_up(ctl, linux, new_dataset())
        expect(False, "a different network was accepted")
    except up.Fault:
        pass
    expect(up.bring_up(ctl, linux, wanted, check=True) == [], "refusing a network disturbed the real one")
    print("a different network: refused, nothing changed")

    slowest, changes = 0.0, set()
    for i in range(a.restarts):
        # A crash, then a clean stop, then a crash...
        daemon.kill(signal.SIGKILL if i % 2 == 0 else signal.SIGTERM)
        began = time.monotonic()
        try:
            changes.add(tuple(up.bring_up(ctl, linux, wanted)))
        except (up.NotReady, up.Fault) as e:
            sys.exit(f"FAILED: restart {i + 1}: {type(e).__name__}: {e} "
                     f"(unplanned exits: {daemon.unplanned})")
        slowest = max(slowest, time.monotonic() - began)
        expect(kernel_has(address), f"restart {i + 1}: Linux lost the hub's address")
        if (i + 1) % 10 == 0:
            print(f"restart {i + 1}/{a.restarts}: slowest so far {slowest:.1f} s", flush=True)
    expect(all("dataset" not in c for c in changes), f"a restart lost the dataset: {changes}")
    print(f"{a.restarts} restarts: all recovered, slowest {slowest:.1f} s; restored {sorted(changes)}")
    print(f"unplanned ot-daemon exits: {len(daemon.unplanned)} {daemon.unplanned}")
    daemon.stop()
    return 0


if __name__ == "__main__":
    os.environ.setdefault("PYTHONUNBUFFERED", "1")
    sys.exit(main())
