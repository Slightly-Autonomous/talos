#!/usr/bin/env python3
"""Alerts over simulated Thread, through faults (ADR 0021 stage 2).

run_roundtrip.sh runs this twice, in two containers on a private network that carries the simulated
radio and the test's control channel:

    roundtrip.py hub [--faults 100]    the real ot-daemon, talos_thread_up and talos_hub
    roundtrip.py node                  ot-daemon as a sleepy child; the real firmware (udp_node)

Each round causes one fault, then opens and closes the sensor's door during the outage. Every opening
and closing must be recorded exactly once and in order, and the sensor must hear its ACKs.

Not covered: the sensor's ot-daemon is an FTD build acting as a sleepy child, not the MTD firmware,
and nothing here says anything about real radio range or timing.
"""

from __future__ import annotations

import argparse
import json
import pathlib
import re
import secrets
import signal
import socket
import subprocess
import sys
import tempfile
import time
import urllib.request

from common import OtDaemon, new_dataset, up

CONTROL_PORT = 7000
DEVICE = "node-12"
HUB = "http://127.0.0.1:8080"
KINDS = ("contact.opened", "contact.closed")


def wait_for(what: str, condition, timeout_s: float = 240):
    end = time.monotonic() + timeout_s
    while time.monotonic() < end:
        value = condition()
        if value:
            return value
        time.sleep(0.25)
    sys.exit(f"FAILED: {what} (waited {timeout_s:.0f} s)")


def ready(call) -> bool:
    try:
        return bool(call())
    except (up.NotReady, OSError):
        return False


# --- the sensor's side ---------------------------------------------------------------------------

def join(ctl, dataset: bytes) -> None:
    """Joins as a sleepy child that polls its parent, as a battery sensor does."""
    for command in (f"dataset set active {dataset.hex()}", "routereligible disable", "mode -",
                    "pollperiod 1000", "ifconfig up", "thread start"):
        ctl(command)


def node_main() -> int:
    daemon, ctl = OtDaemon(2, "eth0"), up.Daemon(timeout_s=3)
    daemon.start()
    firmware = None
    with socket.create_server(("0.0.0.0", CONTROL_PORT)) as server:
        conn, _ = server.accept()
    with conn, conn.makefile("rw") as control:
        for line in control:
            request = json.loads(line)
            op, reply = request["op"], {"ok": True}
            if op == "join":
                dataset = bytes.fromhex(request["dataset"])
                wait_for("the sensor's ot-daemon", lambda: ready(lambda: ctl("state")))
                join(ctl, dataset)
                wait_for("the sensor to join", lambda: ready(lambda: ctl("state") == ["child"]))
                firmware = subprocess.Popen(
                    ["/build_out/sim/udp_node", request["hub"], "5683", DEVICE, request["key"]],
                    stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True)
            elif op == "restart":
                daemon.kill(signal.SIGKILL)
                wait_for("the sensor's ot-daemon", lambda: ready(lambda: ctl("state")))
                join(ctl, dataset)
            elif op == "wrong_path":
                # Straight over the private network, not the radio.
                with socket.socket(socket.AF_INET6, socket.SOCK_DGRAM) as s:
                    s.sendto(b"x" * 20, (request["to"], 5683, 0, socket.if_nametoindex("eth0")))
            elif op == "info":
                reply = {"ok": True, "state": ctl("state"), "unplanned": daemon.unplanned}
            else:  # a firmware command
                assert firmware and firmware.stdin and firmware.stdout
                firmware.stdin.write(op + "\n")
                firmware.stdin.flush()
                reply = json.loads(firmware.stdout.readline())
            control.write(json.dumps(reply) + "\n")
            control.flush()
    return 0


# --- the hub's side ------------------------------------------------------------------------------

class Hub:
    """The real talos_hub, configured as on the Pi: [::]:5683, wpan0 only, no development mode."""

    def __init__(self, key: str) -> None:
        self.dir = pathlib.Path(tempfile.mkdtemp(prefix="hub-"))
        self.token = secrets.token_hex(16)
        hashed = subprocess.run(["/build_out/release/talos_hub", "hash-token", self.token], check=True,
                                text=True, capture_output=True).stdout.strip()
        (self.dir / "keys.yaml").write_text(
            f"keys:\n  - {{device_id: {DEVICE}, key_hex: {key}}}\n")
        (self.dir / "keys.yaml").chmod(0o600)
        (self.dir / "hub.yaml").write_text(f"""
role: HUB_ROLE_HUB
listen_host: 127.0.0.1
port: 8080
storage: {{driver: STORAGE_DRIVER_SQLITE, sqlite_path: {self.dir}/journal.db}}
auth: AUTH_MODE_LOCAL
property_file: /properties/sample_backyard.yaml
freshness_max_age_ms: 900000
coap:
  enabled: true
  listen_host: "::"
  port: 5683
  interface: wpan0
  device_keys_file: keys.yaml
  rate_per_second: 20
  burst: 40
principals:
  - {{id: owner, kind: PRINCIPAL_KIND_HUMAN, max_risk: RISK_CLASS_SECURITY_CRITICAL, token_sha256: {hashed}}}
""")
        self.proc: subprocess.Popen | None = None

    def start(self) -> None:
        self.proc = subprocess.Popen(
            ["/build_out/release/talos_hub", "--config", str(self.dir / "hub.yaml")],
            stdout=subprocess.DEVNULL, stderr=sys.stderr)
        wait_for("the hub to answer", lambda: ready(lambda: self.get("/v1/health")), 30)

    def restart(self, sig: int) -> None:
        assert self.proc
        self.proc.send_signal(sig)
        self.proc.wait(timeout=30)
        self.start()

    def get(self, path: str) -> str:
        request = urllib.request.Request(HUB + path,
                                         headers={"Authorization": f"Bearer {self.token}"})
        with urllib.request.urlopen(request, timeout=5) as r:
            return r.read().decode()

    def door_events(self) -> list[str]:
        """Every recorded opening and closing, in journal order."""
        found, after = [], "0"
        while True:
            page = json.loads(self.get(f"/v1/journal?after={after}&limit=500"))
            for entry in page["entries"]:
                kind = entry.get("observation", {}).get("envelope", {}).get("eventType")
                if kind in KINDS:
                    found.append(kind)
            if not page["hasMore"]:
                return found
            after = page["nextAfter"]

    def metric(self, name: str) -> int:
        m = re.search(rf"(?m)^{re.escape(name)} (\d+)$", self.get("/metrics"))
        if not m:
            sys.exit(f"FAILED: no metric {name}")
        return int(m[1])


