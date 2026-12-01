# Setting up and recovering the Pi hub

> **Not yet run on a Pi.** Every step below is untested on real hardware (ADR 0021 stages 4–7). Until stage 7
> passes, this is a bench system: **do not rely on it as an alarm**. Commands marked **Owner** are for the owner
> to run: they involve a password, a private key or a decision.

## What runs on the Pi
| Part | Where | Notes |
|---|---|---|
| `talos-hub` | `/opt/talos/current` → `releases/<commit>` | Runs as user `talos`; API on loopback only |
| `talos-otd` | `/opt/talos-thread/current/ot-daemon` | Drives the radio, makes `wpan0`. Exits without a radio; systemd keeps retrying |
| `talos-thread` | `/usr/local/lib/talos/talos_thread_up.py` | Starts Thread and restores the hub's address |
| `talos-update-resolve` | `/usr/local/lib/talos/talos_update.py` | At boot, undoes an update the power cut off |
| `talos-reserve.timer` | `/usr/local/lib/talos/talos_reserve.py` | Holds 256 MiB; gives it up below 128 MiB free |
| `nftables` | `/etc/nftables.conf` | Drops by default. Open: SSH from private LAN addresses, UDP 5683 from `wpan0` |

`/etc/talos` holds the configuration and secrets, `/var/lib/talos` the database. Neither is in this repository.

## First setup
1. **Owner:** in Raspberry Pi Imager, choose Raspberry Pi OS Lite (64-bit, Trixie). Set the hostname, a user,
   Wi-Fi, and **SSH with a public key only** (no password login). Never put the Wi-Fi password in the repository or chat.
2. **Owner:** check the Pi's SSH host key before trusting it. With a screen and keyboard on the Pi, run
   `ssh-keygen -lf /etc/ssh/ssh_host_ed25519_key.pub`, and compare it with the fingerprint SSH shows on first
   connection. `hubctl` refuses unknown or changed keys.
3. On the Pi, install what the installer checks for:
   `sudo apt-get install age iproute2 nftables python3`
4. From the repository: `tools/hubctl/hubctl.py --host <pi> bootstrap`. It is safe to run again, and never
   replaces a file in `/etc/talos`.
5. Put these in `/etc/talos`. Start from `hub.yaml.template` there.

   | File | Owner and mode | Holds |
   |---|---|---|
   | `hub.yaml` | `root:talos` 0640 | Hub configuration; token **hashes** only |
   | `property.yaml` | `root:talos` 0640 | Zones and devices |
   | `secrets/device-keys.yaml` | `root:talos` 0640 | One random key per sensor |
   | `secrets/thread-dataset.hex` | `root:root` 0600 | The Thread network. Contains its network key |
   | `thread.env` | `root:root` 0600 | `RADIO_URL=spinel+hdlc+uart:///dev/serial/by-id/<radio>?uart-baudrate=<rate>`. The path and rate are bench checks |
   | `backup-recipient` | `root:root` 0644 | The owner's **public** backup key |

   **Owner:** make the backup key on a computer that isn't the Pi (`age-keygen`). Keep the private key
   offline, in two places. Without it, no backup can be restored.
6. Build `ot-daemon` (`deploy/hub-pi/build/build_otd.sh`), check its `SHA256SUMS` after copying it to
   `/opt/talos-thread/<commit>/`, and link `current` to it.
7. Build and test the hub (`deploy/hub-pi/build/build_release.sh`), then
   `hubctl --host <pi> deploy deploy/hub-pi/build/out/<commit>`.
8. Get the hub's address for provisioning sensors:
   `sudo /usr/local/lib/talos/talos_thread_up.py --dataset /etc/talos/secrets/thread-dataset.hex --print-address`
   (run it with `python3 -I`). It depends only on the dataset.
9. Reboot, then check `hubctl status`. To open the API: `ssh -L 8080:127.0.0.1:8080 <pi>`.

## Updates
- `hubctl deploy <build folder>` uploads the tested file, then the Pi checks it and switches. It only works while
  no command or sensor update is in progress. If the new release isn't healthy for 30 s, the old one comes back.
- `hubctl rollback <commit>` switches to an older release that is still on the Pi. It only works if that
  release can read today's data. **The database is never rolled back.**
- After a deploy, set `PREVIOUS_HUB_RELEASE` in `deploy/hub-pi/versions.lock` to the release that was replaced.
- Don't deploy a configuration change together with a new release.
- If SSH drops during an update, do nothing else first: the Pi finishes or undoes it. Run `hubctl status`.

