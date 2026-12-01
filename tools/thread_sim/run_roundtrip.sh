#!/usr/bin/env bash
# Runs roundtrip.py in two containers (build.sh and build_release.sh first):
#   tools/thread_sim/run_roundtrip.sh deploy/hub-pi/build/out/<commit> [--faults 100]
# It runs that build's exact talos_hub. The private network has no way out.
# It carries only the simulated radio and the test's control channel.
set -euo pipefail
root="$(cd "$(dirname "$0")/../.." && pwd)"
release="$(cd "${1:?usage: run_roundtrip.sh <build output folder> [--faults N]}" && pwd)"
shift
net=talos-thread-sim
node=talos-thread-node
docker network inspect "$net" >/dev/null 2>&1 && { echo "network $net exists: is a test running?" >&2; exit 2; }
cleanup() {
  status=$?
  if [ "$status" -ne 0 ]; then docker logs "$node" 2>&1 | tail -20 | sed 's/^/[sensor] /'; fi
  docker rm -f "$node" >/dev/null 2>&1 || true
  docker network rm "$net" >/dev/null 2>&1 || true
  exit "$status"
}
trap cleanup EXIT
docker network create --internal "$net" >/dev/null
args=(--init --network "$net" --cap-add NET_ADMIN --device /dev/net/tun
  --sysctl net.ipv6.conf.all.disable_ipv6=0 --sysctl net.ipv6.conf.default.disable_ipv6=0
  -e PYTHONDONTWRITEBYTECODE=1
  -v "$root/deploy/hub-pi/thread:/thread:ro" -v "$root/tools/thread_sim:/sim:ro"
  -v "$root/contracts/manifests/properties:/properties:ro" -v "$release:/build_out:ro")
docker run -d --name "$node" "${args[@]}" talos-thread-sim python3 -u /sim/roundtrip.py node >/dev/null
docker run --rm "${args[@]}" talos-thread-sim python3 -u /sim/roundtrip.py hub "$@"
