# ADR 0021: The property hub on a Raspberry Pi 4

**Status:** Accepted (owner, 2026-11-30), after two red-team reviews and a blue-team review. Nothing has
run on a Pi or a Thread radio yet. Stages and gates are at the end; each "must" below is a requirement
until its stage passes, not a description of today's code.

## Context
The hub has only run on development machines. The owner has a Raspberry Pi 4 Model B (Wi-Fi only, no
Ethernet, compact) and an ESP32-H2 dev kit for the Thread radio. Claude, on the owner's Mac, does
the software work. The review found faults in today's hub and firmware that matter on any host.

## Decision
1. **Role.** The Pi is the property's only authority (ADR 0004, 0010). Sensors, rules and the journal need
   neither the Mac nor the internet. The same `talos_hub` runs everywhere: there is no Pi fork.
2. **OS and services.** Raspberry Pi OS Lite 64-bit (Trixie), not a custom image. Native systemd services
   with their own users, not Docker. Compose stays a development stack.
3. **Thread without border routing.** OpenThread's `ot-daemon` drives the radio (RCP) and creates `wpan0`.
   Sensors only talk to the hub on the same Pi, so the mesh is not routed to the LAN. If `ot-daemon`
   fails stage 2, the fallback is OTBR on the host with routing and NAT64 off.
   - The hub gets a fixed extra address on `wpan0`: the dataset's mesh-local prefix plus a fixed,
     non-reserved interface id. A helper restores it and starts Thread after every daemon start. It adds
     the address in Linux, and `ot-daemon` copies it. Added in OpenThread, it never reached Linux.
   - CoAP listens on `[::]:5683` (`IPV6_V6ONLY`). It checks the receiving interface, and default-drop
     nftables allow that port on `wpan0` only. A missing radio or firewall is a reported
     fault; it never stops the hub (`Wants=`, not `Requires=`).
   - A dataset mismatch is a fault and is never overwritten. **No in-place dataset rotation**: every node
     is reprovisioned over USB, because the firmware writes its stored dataset at every start.
4. **Storage failures must not lose alarms.**
   - Each engine mutation (observation with its rule actions, ACK, tick, request, hand-off, arm, config,
     reset) is one atomic journal batch. Engine state, dedup and pending work change only if it commits.
   - A **storage** failure is retryable: CoAP sends no ACK and caches nothing (5.03), and HTTP answers 503.
     Permanent rejections are still ACKed. Withholding the ACK alone would be wrong: a stored
     observation would come back as a duplicate and its rules would never run.
   - If a commit's outcome is uncertain, the hub exits and rebuilds from the journal.
   - **A full disk still means no alarm.** Low-space warnings, bounded logs and a reserve file reduce the
     risk. A node holds 32 events in RAM and its newest 8 unacknowledged P0s across a reboot.
5. **Time (the Pi 4 has no RTC).**
   - Ingest and journaling never wait for NTP, and alarms are never held for it.
   - TTLs and verification windows use a clock that wall-clock steps can't move.
   - After a reboot with untrusted time, commands from before the reboot expire and maintenance ends,
     so an open lid alarms. Security rules still respect the arm mode.
   - Data of unknown age is never fresh. Config revisions are monotonic without relying on the clock.
   - A battery-backed RTC is added before home use. It does not replace these rules.
6. **Updates.**
   - One linux/arm64 Trixie artifact, built on the Mac in a digest-pinned container from
     `git archive <commit>`. That exact file is tested and deployed, not rebuilt. It must also pass a
     smoke test on the Pi's Cortex-A72.
   - Stage → verify → durable `pending` record → atomic `current` symlink → restart → health check →
     remove `pending` (the commit point). At boot, a root unit undoes any pending update before the
     hub starts. Rollback changes the **binary only, never the database**.
   - The previous release must read everything the new one writes. The reader ships a release before
     the writer, config changes ship separately, and no migration is destructive.
   - Restoring a backup is an owner-run disaster recovery: ingest stopped, arm mode confirmed.
   - Deploys happen only when the owner asks. OS security updates are automatic; reboots are not.
