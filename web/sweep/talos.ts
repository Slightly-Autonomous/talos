// A real Talos for one UI-sweep scenario: the hub binary on a fresh journal, the devsim virtual devices, and the
// built website. Ports are the dev ones (8080 hub, 8090 devsim, 4173 site): the built site points at the hub
// and devsim, and the dev hub only answers pages from localhost:5173 or :4173 (CORS). So scenarios run one at a time.
import { mkdtempSync } from "node:fs";
import { tmpdir } from "node:os";
import { join, resolve } from "node:path";
import { portsFree, startProcess, type App, type Truth } from "watchingeye";

export const ROOT = resolve(import.meta.dirname, "../..");
export const HUB = "http://127.0.0.1:8080";
export const DEVSIM = "http://127.0.0.1:8090";
/** The development owner token (deploy/README.md). The dev config holds only its hash. */
export const TOKEN = "dev-owner-token";
/** The hub's CoAP port (deploy/config/hub.dev.yaml): UDP, so only watchingeye's port check sees it held. */
const COAP_UDP = 5683;

export type Talos = App & {
  /** Stop the hub, so the page loses its source of truth. */
  stopHub(): Promise<void>;
  /** A fresh hub journal and the virtual devices as they booted: watchingeye's reset between replays. */
  reset(): Promise<void>;
};

/** The hub binary on a fresh journal. watchingeye waits for its TCP and UDP ports and retries a hub that exits at once. */
function startHub(): Promise<App> {
  const journal = join(mkdtempSync(join(tmpdir(), "talos-sweep-")), "journal.db");
  return startProcess({
    command: process.env.TALOS_HUB_BIN ?? join(ROOT, "bazel-bin/server/talos_hub"),
    args: ["--config", join(ROOT, "deploy/config/hub.dev.yaml")],
    port: 8080,
    udp: [COAP_UDP],
    retries: 4,
    ready: "/v1/health",
    env: { TALOS_SQLITE_PATH: journal, TALOS_FRIGATE_URL: DEVSIM },
  });
}

export async function startTalos(): Promise<Talos> {
  const port = 4173;
  if (!(await portsFree([8080, 8090, port], [COAP_UDP])))
    throw new Error("ports 8080, 8090, 4173 or UDP 5683 still in use (an e2e run or dev server?)");
  let hub = await startHub();
  // tsx directly, not through pnpm: pnpm exits on SIGTERM before its child lets go of the port.
  const devsim = await startProcess({
    command: join(ROOT, "tools/devsim/node_modules/.bin/tsx"),
    args: ["src/main.ts"],
    cwd: join(ROOT, "tools/devsim"),
    port: 8090,
    ready: "/v1/sim/status",
    env: { HUB_URL: HUB, DEVSIM_PORT: "8090" },
    timeout_ms: 60_000,
  }).catch(async (e: unknown) => {
    await hub.close();
    throw e;
  });
  const web = await startProcess({
    command: "pnpm",
    args: [
      "exec",
      "vite",
      "preview",
      "--port",
      String(port),
      "--strictPort",
      "--host",
      "127.0.0.1",
    ],
    cwd: join(ROOT, "web"),
    port,
  }).catch(async (e: unknown) => {
    await Promise.all([hub.close(), devsim.close()]);
    throw e;
  });
  return {
    // The dev hub's CORS list names localhost, not 127.0.0.1.
    url: `http://localhost:${port}`,
    stopHub: () => hub.close(),
    kill: () => hub.close(),
    reset: async () => {
      await hub.close();
      hub = await startHub();
      const r = await fetch(`${DEVSIM}/__eye/reset`, {
        method: "POST",
        headers: { "content-type": "application/json" },
        body: "{}",
      });
      if (!r.ok) throw new Error(`devsim reset: ${r.status}`);
    },
    close: async () => {
      await Promise.all([web.close(), devsim.close(), hub.close()]);
    },
  };
}

/** Ask the virtual devices to do something (tools/devsim's control API). */
export async function sim(path: string, body: unknown): Promise<void> {
  const r = await fetch(DEVSIM + path, {
    method: "POST",
    headers: { "content-type": "application/json" },
    body: JSON.stringify(body),
  });
  if (!r.ok) throw new Error(`devsim ${path}: ${r.status} ${await r.text()}`);
}

