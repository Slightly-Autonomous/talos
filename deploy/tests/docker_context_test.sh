#!/usr/bin/env bash
# Keys must never enter a Docker build context (ADR 0021): server/Dockerfile runs `COPY . .`, so
# anything .dockerignore misses lands in the builder's layers and cache.
#   deploy/tests/docker_context_test.sh [path/to/.dockerignore]
# Works in a temporary directory with dummy files only; it never reads the real secrets/. The build is
# `FROM scratch`, so nothing is pulled.
set -euo pipefail
root="$(cd "$(dirname "$0")/../.." && pwd)"
ignore="${1:-$root/.dockerignore}"
tmp="$(mktemp -d)"
trap 'rm -rf "$tmp"' EXIT
ctx="$tmp/context"
out="$tmp/out"
mkdir -p "$ctx" "$out"
cp "$ignore" "$ctx/.dockerignore"

must_be_excluded=(
  secrets/firmware_release_ed25519.seed
  secrets/hub/house-01/device-keys.yaml
  nested/secrets/token
  secure_boot_signing_key.pem
  firmware/esp_idf/secure_boot_signing_key_v2.bin
  firmware/esp_idf/flash_encryption_key.bin
  deploy/.env
  .env
  tools/owner.seed
  .data/talos-journal.db
  deploy/talos-journal.db-wal
  .claude/settings.local.json
)
must_be_included=(
  server/main.cc
  deploy/config/hub.dev.yaml
  contracts/manifests/properties/sample_backyard.yaml
  deploy/.env.example
)
for f in "${must_be_excluded[@]}" "${must_be_included[@]}"; do
  mkdir -p "$ctx/$(dirname "$f")"
  echo "dummy" > "$ctx/$f"
done
printf 'FROM scratch\nCOPY . /\n' > "$tmp/Dockerfile"
docker build --quiet -f "$tmp/Dockerfile" --output "type=local,dest=$out" "$ctx" >/dev/null

fail=0
for f in "${must_be_excluded[@]}"; do
  if [ -e "$out/$f" ]; then echo "LEAK: $f is in the build context" >&2; fail=1; fi
done
# Guards against a pattern so broad that the build would break, or a test that copies nothing.
for f in "${must_be_included[@]}"; do
  if [ ! -e "$out/$f" ]; then echo "MISSING: $f should be in the build context" >&2; fail=1; fi
done
[ "$fail" = 0 ] && echo "docker context: ok (${#must_be_excluded[@]} excluded, ${#must_be_included[@]} included)"
exit "$fail"