7. **Trust.**
   - **Bench:** Claude has full sudo, so it is root and effectively the owner. Token separation only
     prevents mistakes. The system must not be relied on as an alarm.
   - **Home:** reflash the Pi, rotate every key, token and dataset, and reprovision the nodes. Claude has no root
     and no owner, device or signing keys. It can stage releases and run one fixed `apply` command.
     The Pi installs only a manifest the owner signed (`ssh-keygen -Y`, hardware-backed key) for a
     newer version. App bundles carry no units, hooks or updater.
   - Nodes do not verify the hub's release signature, so once sensor updates are turned on (real
     boards refuse them, see Sensor updates), Pi root can serve them unsigned firmware. Secure
     Boot with a key Claude can't use is that boundary. Burning its eFuses is the owner's decision.
8. **Access.** SSH with keys only, over the LAN, with a host key verified out of band. No port forwarding. The
   API stays on loopback (`ssh -L` from the Mac) until there is TLS or an owner-controlled VPN (ADR 0015).
9. **Secrets.**
   - On the Pi: `/etc/talos`, readable only by the service that needs each file; data in `/var/lib/talos`.
   - Backups are encrypted on the Pi to the owner's public key, with one copy off the Mac. The
     git-ignored `secrets/` folder is not a backup.
   - Keys must not enter Docker build contexts (`deploy/tests/docker_context_test.sh`).
10. **Alarm output.** Today Talos can claim detection, logging and best-effort internet notification, not an
    alarm. Home use needs a separately powered siren that works without the internet. With no UPS, it
    does not cover a power cut to the Pi.

## Implemented
- **Item 4 (2026-11-30):**
  - `BatchJournal` and `IJournal::begin/commit/rollback` make each public `HubEngine` call one
    batch. It opens at the first append, after a copy of the state, pending list and dedup tracker. A mutation that
    writes nothing costs nothing. After one failed append the batch refuses the rest, because SQLite may
    already have rolled back and would store the next one on its own.
  - `SqliteJournal` uses `BEGIN IMMEDIATE` with a 5 s busy timeout. After any failed batch it compares the
    file's last sequence number with its own. If it can't confirm it, it returns `journal_uncertain`:
    the engine refuses every change and `talos_hub` exits with status 3.
  - A rule that fails for a reason a retry can't fix keeps the observation accepted
    (`talos_rule_errors_total`), so one event can't block a node's queue.
  - If one event of a CoAP frame can't be stored, none is ACKed; those already stored are duplicates on the retry.
  - The Frigate connector used to mark a detection as sent before the hub had stored it. It now retries
    on 5xx, 429 and network errors.
  - Tests fail every append in turn, and the commit, at the engine, HTTP and CoAP layers.

- **Item 5 and hub health (2026-11-30):**
  - `HubClock` runs on the boot clock plus an offset, so wall-clock steps can't move a deadline. The
    offset is saved next to the database with the kernel's boot id: a hub restart without a reboot
    continues the same time. After a reboot, an unsynchronised clock never starts behind the journal.
  - The hub moves to synchronised time (2 s or more off) only when no command is active. Stored device times,
    OTA offers and rate limits move by the same step. Before a step **back**, maintenance ends and that is stored;
    if it can't be, the clock stays. Without the shift, a dead device's last report would lie in
    the future and look recent.
  - After a reboot with untrusted time, waiting commands expire and maintenance ends in one batch, before the
    hub serves. If that can't be stored, the hub exits (status 3) and the supervisor retries.
    Every Pi boot without an RTC takes this path, because the hub doesn't wait for NTP.
  - While time is untrusted, a scheduled rule limited to armed modes runs at any hour, and other
    scheduled rules don't run. An HTTP report whose boot epoch looks impossible gets 503, not a permanent refusal.
  - Node config revisions are always above the last one sent to or applied by the node.
  - `/v1/health` reports the exact build, the config revision and problem codes: `storage_failing`,
    `journal_uncertain`, `disk_low` (under 512 MiB), `config_not_applied`, `coap_not_receiving`, `clock_untrusted`
    and `journal_ahead_of_clock`. It always answers 200, so a full disk can't cause a restart loop.
  - The hub sends systemd `READY=1`, then `WATCHDOG=1` after a tick, if the CoAP loop is turning over. It doesn't
    depend on the disk or the radio.
  - Not covered: a hang in the HTTP server alone, and JWT expiry while time is untrusted (the Pi uses local tokens).

