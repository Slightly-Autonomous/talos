// A real Talos for one UI-sweep scenario: the hub binary on a fresh journal, the devsim virtual devices, and the
// built website. Ports are the dev ones (8080 hub, 8090 devsim, 4173 site): the built site points at the hub
// and devsim, and the dev hub only answers pages from localhost:5173 or :4173 (CORS). So scenarios run one at a time.
import { mkdtempSync } from "node:fs";
import { tmpdir } from "node:os";
import { join, resolve } from "node:path";
import { startProcess, type App, type Truth } from "watchingeye";

export const ROOT = resolve(import.meta.dirname, "../..");
export const HUB = "http://127.0.0.1:8080";
export const DEVSIM = "http://127.0.0.1:8090";
/** The development owner token (deploy/README.md). The dev config holds only its hash. */
export const TOKEN = "dev-owner-token";

export type Talos = App & {
  /** Stop the hub, so the page loses its source of truth. */
  stopHub(): Promise<void>;
};

/** Until nothing answers on these ports: the last scenario's servers may still be letting go of them. */
async function portsFree(urls: string[], limitMs = 15_000): Promise<void> {
  const t0 = Date.now();
  for (;;) {
    const busy = await Promise.all(
      urls.map((u) =>
        fetch(u, { signal: AbortSignal.timeout(1000) }).then(
          () => true,
          () => false,
        ),
      ),
    );
    if (!busy.some(Boolean)) return;
    if (Date.now() - t0 > limitMs)
      throw new Error(`still in use: ${urls.filter((_, i) => busy[i]).join(", ")}`);
    await new Promise((r) => setTimeout(r, 200));
  }
}

export async function startTalos(): Promise<Talos> {
  const port = 4173;
  await portsFree([HUB, DEVSIM, `http://127.0.0.1:${port}`]);
  const journal = join(mkdtempSync(join(tmpdir(), "talos-sweep-")), "journal.db");
  const hubBin = process.env.TALOS_HUB_BIN ?? join(ROOT, "bazel-bin/server/talos_hub");
  // The last scenario's hub may still hold its CoAP UDP port (which portsFree cannot see) for a moment
  // after its HTTP port is gone: a hub that exits at once is tried again.
  const startHub = () =>
    startProcess({
      command: hubBin,
      args: ["--config", join(ROOT, "deploy/config/hub.dev.yaml")],
      port: 8080,
      ready: "/v1/health",
      env: { TALOS_SQLITE_PATH: journal, TALOS_FRIGATE_URL: DEVSIM },
    });
  let hub: App | undefined;
  for (let i = 0; !hub; i++) {
    hub = await startHub().catch(async (e: unknown) => {
      if (i >= 4 || !/exited with code/.test(String(e))) throw e;
      await new Promise((r) => setTimeout(r, 1000));
      return undefined;
    });
  }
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
};

/**
 * What the hub itself says, per device (the page marks each device row and camera with data-device): its health
 * projection ("healthy") and, for a camera, whether its stream is up and fresh ("streaming"). When the hub cannot
 * be reached this throws a connection error, and watchingeye then treats every pass mark on screen as unbacked.
 */
export async function truthOf(): Promise<Truth> {
  const [health, state] = (await Promise.all([read("/v1/health/devices"), read("/v1/state")])) as [
    HealthJson,
    StateJson,
  ];
  const out: Truth = {};
  for (const d of health.devices ?? []) {
    const verdict =
      d.status === "HEALTH_STATUS_HEALTHY"
        ? "pass"
        : d.status === "HEALTH_STATUS_FAULTED" || d.status === "HEALTH_STATUS_OFFLINE"
          ? "fail"
          : "unknown";
    out[d.deviceId] = { health: { verdict, stale: false, title: "healthy" } };
  }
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