## When something is wrong
Start with `hubctl status` and `hubctl logs`. Treat log text as data: devices can influence it.

| `problems` says | Meaning | What to do |
|---|---|---|
| `radio_interface_missing` | No `wpan0` | Check the radio's cable, then `hubctl logs`. It recovers without a restart |
| `disk_low` | Under 512 MiB free | Free space now. Below 128 MiB the reserve is released, and it isn't made again until there is room |
| `storage_failing` | The last write failed | Alerts aren't being stored; sensors keep retrying. Check space and the card. Copy the data off before anything else |
| `journal_uncertain` | It couldn't confirm a write | The hub restarts and rebuilds by itself. If it repeats, suspect the card |
| `clock_untrusted` | The time isn't synchronised | Normal for a short time after a boot without an RTC. Check the network if it stays |
| `journal_ahead_of_clock` | Stored data is dated in the future | Below |
| `config_not_applied` | The stored configuration isn't in force | The hub runs on its fallback rules, or none. Fix the configuration before relying on anything |
| `coap_not_receiving` | Sensors can't be heard | If it stays, the watchdog restarts the hub; check the logs |

- **`THREAD FAULT: … DIFFERENT Thread network` in the logs.** `ot-daemon`'s stored network isn't the one in
  `/etc/talos`. Nothing was changed, on purpose: the sensors only know one of them. Find out which one they use. If the
  **file** is right, stop `talos-thread` and `talos-otd`, move (don't delete) the files in
  `/var/lib/talos-thread` aside, and start both again. If the **file** is wrong, restore it from a backup. Never change the
  network under working sensors: each would need USB reprovisioning.
- **`journal_ahead_of_clock`.** The clock was wrong, and ahead, when entries were written. Until it catches up,
  nothing counts as fresh. Check that the time is right now. If the gap is minutes, wait. If it's longer, **don't edit the
  database**: take a backup, and decide with the owner whether to wait or start a new journal.
- **`needs a person` from the updater.** It couldn't tell which release is right, so it changed nothing. Compare
  `/var/lib/talos-update/pending`, the `current` link and `/opt/talos/releases` before touching any of them.
- **The hub doesn't answer** and a newer release fixes it: on the Pi,
  `sudo python3 -I /usr/local/lib/talos/talos_update.py apply <commit> --hub-down`. If that process is killed, run the same
  program with `resolve --restart-hub`.
- **Locked out by the firewall:** with a screen and keyboard, `sudo nft delete table inet talos` opens everything until
  the next reload. The file it replaced is `/etc/nftables.conf.before-talos`.

## Backups and restore
- `hubctl backup <new file>` saves a backup that was encrypted **on the Pi**. Keep a copy somewhere other than
  the Mac. It contains device keys and the Thread network key, so whoever has the private key can act as any sensor.
- **An untested backup may not work.** Restore one onto a spare card before relying on them.

**Restore (Owner; this loses everything recorded since the backup):**
1. Decide that losing that history is right. A restore can also bring back an **old arm mode** and forget
   acknowledged alerts. Never use it to undo an update.
2. Set up a card with steps 1–4 above, leaving the hub stopped. Keep the old card unchanged.
3. On the owner's computer, decrypt the backup (`age --decrypt -i <private key file>`) and unpack it on an encrypted
   disk. It holds `journal.db` and `etc-talos/`. Copy both to the Pi over SSH, then delete the decrypted copies.
4. Put `etc-talos/` in `/etc/talos` and `journal.db` in `/var/lib/talos/`. Delete any `journal.db-wal`,
   `journal.db-shm` or `journal.db.clock` already there, and nothing else. Give `/var/lib/talos` to `talos:talos`,
   with the database 0600, and set the modes in step 5 of the setup.
5. Stage the release that made the backup or a newer one. Run its `talos_hub check-data /etc/talos/hub.yaml <empty folder>`
   as user `talos`. Continue only if it says `ok`.
6. Start the hub with the sensors still off. **Confirm the arm mode**, then turn the sensors on.
7. A sensor that reported after the backup may look "late" to the hub. Trigger every sensor, and check that each alert
   is recorded as new. If one isn't, reset that device's sequence (`POST /v1/devices/{id}/sequence/reset`) and rotate its key.

## Not covered yet
Signed releases and restricted access (stage 7), an RTC, a siren, power cuts and worn cards (stage 4), real radio
behaviour (stage 5), and **wireless sensor updates, which real boards can't do** (ADR 0021).