def hub_main(faults: int) -> int:
    key, dataset = secrets.token_hex(16), new_dataset()
    address = up.hub_address(dataset)
    daemon, ctl, linux, hub = OtDaemon(1, "eth0"), up.Daemon(timeout_s=3), up.Linux(), Hub(key)

    # The hub starts first, with no radio, and says so.
    hub.start()
    if "radio_interface_missing" not in hub.get("/v1/health"):
        sys.exit("FAILED: the hub did not report the missing radio")
    daemon.start()
    up.bring_up(ctl, linux, dataset)
    wait_for("the radio problem to clear",
             lambda: "radio_interface_missing" not in hub.get("/v1/health"), 30)
    print("the hub started without a radio, said so, and recovered without a restart")

    def connect():
        try:
            return socket.create_connection(("talos-thread-node", CONTROL_PORT), timeout=300)
        except OSError:
            return None
    control = wait_for("the sensor's container", connect, 60).makefile("rw")

    def node(op: str, **arguments) -> dict:
        control.write(json.dumps({"op": op, **arguments}) + "\n")
        control.flush()
        line = control.readline()
        if not line:
            sys.exit(f"FAILED: the sensor's container stopped during '{op}'")
        reply = json.loads(line)
        if not reply["ok"]:
            sys.exit(f"FAILED: the sensor refused '{op}'")
        return reply

    expected: list[str] = []

    def open_and_close() -> None:
        node("open")
        time.sleep(1)  # longer than the firmware's debounce
        node("close")
        expected.extend(KINDS)

    def delivered(what: str) -> float:
        began = time.monotonic()
        wait_for(f"{what}: {len(expected)} door events, got {len(hub.door_events())}",
                 lambda: len(hub.door_events()) >= len(expected))
        took = time.monotonic() - began
        wait_for(f"{what}: the sensor to hear its ACKs", lambda: node("status")["queued"] == 0)
        if hub.door_events() != expected:
            sys.exit(f"FAILED: {what}: duplicated or out of order: {hub.door_events()[-6:]}")
        return took

    node("join", dataset=dataset.hex(), hub=address, key=key)
    open_and_close()
    delivered("no fault")
    print(f"first round trip over Thread to {address}, sensor is {node('info')['state'][0]}")

    # Only the radio may reach the hub's device port.
    wrong, good = "talos_coap_wrong_interface_total", 'talos_coap_frames_total{outcome="ok"}'
    out = subprocess.run(["ip", "-6", "-o", "addr", "show", "dev", "eth0", "scope", "link"],
                         check=True, text=True, capture_output=True).stdout
    link_local = re.search(r"inet6 (\S+)/", out)
    if not link_local:
        sys.exit("FAILED: eth0 has no IPv6 address to test with")
    before = hub.metric(wrong)
    node("wrong_path", to=link_local[1])
    wait_for("a datagram from outside the radio to be dropped",
             lambda: hub.metric(wrong) > before, 10)
    print("a datagram that didn't come over the radio: dropped and counted")

    def restart_thread(sig: int) -> None:
        daemon.kill(sig)

    kinds = {
        "Thread service killed": lambda: restart_thread(signal.SIGKILL),
        "radio unplugged": daemon.unplug,
        "hub killed": lambda: hub.restart(signal.SIGKILL),
        "Thread service stopped": lambda: restart_thread(signal.SIGTERM),
        "sensor's Thread restarted": lambda: node("restart"),
    }
    slowest = dict.fromkeys(kinds, 0.0)
    for i in range(faults):
        what = list(kinds)[i % len(kinds)]
        kinds[what]()
        open_and_close()
        began = time.monotonic()
        if what.startswith(("Thread", "radio")):
            try:
                up.bring_up(ctl, linux, dataset)
            except (up.NotReady, up.Fault) as e:
                sys.exit(f"FAILED: fault {i + 1} ({what}): {type(e).__name__}: {e} "
                         f"(unplanned exits: {daemon.unplanned})")
        delivered(f"fault {i + 1} ({what})")
        slowest[what] = max(slowest[what], time.monotonic() - began)
        if (i + 1) % 5 == 0:
            print(f"fault {i + 1}/{faults}: {len(expected)} door events, each once, in order")

    print(f"{faults} faults: all {len(expected)} door events recorded exactly once, in order; "
          f"{hub.metric(good)} good frames since the hub's last start")
    for what, seconds in slowest.items():
        print(f"  {what}: slowest recovery {seconds:.1f} s")
    print(f"unplanned ot-daemon exits: hub {daemon.unplanned}, sensor {node('info')['unplanned']}")
    return 0


if __name__ == "__main__":
    ap = argparse.ArgumentParser()
    ap.add_argument("role", choices=["hub", "node"])
    ap.add_argument("--faults", type=int, default=100)
    a = ap.parse_args()
    sys.exit(node_main() if a.role == "node" else hub_main(a.faults))
