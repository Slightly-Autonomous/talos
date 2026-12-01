#!/usr/bin/env bash
# Rolling back must work: the previous hub release reads everything this build can store (ADR 0021).
#   previous_release_test.sh [bazel flags]
# Builds PREVIOUS_HUB_RELEASE (deploy/hub-pi/versions.lock) from its own commit.
set -euo pipefail
cd "$(dirname "$0")/../.."
# shellcheck disable=SC1091
. deploy/hub-pi/versions.lock
previous="${PREVIOUS_HUB_RELEASE:?not set in versions.lock}"
git cat-file -e "$previous^{commit}" 2>/dev/null || git fetch -q --depth 1 origin "$previous"

work="$(mktemp -d)"
trap 'rm -rf "$work"' EXIT
config="$PWD/deploy/config/hub.dev.yaml"
mkdir "$work/scratch"

bazel build "$@" //server:write_sample_data //server:talos_hub
bazel-bin/server/write_sample_data "$config" "$work/new.db"
install -m 0755 bazel-bin/server/talos_hub "$work/new_hub"

# Same workspace path in both builds would need a checkout over ours; a second folder gets its own
# Bazel server, which is stopped at the end.
mkdir "$work/src"
git archive "$previous" | tar -x -C "$work/src"
(cd "$work/src" && bazel build "$@" //server:talos_hub)
install -m 0755 "$work/src/bazel-bin/server/talos_hub" "$work/old_hub"
(cd "$work/src" && bazel shutdown)

check() { # check <hub> <config>
  TALOS_SQLITE_PATH="$work/new.db" "$work/$1" check-data "$2" "$work/scratch"
}
echo "this build:       $(check new_hub "$config")"
# Each release with its own configuration, as it would run after a rollback.
echo "previous release: $(check old_hub "$work/src/deploy/config/hub.dev.yaml")"
echo "ok: $previous can run on this build's data"
