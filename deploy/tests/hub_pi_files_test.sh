#!/usr/bin/env bash
# Checks the Pi hub's service files and firewall (ADR 0021).
#   hub_pi_files_test.sh           # the rules below; any machine
#   hub_pi_files_test.sh --linux   # also systemd's and nftables' own checks. Uses sudo to put
#                                  # placeholder programs in /opt/talos*: for CI machines only.
set -euo pipefail
cd "$(dirname "$0")/../hub-pi"
failed=0
need() { # need <file> <line>
  grep -qxF -- "$2" "$1" || { echo "FAILED: $1 must contain: $2" >&2; failed=1; }
}

# Nothing may give up for good, or be stopped by a missing radio, network or firewall.
for unit in talos-hub talos-otd talos-thread; do
  need "systemd/$unit.service" "StartLimitIntervalSec=0"
  need "systemd/$unit.service" "Restart=always"
  need "systemd/$unit.service" "NoNewPrivileges=yes"
  need "systemd/$unit.service" "WantedBy=multi-user.target"
done
if grep -nE '^(Requires|BindsTo|Requisite|PartOf|Upholds)=' systemd/*.service; then
  echo "FAILED: use Wants=: a missing part must never stop another" >&2; failed=1
fi
need systemd/talos-hub.service "User=talos"
need systemd/talos-hub.service "Type=notify"
need systemd/talos-hub.service "WatchdogSec=60"
# An unfinished update is undone before the hub starts, and when the updater is killed.
need systemd/talos-update-resolve.service "Before=talos-hub.service"
need systemd/talos-update-resolve.service "WantedBy=multi-user.target"
grep -q '^After=.*talos-update-resolve.service' systemd/talos-hub.service ||
  { echo "FAILED: the hub must start after talos-update-resolve" >&2; failed=1; }
need systemd/talos-update@.service "ExecStopPost=/usr/bin/python3 -I /usr/local/lib/talos/talos_update.py resolve --restart-hub"
need systemd/talos-reserve.timer "WantedBy=timers.target"
# The firewall drops by default, and the radio reaches one port.
[ "$(grep -c 'policy drop;' etc/nftables.conf)" = 2 ] ||
  { echo "FAILED: both chains must drop by default" >&2; failed=1; }
need etc/nftables.conf '    iifname "wpan0" udp dport 5683 accept'
need etc/nftables.conf '    iifname "wpan0" drop'
need etc/hub.yaml.template "listen_host: 127.0.0.1   # reach it with: ssh -L 8080:127.0.0.1:8080 <pi>"
need etc/hub.yaml.template "  interface: wpan0"

if [ "${1:-}" = --linux ]; then
  for program in /opt/talos/current/talos_hub /opt/talos-thread/current/ot-daemon; do
    [ ! -e "$program" ] || { echo "$program exists: not a CI machine" >&2; exit 2; }
    sudo install -D -m 0755 /bin/true "$program"
  done
  # A template needs an instance name.
  units="$(mktemp -d)"
  cp systemd/*.service systemd/*.timer "$units"
  mv "$units/talos-update@.service" "$units/talos-update@test.service"
  out="$(systemd-analyze verify "$units"/*.service "$units"/*.timer 2>&1)" || { echo "$out" >&2; failed=1; }
  # Warnings about our units (such as a misspelled setting) don't change the exit code.
  if grep -E 'talos-[a-z@-]+\.(service|timer)' <<<"$out"; then failed=1; fi
  # Loaded and removed in a network namespace of its own, twice: reloading must work too.
  sudo unshare --net sh -ec 'nft -f etc/nftables.conf; nft -f etc/nftables.conf; nft list table inet talos >/dev/null' ||
    { echo "FAILED: nftables refused the rules" >&2; failed=1; }
  # The installer places everything, and a second run never touches what the owner wrote.
  root="$(mktemp -d)"
  sudo TALOS_DESTDIR="$root" ./install.sh >/dev/null
  for file in talos_update.py talos_thread_up.py talos_reserve.py talos_backup.py; do
    sudo test -f "$root/usr/local/lib/talos/$file" || { echo "FAILED: $file is missing" >&2; failed=1; }
  done
  sudo sh -c "echo mine > '$root/etc/talos/hub.yaml'"
  sudo TALOS_DESTDIR="$root" ./install.sh >/dev/null
  [ "$(sudo cat "$root/etc/talos/hub.yaml")" = mine ] ||
    { echo "FAILED: the installer changed hub.yaml" >&2; failed=1; }
  [ "$(sudo stat -c %a "$root/etc/talos/secrets" "$root/var/lib/talos-update" | tr '\n' ' ')" = "750 700 " ] ||
    { echo "FAILED: a private folder is not private" >&2; failed=1; }
  # Every program a unit runs is one the installer places, or a release.
  for program in $(grep -hoE '/usr/local/lib/talos/[a-z_]+\.py' systemd/*.service | sort -u); do
    sudo test -f "$root$program" || { echo "FAILED: nothing installs $program" >&2; failed=1; }
  done
  sudo rm -rf "$root"
  echo "systemd, nftables and installer checks ran"
fi
[ "$failed" = 0 ] && echo "ok"
exit "$failed"
