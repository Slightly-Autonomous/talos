# Toolchain for the Pi hub's release (ADR 0021). It holds no Talos source:
# build_release.sh pipes in `git archive <commit>`. Pins: ../versions.lock.
ARG BUILD_IMAGE
FROM ${BUILD_IMAGE}
LABEL org.talos.purpose="hub-build"
RUN apt-get update \
 && apt-get install -y --no-install-recommends \
      build-essential ca-certificates curl git perl python3 \
 && rm -rf /var/lib/apt/lists/*
ARG BAZELISK_VERSION
ARG BAZELISK_SHA256_ARM64
ARG BAZELISK_SHA256_AMD64
RUN arch="$(dpkg --print-architecture)" \
 && case "$arch" in arm64) sum="${BAZELISK_SHA256_ARM64}";; amd64) sum="${BAZELISK_SHA256_AMD64}";; *) exit 1;; esac \
 && curl -fsSL --retry 5 --retry-all-errors --retry-delay 2 -o /tmp/bazel \
      "https://github.com/bazelbuild/bazelisk/releases/download/${BAZELISK_VERSION}/bazelisk-linux-${arch}" \
 && echo "${sum}  /tmp/bazel" | sha256sum -c - \
 && install -m 0755 /tmp/bazel /usr/local/bin/bazel && rm /tmp/bazel
# The same user as the named cache volume's files; builds don't run as root.
RUN useradd --create-home --uid 10002 build \
 && install -d -o build -g build /cache /src /out
USER build
WORKDIR /src
