# ot-daemon for the Pi (ADR 0021): a Release build, for a USB/serial radio, without border routing.
# Pins: ../../versions.lock. Built by ../build_otd.sh.
ARG BUILD_IMAGE
FROM ${BUILD_IMAGE}
LABEL org.talos.purpose="otd-build"
RUN apt-get update \
 && apt-get install -y --no-install-recommends \
      build-essential ca-certificates cmake git ninja-build python3 \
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
RUN OT_CMAKE_BUILD_DIR=/build OT_CMAKE_NINJA_TARGET="ot-daemon ot-ctl" \
      ./script/cmake-build posix -DCMAKE_BUILD_TYPE=Release -DOT_DAEMON=ON \
        -DOT_PLATFORM_NETIF=ON -DOT_PLATFORM_UDP=ON -DOT_POSIX_RCP_HDLC_BUS=ON \
        -DOT_BORDER_ROUTER=OFF -DOT_BORDER_ROUTING=OFF \
 && grep -qx 'CMAKE_BUILD_TYPE:[A-Z]*=Release' /build/CMakeCache.txt \
 && grep -qx 'OT_POSIX_RCP_HDLC_BUS:BOOL=ON' /build/CMakeCache.txt \
 && grep -qx 'OT_BORDER_ROUTING:[A-Z]*=OFF' /build/CMakeCache.txt
RUN mkdir /out \
 && find /build -type f -perm -u+x \( -name ot-daemon -o -name ot-ctl \) -exec cp {} /out/ \; \
 && strip /out/ot-daemon /out/ot-ctl \
 && cd /out && grep -qaF "$(printf %.7s "${OT_COMMIT}")" ot-daemon \
 && sha256sum ot-ctl ot-daemon > SHA256SUMS
