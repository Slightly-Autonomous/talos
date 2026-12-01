#!/usr/bin/env bash
# Builds the hub's Pi release from a commit, in a pinned Debian Trixie container (ADR 0021).
#   build_release.sh [--no-tests] [commit]     # default: HEAD
# Output in out/<commit>/: release/ (exactly what talos_update.py accepts: talos_hub, SHA256SUMS) and
# sim/ (udp_node, for tools/thread_sim). Only committed files reach the container, so keys and
# uncommitted work can't get into a release.
# Uses the Docker image talos-hub-build and the volume talos-hub-build-cache.
set -euo pipefail
here="$(cd "$(dirname "$0")" && pwd)"
root="$(cd "$here/../../.." && pwd)"
# shellcheck disable=SC1091
. "$here/../versions.lock"
tests=1
if [ "${1:-}" = --no-tests ]; then tests=0; shift; fi
commit="$(git -C "$root" rev-parse --verify "${1:-HEAD}^{commit}")"
for v in BUILD_IMAGE BAZELISK_VERSION BAZELISK_SHA256_ARM64 BAZELISK_SHA256_AMD64; do
  [ -n "${!v:-}" ] && [ "${!v}" != unset ] || { echo "$v is not pinned in versions.lock" >&2; exit 2; }
done
out="$here/out/$commit"
partial="$(mktemp -d "${TMPDIR:-/tmp}/talos-release.XXXXXX")"
trap 'rm -rf "$partial"' EXIT

docker build --platform linux/arm64 --label org.talos.purpose=hub-build -t talos-hub-build \
  --build-arg BUILD_IMAGE="$BUILD_IMAGE" --build-arg BAZELISK_VERSION="$BAZELISK_VERSION" \
  --build-arg BAZELISK_SHA256_ARM64="$BAZELISK_SHA256_ARM64" \
  --build-arg BAZELISK_SHA256_AMD64="$BAZELISK_SHA256_AMD64" - < "$here/Dockerfile"

# The build's output is stderr; stdout is the tar of results.
# The tests and the released binary share one configuration, so the tested code is what ships.
git -C "$root" archive "$commit" | docker run --rm -i --platform linux/arm64 \
  --sysctl net.ipv6.conf.all.disable_ipv6=0 --sysctl net.ipv6.conf.default.disable_ipv6=0 \
  -v talos-hub-build-cache:/cache -e COMMIT="$commit" -e TESTS="$tests" talos-hub-build \
  bash -euo pipefail -c '
    exec 3>&1 1>&2
    tar -x -C /src
    export HOME=/cache/home XDG_CACHE_HOME=/cache/home/.cache
    mkdir -p "$HOME"
    flags=(-c opt --jobs=4 "--per_file_copt=server/build_info\.cc@-DTALOS_BUILD_ID=$COMMIT"
           --disk_cache=/cache/disk --color=no --curses=no --noshow_progress)
    bazel --output_user_root=/cache/bazel build "${flags[@]}" //server:talos_hub //firmware/sim:udp_node
    if [ "$TESTS" = 1 ]; then
      bazel --output_user_root=/cache/bazel test "${flags[@]}" //...
    fi
    mkdir /out/release /out/sim
    cp bazel-bin/server/talos_hub /out/release/
    cp bazel-bin/firmware/sim/udp_node /out/sim/
    cd /out/release
    grep -qaF "$COMMIT" talos_hub || { echo "the build id is not in talos_hub"; exit 1; }
    sha256sum talos_hub > SHA256SUMS
    tar -c -C /out release sim >&3
  ' > "$partial/out.tar"

mkdir "$partial/files"
tar -x -f "$partial/out.tar" -C "$partial/files"
(cd "$partial/files/release" && shasum -a 256 -c SHA256SUMS)
[ "$tests" = 1 ] || echo "NOT TESTED: for simulation only, never deploy" > "$partial/files/release/UNTESTED"
mkdir -p "$(dirname "$out")"
rm -rf "$out"
mv "$partial/files" "$out"
echo "built $out"
