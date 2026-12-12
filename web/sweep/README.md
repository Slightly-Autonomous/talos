# The UI sweep (watchingeye)

`pnpm -C web sweep` starts a real hub (fresh journal), the virtual devices (devsim) and the built site, then
checks every screen in each scenario of `eye.config.ts` against `web/style.yaml`, WCAG 2.2, keyboard and hover
reachability, and the hub's own data. It needs `bazel build //server:talos_hub` and ports 8080, 8090, 4173 and
UDP 5683 free (not alongside `pnpm -C web e2e`).

One check, one scenario, fast: `npx watchingeye probe <screen|keys|hover|axe|monkey> --config playwright.sweep.config.ts --scenario intrusion`.

## What Talos gives the sweep

| Where                                | What                                                                                                                                                                                                                                                                                               |
| ------------------------------------ | -------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------- |
| `talos.ts` `truthOf()`               | The hub's own verdicts per device: `health` (HEALTHY pass, DEGRADED or LOW_POWER warn, FAULTED fail, anything else unknown; a recorder view takes the worse of itself and its camera), `command` (the latest command: only VERIFIED is pass, UNVERIFIED or UNKNOWN warn, FAILED fail) and `stream` |
| `eye.config.ts` `evidence.verdicts`  | Every colour in `style.yaml` (good, warn, bad) is checked against that truth, so amber or green the hub does not back is a finding, not only green                                                                                                                                                 |
| `data-device`, `data-eye-check`      | Each dot, ring, row and camera card names its device and the check it shows (`health`, `command`, `stream`)                                                                                                                                                                                        |
| `data-eye-volatile`                  | The live timeline changes on its own and is not compared across actions                                                                                                                                                                                                                            |
| `src/hub/eyeHook.ts`                 | The in-app hook (`watchingeye/app`): clears browser storage before a replay and saves what the site held (connection, journal position, arm mode) beside every screen. Does nothing unless watchingeye opened the page                                                                             |
| `talos.ts` `reset()` + `reuse: true` | Replays share one Talos: the hub restarts on a fresh journal and devsim's `POST /__eye/reset` reboots every virtual device (faults cleared, doors and lids closed, new boot epoch)                                                                                                                 |
| `talos.ts` `startTalos()`            | watchingeye's `portsFree` and `startProcess({ udp: [5683], retries })` handle the hub's CoAP port and a hub that exits at once                                                                                                                                                                     |

Real bugs it found get a test (vitest or e2e) beside the fix; checker false alarms are fixed in watchingeye with a
self-test.
