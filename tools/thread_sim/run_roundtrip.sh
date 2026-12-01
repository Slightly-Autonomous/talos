#!/usr/bin/env bash
# Runs roundtrip.py in two containers (build.sh and build_release.sh first):
#   tools/thread_sim/run_roundtrip.sh deploy/hub-pi/build/out/<commit> [--faults 100]
# It runs that build's exact talos_hub. The network carries only the simulated radio and the test's
# control channel. Docker's --internal can't be used: its firewall drops the radio's multicast.
# Instead the network has no NAT, and each container removes its default route before the test.
# TALOS_OTD=deploy/hub-pi/build/out/otd-<commit> tests the Pi's Release ot-daemon instead of the
# image's Debug one.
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
docker network create -o com.docker.network.bridge.enable_ip_masquerade=false "$net" >/dev/null
args=(--init --network "$net" --cap-add NET_ADMIN --device /dev/net/tun
  --sysctl net.ipv6.conf.all.disable_ipv6=0 --sysctl net.ipv6.conf.default.disable_ipv6=0
  -e PYTHONDONTWRITEBYTECODE=1
  -v "$root/deploy/hub-pi/thread:/thread:ro" -v "$root/tools/thread_sim:/sim:ro"
  -v "$root/contracts/manifests/properties:/properties:ro" -v "$release:/build_out:ro")
# shellcheck disable=SC2016
test=(talos-thread-sim sh -ec 'ip route del default; exec python3 -u /sim/roundtrip.py "$@"' sh)
if [ -n "${TALOS_OTD:-}" ]; then
  otd="$(cd "$TALOS_OTD" && pwd)/ot-daemon"
  [ -x "$otd" ] || { echo "$otd is missing" >&2; exit 2; }
  args+=(-v "$otd:/usr/local/bin/ot-daemon:ro")
fi
docker run -d --name "$node" "${args[@]}" "${test[@]}" node >/dev/null
docker run --rm "${args[@]}" "${test[@]}" hub "$@"
