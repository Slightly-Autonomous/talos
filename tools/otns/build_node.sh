#!/usr/bin/env bash
# Builds OTNS's sleepy-sensor node with the firmware's own OpenThread settings (ADR 0021):
#   tools/otns/build_node.sh            # prints the program's path
# The options are those of OTNS's standard node, plus talos_openthread_config.h. It goes in its own
# build folder, so the standard nodes are unchanged. Needs OTNS set up (thread_latency.py).
set -euo pipefail
root="$(cd "$(dirname "$0")/../.." && pwd)"
rfsim="${OTNS_DIR:-$HOME/.cache/talos-tools/ot-ns}/ot-rfsim"
header="$root/firmware/esp_idf/openthread/talos_openthread_config.h"
cd "$rfsim"
[ -d "$HOME/.cache/talos-tools/venv-cmake/bin" ] && PATH="$HOME/.cache/talos-tools/venv-cmake/bin:$PATH"
eval "$(sed -n '/^OT_OPTIONS=(/,/^)/p' script/build_latest)"
CXXFLAGS="${CXXFLAGS:-} -include $header" OTNS_NODE_TYPE=talos OT_CMAKE_NINJA_TARGET=ot-cli-mtd \
  ./script/build "${OT_OPTIONS[@]}" >&2
echo "$rfsim/build/talos/bin/ot-cli-mtd"
