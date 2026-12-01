#!/usr/bin/env python3
"""talos_thread_up against a real ot-daemon with a simulated radio (ADR 0021 stage 2).

Runs inside the talos-thread-sim image (run.sh). It proves what unit tests with a fake daemon can't:
the socket protocol, what a restart loses, and that Linux really has the hub's address.

    lifecycle.py [--restarts 100]
"""

from __future__ import annotations

import argparse
import os
import signal
import socket
import subprocess
import sys
import time

from common import OtDaemon, new_dataset, up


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
