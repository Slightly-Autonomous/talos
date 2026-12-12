# Talos

An open-source, **local-first spatial security and automation platform** for houses and other properties.

- Modular battery/solar sensor nodes: an ESP32-H2-class controller with four coplanar sensor-module slots.
- A local hub that owns all events, state, rules and commands, and works without internet.
- A deterministic digital twin that runs the real production logic in CI.
- A website (PWA first). Optional cloud and observability are never in the alarm path.

> **Status: Phase 8 started (hardware bring-up prep).** Contracts, domain core, an L1 twin (29 scenarios), `talos_hub` (SQLite journal, HTTP API with live events, token auth, optional Supabase copy, Docker/Railway deploys), and a website with live floor plan, replay, engineering, simulation, plus layout and rule editors over versioned, journaled configuration, backed by browser E2E; portable device firmware (drivers, debounce, retry, power admission, A/B OTA) tested on a register-level virtual board against the real hub, and compiled for ESP32-H2 in CI; CoAP device ingress with HMAC-authenticated frames, Ed25519-signed OTA campaigns delivered end to end to virtual nodes, device health projection, metrics and an optional Prometheus/Grafana profile; Supabase sign-in, an MCP server for AI assistants (policy-capped, no unlock/disarm), a webhook notifier and a Frigate NVR connector; a dev-kit bring-up guide, HIL test suite and manufacturing release checklist ready for the first real hardware. Nothing has run on real hardware or a real Thread network yet, and wireless updates work only on virtual nodes: real boards refuse them (ADR 0021). See [roadmap](#roadmap). Everything is experimental and is not a certified alarm or life-safety system.

![The live view during a simulated backyard intrusion: the floor plan centred, the backyard zone lit, a green ring on the patio speaker for its verified warning, and the last minutes as marks on a timeline](docs/walkthrough/04-live-intrusion-verified-warning.png)

## Quick start

Prerequisites: [bazelisk](https://github.com/bazelbuild/bazelisk), a C++20 compiler (Apple clang 17 / GCC 13+), Node ≥ 20.19 and pnpm 10.

```bash
bazel test //...                    # all C++ tests
```

```bash
bazel test --config=asan //...      # under AddressSanitizer (also: --config=ubsan)
```

```bash
pnpm install && pnpm ts:check       # proto codegen + all TS typecheck/tests + web lint/build
```

```bash
pnpm proto:lint                     # buf lint on contracts/proto
```

```bash
bazel run //server:talos_hub -- --config $PWD/deploy/config/hub.dev.yaml   # then: curl localhost:8080/v1/health
```

See [`deploy/README.md`](deploy/README.md) for Docker Compose, Supabase and Railway.

Run the website against that hub, with virtual devices (log in with `dev-owner-token`):

```bash
pnpm --filter @talos/devsim start
```

```bash
pnpm -C web dev                     # http://localhost:5173
```

```bash
pnpm -C web e2e                     # browser E2E: boots hub + devsim + web itself
```

```bash
bazel run //simulation/runner:talos_sim -- $PWD/simulation/scenarios/scenarios/backyard_intrusion_at_2am.yaml --root $PWD/simulation/scenarios
```

## The website

The website is a pure client of the hub: it shows what the hub reports, and nothing is shown as true unless
the hub's own data says so.
- Only a **verified** command is shown as a success. A device that acknowledged but was never seen to act
  stays **unverified**.
- Missing or stale data shows as **unknown**, never as fine. If the hub goes away, every reading turns unknown
  at once.
- Zones are shaded as regions. A motion sensor cannot say where in a zone someone is, so the site never draws
  a track.

The live view is the floor plan and little else:
- **Zones** shade with motion.
- **Dots** are devices, coloured by health.
- **Rings** around dots are each device's latest command: green only when verified.
- **Marks** along the timeline are the last minutes of events.

Pointing at anything says what it is. Clicking a device opens its details: sensors, enclosure, maintenance,
commands and, for a camera, its stream and snapshots.

| | |
|---|---|
| ![A speaker that acknowledged the warning but never played it: a dashed amber ring, its tip, and its details opened beside the plan](docs/walkthrough/07-live-unverified-speaker.png) | ![Replay at the end of the day, with a heat map of where motion was](docs/walkthrough/09-replay-end-with-heatmap.png) |
| Click a device for its details. A speaker that answers but never plays stays **unverified**. | **Replay**: the property at any moment, with a heat map of activity. |
| ![The rule editor previewing what a rule would have done against recorded history](docs/walkthrough/11-configure-rule-editor-preview.png) | ![The simulator: virtual devices, their state and faults that can be switched on](docs/walkthrough/03-simulation-panel.png) |
| **Rules** are previewed against recorded history before they are saved. | **Simulation**: virtual devices over the same device API real nodes use, with faults on demand. |

Every screen is in [`docs/walkthrough/`](docs/walkthrough/). `pnpm -C web walkthrough` regenerates them
against a real hub and the virtual devices.

**Style.** [`web/style.yaml`](web/style.yaml) is the one place the look is written down:
- a near-black ground, Inter and JetBrains Mono, white as the only accent;
- colour only for a verdict (pass, fail, warning);
- the type, spacing and radius scales.

**Checking the UI.** `pnpm -C web sweep` runs [watchingeye](https://github.com/Slightly-Autonomous/watchingeye) over a
real hub, devsim and the built site, in five states: quiet, intrusion, silent speaker, door open and hub gone.

It checks every screen for:
- text that overlaps or is clipped;
- WCAG 2.2 and keyboard focus;
- colours and sizes outside `style.yaml`;
- a reload or undo that loses a change;
- any success shown that the hub's data does not back.

Findings and replay specs go to `web/.ui-sweep/`. A real bug gets a test in this repository. A false alarm gets
fixed in watchingeye, with a self-test.

## Repository map
| Path | What |
|---|---|
| `contracts/proto/talos/v1` | Protobuf contracts (the wire/storage schema) |
| `contracts/manifests` | Sample board/module/property YAML. **All numbers provisional** |
| `core/` | Pure C++20 domain core: journal, ingest/dedup, state/replay, commands, policy, rules, manifest validator |
| `codec/` | Proto ↔ core mapping and the YAML loader |
| `simulation/` | Digital twin: world, virtual devices/transport, scenario runner, scenario corpus |
| `server/` | `talos_hub`: SQLite journal, HTTP API v1 + SSE, auth, config switches |
| `packages/contracts` | Generated TypeScript contracts and typed `HubClient` |
| `connectors/supabase_sync` | Optional read-only Supabase copy |
| `connectors/mcp_server` | MCP server for AI assistants (agent principal, policy-capped) |
| `connectors/webhook_notifier` | `notify` commands → ntfy/JSON webhooks |
| `connectors/frigate` | Frigate NVR detections → camera observations |
| `deploy/` | Dev config, Docker Compose, Railway templates, Supabase migrations |
| `web/` | React + TypeScript website: live floor plan, replay, engineering, simulation (Playwright E2E) |
| `tools/devsim` | Virtual devices for the dev property, over the hub's device API |
| `docs/` | Architecture, ADRs, open decisions, security invariants, requirements, original spec |
| `firmware/` | Portable device firmware, virtual board (L2 twin), ESP32-H2 project |
| `common/` | Shared portable code (SHA-256/HMAC, CoAP codec) |
| `hardware/` | Provisional BOMs (dev-kit rig, mainboard candidates); KiCad later |
| `tests/hil/` | Hardware-in-the-loop tests (pytest-embedded, manual workflow) |
| `observability/` | Placeholder (profile lives in `deploy/observability`) |

API reference: [`docs/api.md`](docs/api.md). Start with [`docs/architecture/overview.md`](docs/architecture/overview.md) and [`docs/decisions/`](docs/decisions/README.md).

## Roadmap
0–1. Repo, contracts, deterministic core
2. Deterministic L1 digital twin and scenario runner
3. Local hub: SQLite journal, API, auth
4. Website: live state, replay; 4b: versioned config, layout and rule editors
5. Portable firmware on virtual hardware, then ESP-IDF
6. Thread/CoAP, OTA, observability, hardening
7. Optional Supabase/Railway, MCP connector
8. Dev-board validation, custom PCB, manufacturing ← *here* (needs real hardware)

## License
Apache-2.0. See [LICENSE](LICENSE).
