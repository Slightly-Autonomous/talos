#!/usr/bin/env bash
# Runs a Thread simulation test in the talos-thread-sim image (build.sh first):
#   tools/thread_sim/run.sh lifecycle.py [--restarts 100]
# NET_ADMIN and /dev/net/tun let ot-daemon create wpan0 in the container's own network. Nothing
# reaches the host's network.
set -euo pipefail
root="$(cd "$(dirname "$0")/../.." && pwd)"
# TALOS_OTD=deploy/hub-pi/build/out/otd-<commit> tests the Pi's Release ot-daemon.
otd=()
if [ -n "${TALOS_OTD:-}" ]; then
  otd=(-v "$(cd "$TALOS_OTD" && pwd)/ot-daemon:/usr/local/bin/ot-daemon:ro")
fi
exec docker run --rm --init ${otd[@]+"${otd[@]}"} --network none --cap-add NET_ADMIN --device /dev/net/tun \
  --sysctl net.ipv6.conf.all.disable_ipv6=0 --sysctl net.ipv6.conf.default.disable_ipv6=0 \
  -e PYTHONDONTWRITEBYTECODE=1 \
  -v "$root/deploy/hub-pi/thread:/thread:ro" -v "$root/tools/thread_sim:/sim:ro" \
  talos-thread-sim python3 -u "/sim/$@"
