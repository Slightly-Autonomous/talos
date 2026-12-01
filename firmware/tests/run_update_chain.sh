#!/usr/bin/env bash
# Runs update_chain.py with this build against the pinned previous releases (ADR 0021 stage 1d).
#   run_update_chain.sh [bazel flags]
# The pins are in deploy/hub-pi/versions.lock. Each release is built from its own commit.
set -euo pipefail
cd "$(dirname "$0")/../.."
# shellcheck disable=SC1091
. deploy/hub-pi/versions.lock
firmware="${PREVIOUS_FIRMWARE_RELEASE:?not set in versions.lock}"
hub="${PREVIOUS_HUB_RELEASE:?not set in versions.lock}"
proof="${PREVIOUS_HUB_SERVES_PROOF:?not set in versions.lock}"

work="$(mktemp -d)"
trap 'rm -rf "$work"' EXIT

bazel build "$@" //firmware/sim:update_node //server:talos_hub
install -m 0755 bazel-bin/firmware/sim/update_node "$work/new_node"
install -m 0755 bazel-bin/server/talos_hub "$work/new_hub"
flags=("$@")

# build <commit> <target> <output>. A folder of its own gets its own Bazel server.
build() {
  git cat-file -e "$1^{commit}" 2>/dev/null || git fetch -q --depth 1 origin "$1"
  rm -rf "$work/src"
  mkdir "$work/src"
  git archive "$1" | tar -x -C "$work/src"
  (cd "$work/src" && bazel build ${flags[@]+"${flags[@]}"} "//$2")
  install -m 0755 "$work/src/bazel-bin/${2/://}" "$3"
  (cd "$work/src" && bazel shutdown)
}
build "$firmware" firmware/sim:update_node "$work/old_node"
build "$hub" server:talos_hub "$work/old_hub"

echo "old firmware $firmware, old hub $hub (serves the proof: $proof)"
python3 -B firmware/tests/update_chain.py --old-node "$work/old_node" --new-node "$work/new_node" \
  --old-hub "$work/old_hub" --new-hub "$work/new_hub" --old-hub-serves-proof "$proof"
