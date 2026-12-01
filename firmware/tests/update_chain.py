#!/usr/bin/env python3
"""Updates between DIFFERENT BUILDS of the firmware, through real hubs (ADR 0021 stage 1d).

    update_chain.py --old-node A --new-node B --old-hub C --new-hub D --old-hub-serves-proof yes|no

Each "board" is one storage file. The simulated bootloader picks a slot, and the program named in
that slot runs on the file: the previous release's build or this one's. So an older build really
does read what a newer one stored, as it must when a crash loop goes back to it. The recovery
program is always the OLD build, since updates never replace it. Releases are signed, and
delivered by the real hub over UDP. Faster than real time (--speed).

Not covered: real flash, the real bootloader and the real radio. Those need boards.
"""

from __future__ import annotations

import argparse
import contextlib
import json
import pathlib
import secrets
import socket
import subprocess
import sys
import tempfile
import time
import urllib.request

ROOT = pathlib.Path(__file__).resolve().parents[2]
DEVICE = "node-12"
RESET = 10  # update_node's exit code when the board resets
CRASHES_TO_LOOP = 5


class Failed(Exception):
    pass


def check(condition, what: str) -> None:
    if not condition:
        raise Failed(what)


def free_port(kind: int) -> int:
    with socket.socket(socket.AF_INET, kind) as s:
        s.bind(("127.0.0.1", 0))
        return s.getsockname()[1]