- **Sensor firmware (2026-11-30):**
  - **Order:** a clear or a state report (motion, contact, tamper) waits until every older alert from its
    source is acknowledged. Overtaking one made the hub file the alert as history and never alarm. Order comes
    from `(boot_epoch, seq)`, so it holds across a reboot. Alerts never wait, and a waiting event is never "due",
    so it adds no wakeups of its own. The source is the hub capability: a tamper cause is one for the whole node.
  - **Reattach:** OpenThread's attach backoff is capped at 60 s (default 20 min) with 5 s of jitter, through
    ESP-IDF's custom header (`firmware/esp_idf/openthread/`). On each detached-to-attached edge the node
    sends its waiting events at once, at most every 10 s; in an outage that is one probe with its most
    important event. The battery cost and real reattach times need the bench.
  - **Download:** a node whose download stalls sends a *new* progress report after 5 s, then at doubling intervals
    up to 40 s (a resend is a replay to the hub). It stays awake only for 120 s after progress in this boot, and
    the next offer resumes it. An unfinished download used to keep it awake for good. Campaigns
    lived in hub memory then. They're stored now (see Sensor updates).

- **Item 3, device listener (2026-11-30):**
  - CoAP binds IPv4 or IPv6 (`IPV6_V6ONLY`). `coap.interface` is compared by name for every datagram, not bound:
    binding would stop the hub with the radio unplugged, and go deaf when `wpan0` is recreated. Datagrams from other
    interfaces are counted (`coap_wrong_interface`) and dropped, as are multicast and truncated ones.
  - Replies come from the address the node used. A missing interface is the health problem
    `radio_interface_missing`; it doesn't affect the watchdog.
  - Failed authentication has one budget per /64 and interface, so an attacker can't get more by changing
    addresses. All mesh nodes share a /64, so replays keep one budget per address.

- **Thread start-up (2026-11-30, simulated radio only):**
  - `talos_thread_up.py --watch` keeps Thread up and restores the address in Linux after each `ot-daemon` restart.
  - `lifecycle.py`: 100 of 100 restarts (SIGKILL and SIGTERM in turn) recovered, the slowest in 18.1 s, with no
    unplanned exits. `ot-daemon` **exits** (code 5) on a radio error at start-up and doesn't retry, so its unit
    restarts it without a limit, after a pause. With no pause, the next start failed in simulation.
  - `roundtrip.py`: the real firmware code, as a sleepy child in a second container, reports to the real
    `talos_hub` through faults. **100 of 100 faults passed:** all 202 door events were recorded once and in order,
    with no unplanned exits (Thread killed or stopped, radio process killed, hub killed, sensor's Thread
    restarted; slowest recovery 39.8 s). The Pi's Release `ot-daemon` (`build_otd.sh`) passed the same 100 faults (slowest 40.2 s) and 100 restarts
    (slowest 18.1 s), as the Debug build did. **The stage 2 gate passed, in simulation.** The sensor's `ot-daemon` is
    an FTD build acting as a sleepy child; the real MTD firmware and a real radio need hardware.
  - **Outages of the hub's router (OTNS, `tools/otns/hub_outage.py`):** after 5, 30 and 70 minutes down, 15 of 15
    runs reconnected every sensor that had the firmware's settings. The slowest took 48, 78 and 66 s from the
    radio's return, including the router's 15 s restart (`hardware/results/otns-hub-outage.md`). Sensors with
    OpenThread's defaults took about 250–309 s. Those times barely vary between runs despite the random jitter,
    which is unexplained, so they are only a rough comparison. OTNS uses its own OpenThread commit, not ESP-IDF's.
    Real reattach times and the battery cost need the bench.

