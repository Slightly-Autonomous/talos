#!/usr/bin/env python3
"""Brings the Pi hub's Thread network up after every ot-daemon start (ADR 0021).

ot-daemon does not attach by itself, and forgets addresses added to it. This helper is idempotent: it
changes only what is missing. On the Pi it runs with --watch, so it catches every daemon restart.

    talos_thread_up.py --dataset /etc/talos/secrets/thread-dataset.hex --watch 5
    talos_thread_up.py --dataset FILE [--check]
    talos_thread_up.py --dataset FILE --print-address

1. Wait for ot-daemon's control socket. This needs root: the socket is the daemon's, and gives
   anyone who can use it the network key.
2. Compare its dataset with the file, the source of truth. None stored: load it. DIFFERENT: report a
   fault and change nothing. Every node is provisioned with the file's dataset, and switching the
   network under them would strand them.
3. Bring the interface up, start Thread, and wait until it is a leader, router or child.
4. Give Linux the hub's fixed address: the dataset's mesh-local prefix plus a fixed interface id.
   Nodes are given this address, so it must survive a new radio, SD card or OpenThread settings file.
   It is added in Linux, and ot-daemon copies it. The other way round does not work: ot-daemon gives
   Linux only the addresses Thread itself makes, so `ot-ctl ipaddr add` looks right while the hub
   never receives anything. Success needs the address on both sides.

The dataset holds the network key. It is never printed, logged, or put on a command line.

Exit status: 0 up; 1 not up yet (retry); 2 a fault that retrying can't fix.
"""

from __future__ import annotations

import argparse
import ipaddress
import pathlib
import re
import socket
import subprocess
import sys
import time
from typing import Callable, Optional

# The hub's interface id, "talos" in ASCII plus 1. Not one of Thread's reserved
# ids (0:ff:fe00:xxxx, RLOC16s and anycast locators), and its universal bit is clear.
HUB_IID = bytes.fromhex("74616c6f73000001")
ATTACHED = ("leader", "router", "child")

# MeshCoP TLV types in an operational dataset.
TLV_NETWORK_KEY = 5
TLV_MESH_LOCAL = 7


class Fault(Exception):
    """Something a retry can't fix: a person must look."""


class NotReady(Exception):
    """Not up yet: run again."""


def parse_dataset(text: str) -> bytes:
    """Dataset TLVs from hex. The message never includes the value: it holds the network key."""
    text = "".join(text.split())
    if not text or len(text) % 2 or not re.fullmatch(r"[0-9A-Fa-f]+", text):
        raise Fault("the dataset is not hex")
    data = bytes.fromhex(text)
    if len(data) > 254:
        raise Fault("the dataset is longer than Thread allows (254 bytes)")
    tlvs(data)
    return data


def tlvs(data: bytes) -> dict[int, bytes]:
    out: dict[int, bytes] = {}
    i = 0
    while i < len(data):
        if i + 2 > len(data) or i + 2 + data[i + 1] > len(data):
            raise Fault("the dataset is cut short")
        if data[i] in out:
            raise Fault("the dataset repeats a field")
        out[data[i]] = data[i + 2:i + 2 + data[i + 1]]
        i += 2 + data[i + 1]
    return out


def hub_address(data: bytes) -> str:
    """The hub's fixed mesh-local address on the network this dataset describes."""
    fields = tlvs(data)
    prefix = fields.get(TLV_MESH_LOCAL)
    if prefix is None or len(prefix) != 8 or prefix[0] != 0xFD:
        raise Fault("the dataset has no valid mesh-local prefix")
    if len(fields.get(TLV_NETWORK_KEY, b"")) != 16:
        raise Fault("the dataset has no network key")
    return str(ipaddress.IPv6Address(prefix + HUB_IID))


