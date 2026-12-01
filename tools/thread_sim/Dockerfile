# OpenThread for the Pi hub's Thread tests (ADR 0021 stage 2): ot-daemon and
# ot-ctl as the Pi would run them, with a simulated radio (ot-rcp) and
# simulated nodes. Versions come from deploy/hub-pi/versions.lock:
#   tools/thread_sim/build.sh
ARG BUILD_IMAGE
FROM ${BUILD_IMAGE}
LABEL org.talos.purpose="thread-sim"
RUN apt-get update \
 && apt-get install -y --no-install-recommends \
      build-essential ca-certificates cmake git iproute2 iputils-ping ninja-build \
      procps python3 \
 && rm -rf /var/lib/apt/lists/*
ARG OT_REPO
ARG OT_COMMIT
WORKDIR /src/openthread
# Exactly this commit: git checks the content against the hash.
RUN test -n "${OT_COMMIT}" \
 && git init -q . && git remote add origin "${OT_REPO}" \
 && git fetch -q --depth 1 origin "${OT_COMMIT}" && git checkout -q FETCH_HEAD \
 && test "$(git rev-parse HEAD)" = "${OT_COMMIT}" \
 && git submodule update -q --init --recursive --depth 1
RUN OT_CMAKE_BUILD_DIR=/build/posix OT_CMAKE_NINJA_TARGET="ot-daemon ot-ctl" \
      ./script/cmake-build posix -DOT_DAEMON=ON -DOT_PLATFORM_NETIF=ON -DOT_PLATFORM_UDP=ON
RUN OT_CMAKE_BUILD_DIR=/build/sim OT_CMAKE_NINJA_TARGET="ot-rcp ot-cli-mtd ot-cli-ftd" \
      ./script/cmake-build simulation
RUN find /build -type f -perm -u+x \
      \( -name ot-daemon -o -name ot-ctl -o -name ot-rcp -o -name ot-cli-mtd -o -name ot-cli-ftd \) \
      -exec install -m 0755 -t /usr/local/bin {} + \
 && for b in ot-daemon ot-ctl ot-rcp ot-cli-mtd ot-cli-ftd; do command -v "$b"; done
WORKDIR /work