- **Build and updates (2026-11-30; nothing has run on a Pi):**
  - `build_release.sh` builds and tests in the pinned container, from `git archive`. It uses **clang**: Trixie's
    GCC 14.2.0-19 crashes on googletest's `TEST_P` (arm64), and one compiler must build both tests and release.
  - `talos_update.py`: `stage`, `apply`, `resolve`. Tests cut the power before every step of an update, and again
    before every step of its recovery. `resolve` also runs when the updater is killed (`ExecStopPost`).
  - `talos_hub check-data` runs the hub's core on a private copy of the live database. The updater asks the new
    build before switching. Going back is an ordinary `apply`, so it passes the same check. A journal entry of
    an unknown kind stops an older hub from starting, so this matters.
  - CI writes every kind of stored data and has `PREVIOUS_HUB_RELEASE` read it. A new kind without a sample
    doesn't compile. Nothing is deployed yet, so that release is the first build with `check-data`.
  - Health lists `update_blockers` (`commands_active`, `sensor_update_active`). The updater refuses while there
    is one. The check comes just before the switch, so a command can still arrive in between; it is journaled
    and survives the restart.
  - `hubctl`: bootstrap, deploy, rollback, status, logs and backup; `install.sh` sets up the Pi without replacing
    anything in `/etc/talos`. Backups are encrypted on the Pi. A 256 MiB reserve is released below 128 MiB free.
  - Restoring is a manual owner procedure (`docs/operations/hub-pi.md`), not a command. The stage 3 gate
    passed in simulation. `tools/backup_test` backs up a running
    hub with the real `age` and restores it onto an empty setup, in a container (2026-11-30). A wrong key, a cut-off
    backup and a changed one are all refused. A restore on a Pi is stage 4 work.

## Sensor updates (stage 1d, approved 2026-11-30; not finished)
Found 2026-11-30, after the review; both red teams and the stage list missed it. The simulator had working
flash, and REQ-004 said `verified_sim`, which hid that the ESP32-H2 `Flash` adapter was a stub (ADR 0013).

**Rule: real boards refuse every update** (`CONFIG_TALOS_OTA_ENABLED` is off, and CI checks it) until updates pass
their tests on real boards. Only the boards those tests run on are built with it on.

**Done (simulated and compiled; no real board has run it):**
- **One frozen layout** (`partitions.csv`) for development and production, with its table at 0xF000. It reserves 32 KiB
  for a trial's proof and 832 KiB for recovery. `check_flash.py` fails CI if the layout changes, or if an image leaves
  less than 15 % of its slot free. It must not change once a board is provisioned.
- **The bootloader decides, and the record follows.** `Ota::boot()` starts from the slot that is really running. The
  old code could take an approved update for a rollback after a power cut, and its next update would then have
  erased the running image. The record is saved before the bootloader is told. A failed trial's slot is made
  unbootable: with no usable boot record, the bootloader starts a rejected image again, with no rollback.
- **Trials** stay awake (a deep-sleep wake is a reset, which ended the trial by accident) and go back after 10 minutes.
  A timer outside the main loop does the same a minute later. An image that dies before its first line is tried twice.
- **Proof:** a version becomes permanent only after it has shown it can install another. On trial, it downloads a
  16 KiB file from the hub, using the same offer, erase, write and digest code as an update. It writes the file to
  `ota_proof` and reads it back, so the old image stays untouched. Until it passes, it keeps asking, and it goes back
  at its deadline. The board's safe state is still required.
  - The file depends on the device and version, so an old copy left in flash can't pass.
  - The hub makes it on demand, with no campaign, so a hub restart doesn't undo a good update. It is sent as
    an offer of version 0, which firmware without the proof refuses. **Update the hub before any firmware that has
    the proof:** with an older hub, the trial gets no proof and goes back.
- **Crash loops** (`crash_guard.h`, checked before the sensors, USB and radio start): five crashes without good running
  in between send an approved version back to the previous one.
  - The score is in memory that survives a crash. Clean deep-sleep wakes and time awake lower it. Hub ACKs don't, or
    a version that crashes just after reporting would never be caught. Power losses, brownouts and USB resets clear it:
    tired cells reset a node too. A trial's crashes aren't counted against the old version.
  - It goes back only to an image that was approved and hasn't been touched since, and keeps it after 60 s, without the
    hub. If that one fails too (two tries), it stays where it is and still takes updates. It reports `rolled_back`.
  - A power cut between recording the fall-back and switching would have left a record that refused every update for
    good. The power-cut test found this. A normal start now clears that record, and the record alone refuses nothing.
  - Not covered: an approved image that crashes before `app_main`. That it survives a panic and a watchdog reset on
    real hardware is a bench check.