class Hub:
    """A real talos_hub. Another build can be started on the same data."""

    def __init__(self, binary: str, folder: pathlib.Path, key: str) -> None:
        self.binary, self.dir = binary, folder
        self.http, self.coap = free_port(socket.SOCK_STREAM), free_port(socket.SOCK_DGRAM)
        self.token = secrets.token_hex(16)
        self.proc: subprocess.Popen | None = None
        lines = dict(line.rsplit(": ", 1) for line in self._run("keygen").splitlines())
        self.seed = folder / "seed"
        self.seed.write_text(lines["seed_hex (SECRET, keep offline)"].strip())
        self.seed.chmod(0o600)
        (folder / "keys.yaml").write_text(f"keys:\n  - {{device_id: {DEVICE}, key_hex: {key}}}\n")
        (folder / "hub.yaml").write_text(f"""
role: HUB_ROLE_HUB
listen_host: 127.0.0.1
port: {self.http}
storage: {{driver: STORAGE_DRIVER_SQLITE, sqlite_path: {folder}/journal.db}}
auth: AUTH_MODE_LOCAL
property_file: {ROOT}/contracts/manifests/properties/sample_backyard.yaml
freshness_max_age_ms: 900000
coap:
  enabled: true
  port: {self.coap}
  device_keys_file: keys.yaml
  rate_per_second: 5000
  burst: 5000
firmware_signing_keys:
  - {{key_id: test, public_key_hex: {lines["public_key_hex"].strip()}}}
principals:
  - {{id: owner, kind: PRINCIPAL_KIND_HUMAN, max_risk: RISK_CLASS_SECURITY_CRITICAL, token_sha256: {self._run("hash-token", self.token).strip()}}}
""")

    def _run(self, *args: str) -> str:
        return subprocess.run([self.binary, *args], check=True, text=True,
                              capture_output=True).stdout

    def start(self, binary: str | None = None) -> None:
        self.stop()
        self.binary = binary or self.binary
        self.proc = subprocess.Popen([self.binary, "--config", str(self.dir / "hub.yaml")],
                                     stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        for _ in range(100):
            with contextlib.suppress(OSError):
                self.get("/v1/health")
                return
            check(self.proc.poll() is None, f"the hub stopped with code {self.proc.returncode}")
            time.sleep(0.1)
        raise Failed("the hub never answered")

    def stop(self) -> None:
        if self.proc:
            self.proc.terminate()
            self.proc.wait(timeout=30)
            self.proc = None

    def _call(self, path: str, body: bytes | None = None) -> dict:
        request = urllib.request.Request(
            f"http://127.0.0.1:{self.http}{path}", data=body,
            headers={"Authorization": f"Bearer {self.token}", "Content-Type": "application/json"})
        with urllib.request.urlopen(request, timeout=10) as r:
            return json.loads(r.read() or b"{}")

    def get(self, path: str) -> dict:
        return self._call(path)

    def offer(self, version: int, image: pathlib.Path) -> None:
        out = self.dir / f"release-{version}.json"
        self._run("sign-release", str(self.seed), "test", "sensor_node_v2", "rev-a", str(version),
                  str(image), str(out))
        self._call("/v1/firmware/releases", out.read_bytes())
        self.campaign(version)

    def campaign(self, version: int) -> None:
        self._call("/v1/firmware/campaigns",
                   json.dumps({"deviceId": DEVICE, "version": version}).encode())

    def campaign_state(self) -> str:
        return self.get(f"/v1/firmware/campaigns/{DEVICE}")["state"]

    def door_reports(self) -> int:
        """How many of the sensor's door events the hub has stored."""
        n, after = 0, "0"
        while True:
            page = self.get(f"/v1/journal?after={after}&limit=500")
            for entry in page["entries"]:
                env = entry.get("observation", {}).get("envelope", {})
                n += env.get("source", {}).get("deviceId") == DEVICE and \
                    env.get("eventType", "").startswith("contact.")
            if not page["hasMore"]:
                return n
            after = page["nextAfter"]

    def health(self) -> dict:
        for h in self.get("/v1/health/devices").get("devices", []):
            if h["deviceId"] == DEVICE:
                return h
        return {}


class Board:
    """One board: its storage, and whichever program the bootloader starts."""

    def __init__(self, programs: dict[str, list[str]], hub: Hub, folder: pathlib.Path, key: str,
                 speed: int) -> None:
        # name -> [program, extra arguments]. "dies" has none: it crashes before its first line.
        self.programs, self.hub, self.speed = programs, hub, speed
        self.state, self.dir = folder / "board", folder
        self.tool = programs["new"][0]
        self.cause, self.now, self.proc = "power", {}, None
        subprocess.run([programs["old"][0], "init", str(self.state), DEVICE, key,
                        str(self.image(1, "old"))], check=True)

    def image(self, version: int, program: str) -> pathlib.Path:
        path = self.dir / f"{version}-{program}.img"
        subprocess.run([self.tool, "image", str(version), program, str(path)], check=True)
        return path

    def _start(self) -> None:
        for _ in range(10):  # a program that dies at once must not be started for ever
            out = subprocess.run([self.tool, "reset", str(self.state)], check=True, text=True,
                                 capture_output=True).stdout
            self.now = json.loads(out)
            check(self.now["slot"] is not None, "nothing can start: the board is dead")
            if self.now["program"] != "dies":
                break
            self.cause = "crash"
        else:
            raise Failed("the board restarts a dead image for ever")
        program, *extra = self.programs[self.now["program"]]
        self.proc = subprocess.Popen(
            [program, "run", str(self.state), self.cause, "127.0.0.1", str(self.hub.coap),
             str(self.speed), *extra], text=True, stdout=subprocess.PIPE)
        assert self.proc.stdout
        line = self.proc.stdout.readline()
        check(line, f"{self.now} did not start")
        started = json.loads(line)
        check(started["identity"], f"{self.now} can't read the board's identity and key")
        check(started["thread"], f"{self.now} can't read the Thread settings")

    def run_until(self, done, what: str, timeout_s: float = 120) -> None:
        """Runs the board, restarting it as it resets, until `done()`. Leaves it running."""
        end = time.monotonic() + timeout_s
        while True:
            if self.proc is None:
                self._start()
            if self.proc.poll() is not None:
                check(self.proc.returncode == RESET,
                      f"{self.now} ended with code {self.proc.returncode}")
                self.proc, self.cause = None, "software"
                continue
            if done():
                return
            check(time.monotonic() < end,
                  f"{what} (running {self.now}, campaign {self.campaign()}, {self.hub.health()})")
            time.sleep(0.1)

    def campaign(self) -> str:
        try:
            return self.hub.campaign_state()
        except OSError:
            return "none"

    def off(self, cause: str) -> None:
        """Kills the program at whatever point it has reached."""
        if self.proc:
            self.proc.kill()
            self.proc.wait()
            assert self.proc.stdout
            self.proc.stdout.close()
            self.proc = None
        self.cause = cause

    def crash_loop(self) -> None:
        """Enough crashes for the firmware to give up on what is running."""
        for _ in range(CRASHES_TO_LOOP):
            self.off("crash")
            self._start()
            self.proc.poll()
            time.sleep(0.2)

    def runs(self, version: int, program: str) -> bool:
        return self.now.get("version") == version and self.now.get("program") == program


def update(board: Board, version: int, program: str) -> None:
    """Installs a release, and checks that it's permanent and that its alerts arrive."""
    board.hub.offer(version, board.image(version, program))
    board.run_until(lambda: board.campaign() == "done", f"v{version} ({program}) was not installed")
    check(board.runs(version, program), f"the hub says v{version} is installed, but {board.now} runs")
    before = board.hub.door_reports()
    board.off("power")  # a power cut must not undo it
    board.run_until(lambda: board.hub.door_reports() > before,
                    f"v{version}'s door report never reached the hub")
    check(board.runs(version, program), f"v{version} was undone: {board.now} runs")


def refused(board: Board, version: int, program: str, back_to: tuple[int, str]) -> None:
    """A release that must not become permanent."""
    board.hub.offer(version, board.image(version, program))
    board.run_until(lambda: board.campaign() in ("rolled_back", "failed"),
                    f"v{version} ({program}) was not rolled back")
    check(board.runs(*back_to), f"after v{version} failed, {board.now} runs, not {back_to}")


def scenario_chain(board: Board, a) -> None:
    update(board, 2, "new")
    update(board, 3, "new")
    update(board, 4, "old")  # and back to the older build, as a newer version
    update(board, 5, "new")


def scenario_old_hub(board: Board, a) -> None:
    board.hub.start(a.old_hub)
    if a.old_hub_serves_proof == "yes":
        update(board, 2, "new")
        update(board, 3, "new")
    else:
        # No proof, so no new version may stay. What was running must still work...
        refused(board, 2, "new", (1, "old"))
    # ...and after the hub is updated, on the same data, updates go through.
    board.off("power")
    board.hub.start(a.new_hub)
    update(board, 6, "new")


def scenario_bad_images(board: Board, a) -> None:
    refused(board, 2, "dies", (1, "old"))
    refused(board, 3, "broken", (1, "old"))  # everything works except installing updates
    update(board, 4, "new")
    refused(board, 5, "dies", (4, "new"))
    refused(board, 6, "broken", (4, "new"))
    update(board, 7, "new")


def scenario_crash_loop(board: Board, a) -> None:
    update(board, 2, "new")
    board.crash_loop()
    board.run_until(lambda: board.runs(1, "old"), "a crash loop didn't go back to the old build")
    before = board.hub.door_reports()
    board.run_until(lambda: board.hub.door_reports() > before, "the old build doesn't report")
    # It has to settle, or the next reset would end it. That takes 60 s of its time.
    time.sleep(90 / board.speed + 1)
    board.off("power")
    board.run_until(lambda: board.proc is not None, "it didn't restart")
    check(board.runs(1, "old"), f"the old build was not kept: {board.now} runs")
    update(board, 3, "new")


def scenario_recovery(board: Board, a) -> None:
    update(board, 2, "new")
    update(board, 3, "new")
    for _ in range(6):
        board.crash_loop()
        if board.now["slot"] == 2:
            break
    board.run_until(lambda: board.now["slot"] == 2, "crash loops never ended in recovery")
    board.run_until(lambda: any("NOT SENSING" in e for e in board.hub.health().get("evidence", [])),
                    "the hub doesn't say that the sensor is in recovery")
    check(board.hub.health()["status"] == "HEALTH_STATUS_FAULTED", "recovery is not a fault")
    # The old build's recovery program, on storage the new build wrote. Its radio
    # is off for minutes at a time.
    board.hub.offer(5, board.image(5, "dies"))
    board.run_until(lambda: board.campaign() in ("rolled_back", "failed"),
                    "recovery didn't report that the fix failed", 240)
    check(board.now["slot"] == 2, f"a failed fix must come back to recovery: {board.now} runs")
    update(board, 6, "new")
    check(not any("NOT SENSING" in e for e in board.hub.health().get("evidence", [])),
          "the hub still says that the sensor is in recovery")


SCENARIOS = {
    "several versions in a row": scenario_chain,
    "the old hub, then its update": scenario_old_hub,
    "bad images": scenario_bad_images,
    "a crash loop goes back to the old build": scenario_crash_loop,
    "the old build's recovery fixes a newer board": scenario_recovery,
}


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    for name in ("--old-node", "--new-node", "--old-hub", "--new-hub"):
        ap.add_argument(name, required=True)
    ap.add_argument("--old-hub-serves-proof", required=True, choices=["yes", "no"])
    ap.add_argument("--speed", type=int, default=50)
    ap.add_argument("--only", default="", help="run the scenarios whose name contains this")
    a = ap.parse_args()
    programs = {"old": [a.old_node], "new": [a.new_node], "recovery": [a.old_node],
                "broken": [a.new_node, "no-proof-writes"], "dies": []}
    failures = 0
    for name, scenario in SCENARIOS.items():
        if a.only not in name:
            continue
        began = time.monotonic()
        with tempfile.TemporaryDirectory(prefix="talos-chain-") as tmp:
            folder, key = pathlib.Path(tmp), secrets.token_hex(16)
            hub = board = None
            try:
                hub = Hub(a.new_hub, folder, key)
                hub.start()
                board = Board(programs, hub, folder, key, a.speed)
                scenario(board, a)
                print(f"ok      {name} ({time.monotonic() - began:.0f} s)", flush=True)
            except (Failed, OSError, subprocess.SubprocessError) as e:
                failures += 1
                print(f"FAILED  {name}: {type(e).__name__}: {e}", flush=True)
            finally:
                if board:
                    board.off("power")
                if hub:
                    hub.stop()
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