/** Call the hub as the owner. */
export async function hub(path: string, body: unknown): Promise<void> {
  const r = await fetch(HUB + path, {
    method: "POST",
    headers: { authorization: `Bearer ${TOKEN}`, "content-type": "application/json" },
    body: JSON.stringify(body),
  });
  if (!r.ok) throw new Error(`hub ${path}: ${r.status} ${await r.text()}`);
}

async function read(path: string): Promise<unknown> {
  const r = await fetch(HUB + path, { headers: { authorization: `Bearer ${TOKEN}` } });
  if (!r.ok) throw new Error(`hub ${path}: ${r.status}`);
  return r.json();
}

type HealthJson = { devices?: { deviceId: string; status?: string }[] };
type StateJson = {
  capabilities?: {
    ref?: { deviceId?: string; capabilityId?: string };
    freshness?: string;
    value?: { streamStatus?: { up?: boolean } };
  }[];
  commands?: {
    command?: { target?: { deviceId?: string }; createdAtUnixMs?: string };
    outcome?: string;
  }[];
};
type PropertyJson = { devices?: { id: string; hostDeviceId?: string }[] };

const HEALTH: Record<string, string> = {
  HEALTH_STATUS_HEALTHY: "pass",
  HEALTH_STATUS_DEGRADED: "warn",
  HEALTH_STATUS_LOW_POWER: "warn",
  HEALTH_STATUS_FAULTED: "fail",
};
const OUTCOME: Record<string, string> = {
  COMMAND_OUTCOME_VERIFIED: "pass",
  COMMAND_OUTCOME_UNVERIFIED: "warn",
  COMMAND_OUTCOME_UNKNOWN: "warn",
  COMMAND_OUTCOME_FAILED: "fail",
};
const RANK: Record<string, number> = { fail: 0, unknown: 1, warn: 2, pass: 3 };

/**
 * What the hub itself says, per device (the page marks each device dot, row and camera with data-device, and
 * each mark with data-eye-check): its health ("health"), its latest command's outcome ("command"), and for a
 * camera whether its stream is up and fresh ("stream"). A recorder view drawn for its camera shows the worse of
 * the two, so its health here is the worse of the two too. When the hub cannot be reached this throws a
 * connection error, and watchingeye then treats every pass mark on screen as unbacked.
 */
export async function truthOf(): Promise<Truth> {
  const [health, state, property] = (await Promise.all([
    read("/v1/health/devices"),
    read("/v1/state"),
    read("/v1/property"),
  ])) as [HealthJson, StateJson, PropertyJson];
  const out: Truth = {};
  const healthOf = new Map(
    (health.devices ?? []).map((d) => [d.deviceId, HEALTH[d.status ?? ""] ?? "unknown"]),
  );
  const hostOf = new Map((property.devices ?? []).map((d) => [d.id, d.hostDeviceId]));
  for (const [id, own] of healthOf) {
    const host = hostOf.get(id);
    const hostV = host ? healthOf.get(host) : undefined;
    const verdict = hostV !== undefined && RANK[hostV]! < RANK[own]! ? hostV : own;
    out[id] = { health: { verdict, stale: false, title: "health" } };
  }
  const latest = new Map<string, { at: number; outcome: string }>();
  for (const c of state.commands ?? []) {
    const id = c.command?.target?.deviceId;
    const at = Number(c.command?.createdAtUnixMs ?? 0);
    if (id && (latest.get(id)?.at ?? -1) < at) latest.set(id, { at, outcome: c.outcome ?? "" });
  }
  for (const [id, c] of latest)
    (out[id] ??= {}).command = {
      verdict: OUTCOME[c.outcome] ?? "unknown",
      stale: false,
      title: "command",
    };
  for (const c of state.capabilities ?? []) {
    if (c.ref?.capabilityId !== "camera.stream" || !c.ref.deviceId) continue;
    const up = c.value?.streamStatus?.up;
    (out[c.ref.deviceId] ??= {}).stream = {
      verdict: up === true ? "pass" : up === false ? "fail" : "unknown",
      stale: c.freshness !== "FRESHNESS_FRESH",
      title: "streaming",
    };
  }
  return out;
}