class Daemon:
    """ot-daemon's control socket: what ot-ctl uses.

    Not ot-ctl itself. With its stdin closed it exits before the reply arrives, and a command in its
    arguments (the network key) would be visible to every user of the machine.
    """

    def __init__(self, interface: str = "wpan0", timeout_s: float = 10, socket_path: str = ""):
        self.path = socket_path or f"/run/openthread-{interface}.sock"
        self.timeout_s = timeout_s

    def __call__(self, command: str) -> list[str]:
        """The reply's lines. Raises NotReady when the daemon can't be reached or refuses."""
        what = command.split()[0]  # never the arguments
        deadline = time.monotonic() + self.timeout_s
        reply = b""
        try:
            with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as s:
                s.settimeout(self.timeout_s)
                s.connect(self.path)
                s.sendall(command.encode() + b"\n")
                while not re.search(rb"(?m)^(Done|Error \d+.*)\r?$", reply):
                    left = deadline - time.monotonic()
                    if left <= 0 or len(reply) > 65536:
                        break
                    s.settimeout(left)
                    chunk = s.recv(4096)
                    if not chunk:
                        break
                    reply += chunk
        except OSError:
            raise NotReady("ot-daemon does not answer") from None
        return parse_reply(reply.decode(errors="replace"), command, what)


def parse_reply(stdout: str, command: str, what: str) -> list[str]:
    lines = []
    for raw in stdout.splitlines():
        line = raw.strip()
        while line.startswith(">"):
            line = line[1:].strip()
        if not line or line == command:
            continue
        if line == "Done":
            return lines
        m = re.match(r"Error (\d+)", line)
        if m:
            raise NotReady(f"ot-daemon refused '{what}' (error {m[1]})")
        lines.append(line)
    raise NotReady(f"ot-daemon gave no answer to '{what}'")


class Linux:
    """The kernel's addresses on the Thread interface, through iproute2."""

    def __init__(self, interface: str = "wpan0", binary: str = "ip"):
        self.interface, self.binary = interface, binary

    def _ip(self, *args: str) -> str:
        try:
            r = subprocess.run([self.binary, "-6", *args], text=True, capture_output=True, timeout=10)
        except (OSError, subprocess.TimeoutExpired):
            raise NotReady("cannot run 'ip'") from None
        if r.returncode != 0:
            raise NotReady(f"'ip {args[-1] if args[0] == '-o' else ' '.join(args[:2])}' failed")
        return r.stdout

    def has(self, address: str) -> bool:
        out = self._ip("-o", "addr", "show", "dev", self.interface)
        want = ipaddress.ip_address(address)
        return any(ipaddress.ip_interface(m).ip == want
                   for m in re.findall(r"\binet6 ([0-9A-Fa-f:]+/\d+)", out))

    def add(self, address: str) -> None:
        # nodad: duplicate address detection can't work on this interface.
        self._ip("addr", "add", f"{address}/64", "dev", self.interface, "nodad")


def stored_dataset(ctl: Callable[[str], list[str]]) -> Optional[bytes]:
    """The daemon's active dataset, or None when it has none."""
    try:
        lines = ctl("dataset active -x")
    except NotReady as e:
        # Error 23 (NotFound): nothing stored. Anything else must not look like
        # that, or the dataset would be written over one we failed to read.
        if "(error 23)" in str(e):
            return None
        raise
    if len(lines) != 1:
        raise NotReady("ot-daemon gave an unexpected dataset reply")
    return parse_dataset(lines[0])


