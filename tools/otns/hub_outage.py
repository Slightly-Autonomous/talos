"""How soon sleepy sensors reconnect after the hub's Thread router was down (ADR 0021 stage 2).

    tools/otns/build_node.sh
    cd ~/.cache/talos-tools/ot-ns && PATH="$HOME/go/bin:$PATH" .venv-otns/bin/python \\
        ~/Desktop/talos/tools/otns/hub_outage.py ./ot-rfsim/build/talos/bin/ot-cli-mtd \\
        --runs 5 --out hardware/results/otns-hub-outage.md

It must run from OTNS's folder: OTNS finds its own nodes relative to it.
<node program> comes from tools/otns/build_node.sh: OTNS's sleepy node, built with the firmware's
OpenThread settings. As on the Pi, the hub's router is the only router. Each run has two sensors
with those settings and two with OpenThread's defaults, polling every 250 ms. The router's radio goes
off for 5, 30 or 70 minutes. Then it comes back on and the router restarts, as after a Pi reboot.

Times run from when the radio comes back, in simulated time. They include the router's own restart. The
script fails if a sensor with the firmware's settings needs over 90 s after the router is back as
leader, or never reconnects.

Limits: a simulated radio with no interference, and OTNS's OpenThread commit, not ESP-IDF's. The firmware's
own sleep and retries aren't here (firmware/sim covers those), so this is not a battery measurement.
"""

from __future__ import annotations

import argparse
import pathlib
import sys

from thread_latency import ROOT, now, wait_state

try:
    from otns.cli import OTNS
except ImportError:  # pragma: no cover
    sys.exit("pyOTNS not found: run with ~/.cache/talos-tools/ot-ns/.venv-otns/bin/python")

OUTAGES_MIN = (5, 30, 70)
BUDGET_S = 90.0   # the 60 s limit, 5 s of jitter, the attempt itself, and room
LIMIT_S = 1800.0  # past the default settings' 20 minutes
STEP_S = 0.5


def one_run(seed: int, outage_min: int, program: str) -> dict:
    ns = OTNS(otns_args=["-seed", str(seed), "-log", "warn"])
    try:
        ns.speed = 1e6
        hub = ns.add("router", 200, 200)
        if wait_state(ns, hub, {"leader"}, 60) is None:
            raise RuntimeError("the hub's router never became leader")
        sensors = {}
        for i, (x, y) in enumerate(((150, 200), (250, 200), (200, 150), (200, 250))):
            kind = "firmware" if i % 2 == 0 else "default"
            node = ns.add("sed", x, y, executable=program if kind == "firmware" else None)
            ns.set_poll_period(node, 0.25)
            sensors[node] = kind
        for node in sensors:
            if wait_state(ns, node, {"child"}, 120) is None:
                raise RuntimeError(f"sensor {node} never joined")
        ns.go(10)

        ns.radio_off(hub)
        ns.go(outage_min * 60)
        still = [n for n in sensors if ns.get_state(n) == "child"]
        if still:
            raise RuntimeError(f"sensors {still} never noticed the outage: nothing was tested")
        ns.radio_on(hub)
        back = now(ns)
        ns.node_cmd(hub, "reset")
        ns.ifconfig_up(hub)
        ns.thread_start(hub)

        leader_s, times = None, {}
        while now(ns) - back < LIMIT_S and len(times) < len(sensors):
            ns.go(STEP_S)
            t = now(ns) - back
            if leader_s is None and ns.get_state(hub) == "leader":
                leader_s = t
            for node in sensors:
                if node not in times and ns.get_state(node) == "child":
                    times[node] = t
        return {"leader_s": leader_s,
                **{kind: [times.get(n) for n, k in sensors.items() if k == kind]
                   for kind in ("firmware", "default")}}
    finally:
        ns.close()


def worst(values: list) -> str:
    return "never (30 min)" if None in values else f"{max(values):.0f} s"


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("program")
    ap.add_argument("--runs", type=int, default=3)
    ap.add_argument("--out", type=pathlib.Path)
    a = ap.parse_args()
    if not pathlib.Path(a.program).is_file():
        sys.exit(f"{a.program} does not exist: run tools/otns/build_node.sh")
    rows, failures = [], []
    for minutes in OUTAGES_MIN:
        runs = []
        for i in range(a.runs):
            r = one_run(1000 * minutes + i, minutes, a.program)
            runs.append(r)
            print(f"{minutes} min, run {i + 1}: {r}", flush=True)
            if r["leader_s"] is None:
                failures.append(f"{minutes} min, run {i + 1}: the router never came back as leader")
                continue
            for t in r["firmware"]:
                if t is None or t - r["leader_s"] > BUDGET_S:
                    failures.append(f"{minutes} min, run {i + 1}: a sensor took {t} s "
                                    f"(router {r['leader_s']:.0f} s)")
        rows.append((minutes, worst([r["leader_s"] for r in runs]),
                     worst([t for r in runs for t in r["firmware"]]),
                     worst([t for r in runs for t in r["default"]])))
    lines = [
        "# Reconnecting after the hub's Thread router was down (OTNS)", "",
        f"`tools/otns/hub_outage.py`, {a.runs} runs per outage, 4 sleepy sensors per run. SIMULATED: see the",
        "script for its limits. Worst time from when the router's radio came back on, including the",
        "router's restart.", "",
        "| Outage | Router back as leader | Sensors, firmware settings | Sensors, OpenThread defaults |",
        "|---|---|---|---|",
        *[f"| {m} min | {router} | {fw} | {default} |" for m, router, fw, default in rows], "",
        "Firmware settings: `firmware/esp_idf/openthread/talos_openthread_config.h` (60 s limit, 5 s jitter).",
        f"Limit: {BUDGET_S:.0f} s after the router is back as leader. "
        + ("**PASS**" if not failures else "**FAIL:** " + "; ".join(failures)), ""]
    print("\n".join(lines))
    if a.out:
        (ROOT / a.out).write_text("\n".join(lines))
    return 1 if failures else 0


if __name__ == "__main__":
    sys.exit(main())
