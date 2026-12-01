#!/usr/bin/env bash
# Backs up and restores a running hub with the real age (ADR 0021):
#   tools/backup_test/run.sh deploy/hub-pi/build/out/<commit>
# The container has no network; only building its image downloads anything (Debian packages).
set -euo pipefail
root="$(cd "$(dirname "$0")/../.." && pwd)"
build="$(cd "${1:?usage: run.sh <build output folder>}" && pwd)"
# shellcheck disable=SC1091
. "$root/deploy/hub-pi/versions.lock"
docker build --platform linux/arm64 -q -t talos-backup-test --build-arg BUILD_IMAGE="$BUILD_IMAGE" \
  - < "$root/tools/backup_test/Dockerfile" >/dev/null
exec docker run --rm --init --platform linux/arm64 --network none -e PYTHONDONTWRITEBYTECODE=1 \
  -v "$build/release:/opt/talos/current:ro" -v "$root/deploy/hub-pi/system:/system:ro" \
  -v "$root/contracts/manifests/properties:/properties:ro" -v "$root/tools/backup_test:/test:ro" \
  talos-backup-test python3 -u /test/backup_restore.py