- **Versions:** an image built as a different version than its offer is refused before it starts
  (`TALOS_FW_VERSION`, a whole number, not git's description).
- **Tests:** `firmware/sim/boot_model.h` models the bootloader from the ESP-IDF v5.5.6 source, where a boot record is
  erased and then written. `ota_boot_test` cuts the power before every stored change of a good update and of a failed
  trial, and again during the restart. Each time the node must run a whole image, know which one, and take the next update.

**Recovery goes in a third OTA slot (`ota_2`), not a factory one.** ESP-IDF's anti-rollback doesn't support a factory
app. Its source also says "only two ota_app", so three slots with anti-rollback **must be tested with emulated eFuses
before any production board**. Of the slots, the bootloader tries `ota_2` last. A first, size-only version was
536,608 bytes, or 589,824 bytes in the unsigned production build: about 30 % of the slot stays free.
- **It can't outlive a secure-version bump.** A bump locks out every image with a lower version, the
  recovery image included. So never bump it until the recovery image has been replaced with one that has the new version
  (a separate, owner-approved step). It must never carry a *higher* version either: if it were ever marked valid, it
  would lock out every app for good (`BootModel.ARecoveryImageWithAHighSecureVersionCouldLockOutEveryApp`).

**The recovery program** (`firmware/portable/recovery.h`, `firmware/esp_idf_recovery`; simulated and compiled only):
- **When it runs:** neither app can be loaded, or the approved one keeps crashing and there's no previous one to go back
  to. An update that is already downloaded and ready is tried first. It starts no sensors, rails or lamps.
- **It protects itself before it erases or writes anything** (`anchor_recovery`): the bootloader then goes back to it.
  It first did this only before handing an image over, and the power-cut test found that this could **brick a
  board**. As soon as a download is whole, the bootloader starts it ahead of `ota_2` after a power cut, with no trial.
  If that image dies before its first line, the board restarts it for ever. This also covers a download the app started.
  - The simulator had hidden this. It took a few written bytes for a whole image; now it needs all of them.
- **What it installs:** any version the hub offers, older ones too (anti-rollback still applies in the bootloader). It
  keeps the approved image and writes the other slot. The new image passes the usual trial and proof. If that fails, recovery
  comes back, erases it, and reports why. Nothing can erase or write `ota_2`.
- **Battery:** the radio is on in short sessions. With no hub: 2 minutes, then 5 minutes to an hour off. With a hub but
  nothing to do: about 10 seconds, every 5 minutes in the first hour and then hourly. **So a fix can take an hour to
  start.** A stalled download pauses and resumes. After its own crash it waits 15 minutes with the radio off. In
  simulation the radio was on under 4 % of a week with no hub, and under 1 % of a day with an idle one. What that
  costs, also with the rails as the app left them, is a bench check.
- **The hub** shows the node as `FAULTED: NOT SENSING`, also while recovery downloads. When the node goes quiet it is
  `OFFLINE`, still with that note, and an open lid doesn't hide it. An image that failed isn't offered again without a new campaign.
- A hub reboot request makes it try the app again, with five new crashes allowed. Until it protects itself, so does a
  power cut, because that clears the crash score.
- CI fails unless the production app and recovery images have the same secure version.

**Across versions** (`firmware/tests/update_chain.py`, in CI): separate firmware builds, this one and
`PREVIOUS_FIRMWARE_RELEASE`, take turns on one board's storage. They use real hubs, this one and
`PREVIOUS_HUB_RELEASE`, with signed releases over UDP. Until the first firmware release, the pin is the first commit
with the test programs. Both builds must read each other's update record, identity, key and Thread settings. It covers
several updates in a row, a hub that doesn't serve the proof, and bad images. It also covers going back to the old
build after a crash loop, and the **old** recovery program fixing a newer board. Builds with a changed update record, or
with the identity in a new place, fail it.
- **It found two hub faults.** A node reports its last failure until its next update starts, and the hub took that as
  the new campaign's result. After one bad download, every later campaign failed without an offer, also after restarts.
  After a rollback, a fix could be cancelled right after it was offered. A failure now counts only once
  that campaign has started downloading.

**Anti-rollback with three slots:** every power-cut test also runs with anti-rollback on in the bootloader model. In
the ESP-IDF source, choosing a slot works for any number of slots. Still needed: **a board test before any production
board is provisioned**. `sdkconfig.efuse_test` builds a bench-only image with ESP-IDF's emulated eFuses. ESP-IDF runs
that emulation on the chip, so it needs a board. CI fails if any other build turns emulation on.

**Raising the secure version** is an owner decision, and can't be undone. The model shows why the order matters:
1. Replace the recovery image on **every** board over USB with one that has the new secure version. Until step 2 is done,
   recovery can install only images with the new version. If it starts an install, it burns that version, and the
   board's own apps can't start again.
2. Then release an app with the new version. Nothing is burned until it has passed its trial and proof.

If step 2 comes first, both the previous app and recovery are locked out for good. The board still runs and takes
updates, but it has no last resort.

**Rollout rules** (hub only, so they can't lock out a fix; `overrideRollout` skips them all):
- One device updates at a time. A new image goes to one device first. Others wait until it has run there for 24 hours,
  and that device must still be healthy and on that version. The owner starts each update.
- If an image fails on any device, it stops for all of them, also when it's a crash loop after approval. Another image
  isn't held up. A device in recovery needs no soak: it isn't sensing.
- Campaigns and their results are stored (`firmware_campaigns`; older hubs ignore the table). Before, a hub restart
  forgot them. If one can't be stored, it doesn't start.
- The soak counts only from when the hub's time is trusted, so correcting the Pi's clock can't pass for a day.
- The hub's own updates wait only for a device that is downloading or on trial, and was heard from in the last 15
  minutes. Before, one campaign for an offline device blocked them for good.

**Still to do, before any real board takes an update:** tests on real boards, including the emulated-eFuse build. Then a
canary that updates twice, before a wider rollout (stage 6). The hub can't know that a canary needs a second update; that
is a release step.

## Layout
| Path | Holds |
|---|---|
| `deploy/hub-pi/` | systemd units, firewall, config templates, build recipe, `versions.lock` |
| `tools/hubctl/` | setup, deploy, rollback, status and backup commands, with tests |
| `firmware/rcp/` | radio build settings |
| `docs/operations/hub-pi.md` | setup and recovery runbook |

## Rejected
- **Full OTBR first:** adds routing, NAT64 and mDNS that nothing here uses. It stays the fallback.
- **Docker on the Pi:** adds layers to USB, TUN, the watchdog and recovery.
- **A custom image or A/B OS:** too much for one Pi. A timed spare-card restore replaces it.
- **Restoring the database on rollback:** it would lose acknowledged alerts and could change the arm mode.
- **Holding commands until NTP syncs:** it would silently suppress alarms during an internet outage.

## Stages and gates
| Stage | Gate |
|---|---|
| 0 Groundwork | A dummy key can't enter a build context; versions are pinned |
| 1 Hub and firmware fixes | Every injected storage failure retries to exactly one alarm (also ASan and UBSan) |
| 2 Simulated Thread | Authenticated round trips survive 100 restarts and reconnects; otherwise try OTBR |
| 3 Build and updates | A forced stop at every update step recovers; N-1 reads N's data |
| 4 Pi without the radio | 20 power cuts; full card, clock steps, Wi-Fi loss, rollback and restore |
| 5 Radio and sensors | One board, then three: alerts, outages, range, reconnects |
| 6 Sensor updates | Needs real-board OTA first (see Sensor updates). One canary, then three; 7-day soak (bench-ready, not alarm-ready) |
| 7 Home | Trust changes drilled, RTC and siren fitted, another 7-day soak. Every sensor triggers the siren offline |

## Open
- Update approval key (security key or Touch ID), a second dev kit, the RTC and siren parts, sensor
  Secure Boot, and phone access: owner decisions, none needed before stage 4.
- Unproven: `ot-daemon` recovery, the fixed address across replugs, range near the Pi, reattach after long outages,
  Thread OTA, SD-card behaviour in power cuts, and batch cost as the journal grows.