def bring_up(ctl: Callable[[str], list[str]], linux: Linux, wanted: bytes, *,
             check: bool = False, wait_s: float = 60, sleep: Callable[[float], None] = time.sleep,
             now: Callable[[], float] = time.monotonic) -> list[str]:
    """Makes the network match `wanted`; returns what it changed. With `check`, changes nothing."""
    address = hub_address(wanted)
    deadline = now() + wait_s
    changed: list[str] = []

    while True:
        try:
            state = ctl("state")
            break
        except NotReady:
            if check or now() >= deadline:
                raise
            sleep(1)

    have = stored_dataset(ctl)
    # Compared field by field: OpenThread may store them in another order.
    if have is not None and tlvs(have) != tlvs(wanted):
        raise Fault("ot-daemon holds a DIFFERENT Thread network than the configured one. Nothing was "
                    "changed: see docs/operations/hub-pi.md before replacing either")
    if have is None:
        if check:
            raise NotReady("no dataset is stored")
        ctl("dataset set active " + wanted.hex())
        if tlvs(stored_dataset(ctl) or b"") != tlvs(wanted):
            raise NotReady("the dataset was not stored")
        changed.append("dataset")

    def thread_has_address() -> bool:
        return any(ipaddress.ip_address(a) == ipaddress.ip_address(address)
                   for a in ctl("ipaddr") if re.fullmatch(r"[0-9A-Fa-f:]+", a))

    if ctl("ifconfig") != ["up"]:
        if check:
            raise NotReady("the Thread interface is down")
        ctl("ifconfig up")
        changed.append("interface")
    if state == ["disabled"] or ctl("state") == ["disabled"]:
        if check:
            raise NotReady("Thread is stopped")
        ctl("thread start")
        changed.append("thread")

    while True:
        state = ctl("state")
        if state and state[0] in ATTACHED:
            break
        if check or now() >= deadline:
            raise NotReady("Thread is " + (state[0] if state else "in an unknown state"))
        sleep(1)

    if not linux.has(address):
        if check:
            raise NotReady("Linux does not have the hub's address")
        linux.add(address)
        changed.append("address")
    while not (thread_has_address() and linux.has(address)):
        if check or now() >= deadline:
            raise NotReady("the hub's address is not on both Linux and Thread")
        sleep(1)
    return changed


def watch(attempt: Callable[[], list[str]], every_s: float, *,
          sleep: Callable[[float], None] = time.sleep,
          say: Callable[[str], None] = lambda m: print(m, flush=True)) -> None:
    """Keeps Thread up for good: ot-daemon forgets the hub's address whenever it restarts. A fault
    is kept under watch too, so fixing it needs no restart. Only news is logged."""
    last = None
    while True:
        try:
            changed = attempt()
            news = "thread up"
            if changed:
                say(f"restored: {', '.join(changed)}")
        except NotReady as e:
            news = f"thread not up: {e}"
        except Fault as e:
            news = f"THREAD FAULT: {e}"
        if news != last:
            say(news)
            last = news
        sleep(every_s)


def main(argv: Optional[list[str]] = None) -> int:
    ap = argparse.ArgumentParser(description="Bring the hub's Thread network up.")
    ap.add_argument("--dataset", required=True, type=pathlib.Path)
    ap.add_argument("--interface", default="wpan0")
    ap.add_argument("--socket", default="", help="ot-daemon's socket (default: from --interface)")
    ap.add_argument("--wait", type=float, default=60, help="seconds to wait for each step")
    ap.add_argument("--check", action="store_true", help="only report; change nothing")
    ap.add_argument("--watch", type=float, metavar="SECONDS",
                    help="keep running, checking this often (how systemd runs it)")
    ap.add_argument("--print-address", action="store_true",
                    help="print the hub's address for this dataset (for provisioning nodes)")
    a = ap.parse_args(argv)
    try:
        try:
            wanted = parse_dataset(a.dataset.read_text())
        except (OSError, UnicodeDecodeError) as e:
            raise Fault(f"cannot read the dataset file ({type(e).__name__})") from None
        if a.print_address:
            print(hub_address(wanted))
            return 0

        def attempt() -> list[str]:
            return bring_up(Daemon(a.interface, socket_path=a.socket), Linux(a.interface), wanted,
                            check=a.check, wait_s=a.wait)

        if a.watch is not None:
            watch(attempt, a.watch)
        changed = attempt()
        print("thread up" + (f" (restored: {', '.join(changed)})" if changed else ""))
        return 0
    except NotReady as e:
        print(f"thread not up: {e}", file=sys.stderr)
        return 1
    except Fault as e:
        print(f"THREAD FAULT: {e}", file=sys.stderr)
        return 2


if __name__ == "__main__":
    sys.exit(main())
