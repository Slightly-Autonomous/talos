#!/usr/bin/env bash
# Builds the talos-thread-sim image from the pins in deploy/hub-pi/versions.lock.
# Downloads the base image, Debian packages and the OpenThread source.
set -euo pipefail
here="$(cd "$(dirname "$0")" && pwd)"
# shellcheck disable=SC1091
. "$here/../../deploy/hub-pi/versions.lock"
for v in BUILD_IMAGE OT_DAEMON_REPO OT_DAEMON_COMMIT; do
  [ -n "${!v:-}" ] && [ "${!v}" != unset ] || { echo "$v is not pinned in versions.lock" >&2; exit 2; }
done
# Only this folder is the build context.
exec docker build --label org.talos.purpose=thread-sim -t talos-thread-sim \
  --build-arg BUILD_IMAGE="$BUILD_IMAGE" --build-arg OT_REPO="$OT_DAEMON_REPO" \
  --build-arg OT_COMMIT="$OT_DAEMON_COMMIT" "$here"
