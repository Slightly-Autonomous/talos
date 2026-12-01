#!/usr/bin/env bash
# Builds ot-daemon and ot-ctl for the Pi from the pinned commit (ADR 0021).
# Output: out/otd-<commit>/{ot-daemon,ot-ctl,SHA256SUMS}. Uses the Docker image talos-otd-build.
set -euo pipefail
here="$(cd "$(dirname "$0")" && pwd)"
# shellcheck disable=SC1091
. "$here/../versions.lock"
for v in BUILD_IMAGE OT_DAEMON_REPO OT_DAEMON_COMMIT; do
  [ -n "${!v:-}" ] && [ "${!v}" != unset ] || { echo "$v is not pinned in versions.lock" >&2; exit 2; }
done
out="$here/out/otd-$OT_DAEMON_COMMIT"
docker build --platform linux/arm64 --label org.talos.purpose=otd-build -t talos-otd-build \
  --build-arg BUILD_IMAGE="$BUILD_IMAGE" --build-arg OT_REPO="$OT_DAEMON_REPO" \
  --build-arg OT_COMMIT="$OT_DAEMON_COMMIT" - < "$here/otd/Dockerfile"
partial="$(mktemp -d "${TMPDIR:-/tmp}/talos-otd.XXXXXX")"
trap 'rm -rf "$partial"' EXIT
docker run --rm --network none talos-otd-build tar -c -C /out . | tar -x -C "$partial"
(cd "$partial" && shasum -a 256 -c SHA256SUMS)
mkdir -p "$(dirname "$out")"
rm -rf "$out"
cp -R "$partial" "$out"
echo "built $out"
