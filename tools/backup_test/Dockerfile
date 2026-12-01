# The real backup tools, for tools/backup_test/run.sh (ADR 0021). Throwaway keys and made-up data only.
ARG BUILD_IMAGE
FROM ${BUILD_IMAGE}
LABEL org.talos.purpose="backup-test"
RUN apt-get update \
 && apt-get install -y --no-install-recommends age libstdc++6 python3 \
 && rm -rf /var/lib/apt/lists/* \
 && useradd --system --user-group --no-create-home --shell /usr/sbin/nologin talos
