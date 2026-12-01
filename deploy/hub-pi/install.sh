#!/usr/bin/env bash
# Sets up, or updates, everything on the Pi except the hub's releases and ot-daemon (ADR 0021). Runs
# as root, from an unpacked deploy/hub-pi: `hubctl bootstrap` does that. Safe to run again.
#
# It never writes a file in /etc/talos that exists, starts an update, or touches stored data.
# TALOS_DESTDIR=<dir> only places the files there, for tests.
set -euo pipefail
here="$(cd "$(dirname "$0")" && pwd)"
dest="${TALOS_DESTDIR:-}"
[ "$(id -u)" = 0 ] || { echo "run as root" >&2; exit 1; }

if [ -z "$dest" ]; then
  # shellcheck disable=SC1091
  . /etc/os-release
  # shellcheck disable=SC1091
  . "$here/versions.lock"
  [ "$(uname -m)" = aarch64 ] && [ "${VERSION_CODENAME:-}" = "$PI_OS_RELEASE" ] ||
    { echo "this needs 64-bit Raspberry Pi OS ($PI_OS_RELEASE)" >&2; exit 1; }
  missing=""
  for program in age ip nft python3 runuser; do
    command -v "$program" >/dev/null || missing="$missing $program"
  done
  [ -z "$missing" ] || {
    echo "missing:$missing. Install with: sudo apt-get install age iproute2 nftables python3" >&2
    exit 1
  }
  getent passwd talos >/dev/null ||
    useradd --system --user-group --no-create-home --home-dir /nonexistent --shell /usr/sbin/nologin talos
  group=talos
else
  group=root
fi
# Before anything changes: a broken firewall could lock everyone out.
nft -c -f "$here/etc/nftables.conf"

install -d -m 0755 "$dest/opt/talos" "$dest/opt/talos/releases" "$dest/opt/talos-thread" \
  "$dest/usr/local/lib/talos" "$dest/etc/systemd/system" "$dest/etc/systemd/journald.conf.d"
# The hub reads its configuration but can't change it. The Thread dataset inside is root's only.
install -d -m 0750 -g "$group" "$dest/etc/talos" "$dest/etc/talos/secrets"
install -d -m 0700 "$dest/var/lib/talos-update"
install -m 0644 "$here/update/talos_update.py" "$here/thread/talos_thread_up.py" \
  "$here/system/talos_reserve.py" "$here/system/talos_backup.py" "$dest/usr/local/lib/talos/"
install -m 0644 "$here"/systemd/*.service "$here"/systemd/*.timer "$dest/etc/systemd/system/"
install -m 0644 "$here/etc/journald-talos.conf" "$dest/etc/systemd/journald.conf.d/talos.conf"
install -m 0644 "$here/etc/hub.yaml.template" "$dest/etc/talos/hub.yaml.template"
# Debian's own file starts with `flush ruleset`. Kept once, in case it was changed.
if [ -e "$dest/etc/nftables.conf" ] && [ ! -e "$dest/etc/nftables.conf.before-talos" ]; then
  cp -p "$dest/etc/nftables.conf" "$dest/etc/nftables.conf.before-talos"
fi
install -m 0755 "$here/etc/nftables.conf" "$dest/etc/nftables.conf"
[ -z "$dest" ] || { echo "files placed in $dest"; exit 0; }

install -d -m 0700 -o talos -g talos /var/lib/talos
systemctl daemon-reload
systemctl restart systemd-journald
systemctl enable nftables.service
systemctl restart nftables.service
systemctl enable --now talos-reserve.timer
# Started at the next boot, or by the first deploy: they need their configuration first.
systemctl enable talos-update-resolve.service talos-hub.service talos-otd.service talos-thread.service
echo "installed. Still needed, if this is the first time (docs/operations/hub-pi.md):"
for file in hub.yaml property.yaml thread.env backup-recipient secrets/device-keys.yaml \
  secrets/thread-dataset.hex; do
  [ -e "/etc/talos/$file" ] || echo "  /etc/talos/$file"
done
[ -e /opt/talos-thread/current ] || echo "  /opt/talos-thread/current (ot-daemon)"
[ -e /opt/talos/current ] || echo "  a hub release (hubctl deploy)"
