# Hub HTTP API v1

The API is JSON over HTTP using the protobuf JSON mapping. The schemas are in `contracts/proto/talos/api/v1/api.proto`, and a typed client is in `packages/contracts/src/client.ts`. A local hub and a cloud-hosted hub serve the same contract (ADR 0010).

**Auth:** `Authorization: Bearer <token>`.
- **Principals** (people and agents) use local tokens, or Supabase JWTs in `AUTH_MODE_SUPABASE` (ADR 0015).
- **Devices** use device tokens for the HTTP device API.
- Tokens never go in URLs.

## Public
| Method | Path | Notes |
|---|---|---|
| GET | `/v1/health` | Public, always 200. `status` is `ok` or `degraded`, with `buildId`, `configRevision` and stable `problems` codes (ADR 0021): `storage_failing`, `journal_uncertain`, `disk_low`, `config_not_applied`, `coap_not_receiving`, `clock_untrusted`, `journal_ahead_of_clock`, `radio_interface_missing`. `updateBlockers` says what a restart would interrupt: `commands_active`, `sensor_update_active` |

## Principals
| Method | Path | Notes |
|---|---|---|
| GET | `/v1/property` | Current layout (`talos.v1.Property`) |
| GET | `/v1/state` | Capabilities with freshness, arm mode, commands |
| GET | `/v1/state_at?t=<unix_ms>` | Journal-prefix state at a past instant |
| GET | `/v1/journal?after=&limit=` | Paged journal (also the sync outbox); max 500 per page |
| GET | `/v1/events?after=` | Server-Sent Events of new journal entries (use fetch streaming). At most 4 streams per principal; the last slots are reserved for owners (503 beyond) |
| POST | `/v1/arm` | `{mode}`. Raising protection needs benign_output; lowering it (disarm, or away → home) needs a human with a security-critical grant |
| POST | `/v1/commands` | `CommandRequest` → 202 with status (denied/dispatched/…). Ids starting `cmd:` are reserved for rules (400). Rate limited per principal (429); a denied request never holds its id against other principals, and past a per-principal audit budget denials are answered but not journaled |
| GET | `/v1/commands/{id}` | Lifecycle, outcome (only `VERIFIED` is success), history |
| GET | `/v1/config[?at=]` | Versioned layout and rules (ADR 0012) |
| PUT | `/v1/config` | `{baseRevision, document}`; owner only; 409 on conflict |
| POST | `/v1/rules/preview` | Dry-run a rule against history; dispatches nothing |
| GET | `/v1/health/devices` | Health projection per device (ADR 0014) |
| GET | `/v1/diagnostics?device_id=` | Recent device diagnostics (never the journal) |
| GET | `/v1/media/{device}/{mediaId}/snapshot.jpg` or `clip.mp4` | Camera media from the recorder (ADR 0020). Humans with at least a `sensitive_read` grant only (agents and rules never see images); only a media id one of that device's journaled observations named (404 otherwise, and the recorder is not asked); 503 with no `media.frigate_url` configured; 502 if the recorder fails or the clip exceeds `media.max_clip_bytes` |
| POST | `/v1/devices/{id}/config` | Desired node config; owner only |
| POST | `/v1/devices/{id}/sequence/reset` | Forget the device's source positions (journaled `SourceReset`); owner only. Use after a poisoned boot epoch or a reflash, together with a key rotation (ADR 0008) |
| POST | `/v1/firmware/releases` | `{manifest, image}`; Ed25519 signature from an owner key; owner only. Keyed by (board, revision, version); an existing release is never replaced (409); version is a build number 1..4294967295 |
| GET | `/v1/firmware/releases` | Verified releases (signatures omitted) |
| POST | `/v1/firmware/campaigns` | `{deviceId, version, overrideRollout}`; owner only. 409 `rollout_busy` (one device at a time), `rollout_soaking` (a new image must first run for 24 hours on one healthy device) or `rollout_halted` (the image failed on a device). `overrideRollout` skips these rules, for an urgent fix (ADR 0021) |
| GET | `/v1/firmware/campaigns/{device}` | Campaign state |
| GET | `/metrics` | Prometheus text, bounded labels |

## Devices (HTTP device API)
| Method | Path | Notes |
|---|---|---|
| POST | `/v1/devices/observations` | A device may only report for itself. `eventId` must start with `<device_id>:` (at most 128 of `[A-Za-z0-9_:@.-]`); `eventType` (at most 64 of `[a-z0-9._]`) must fit the payload (e.g. `lock.unlocked` only with `locked:false`). Boot epochs are Unix seconds for HTTP adapters, at most hub time + 300 s |
| | *any write* | **503** (`storage_error`, `journal_uncertain`, or `clock_untrusted` for a device report): nothing was stored. Keep what you sent and retry; CoAP nodes get `5.03` with no ACKs (ADR 0021) |
| POST | `/v1/devices/acks` | Only the command's target may ACK. `detail` at most 256 bytes |
| GET | `/v1/devices/commands` | Drains pending commands for this device |

## Devices (CoAP/UDP, ADR 0014)
`POST coap://hub:5683/d/<device_id>/e` with a wire-format v1 frame and an HMAC tag keyed by the per-device secret. The piggybacked `2.04` reply carries authenticated ACKs, config and OTA items. Errors: `4.01` (unknown device or bad tag), `4.29` (rate limited), `4.00` and `4.04`. Only fresh frames (a new tag and an unseen `(boot_epoch, seq)`) spend the device's rate budget; replays and retransmissions spend the sender's own per-peer budget and get ACKs only.

## Errors
`ErrorResponse {code, message}` with status codes:

| Status | Codes |
|---|---|
| 400 | `invalid_request`, `invalid_json`, `invalid_config`, `invalid_release` |
| 401 | `unauthenticated` |
| 403 | `forbidden`, `denied` |
| 404 | `not_found` |
| 409 | `conflict` |
| 413 | `payload_too_large` |
| 429 | `rate_limited` |
