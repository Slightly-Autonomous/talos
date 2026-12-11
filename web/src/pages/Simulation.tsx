// Developer simulation panel. Talks to tools/devsim, a separate process that
// acts as real devices over the hub's device API, so everything here flows
// through the same ingress, rules and policy as physical hardware.
import { useEffect, useState } from "react";
import { HubError } from "@talos/contracts/client";
import { useHub } from "../hub/HubProvider";
import { requestLock } from "../model/commands";

// Devices whose replies can be broken on purpose, to show a command that is never verified.
const FAULTY = ["patio_speaker", "lock-3"];
const FAULTS = ["none", "silent_ack", "no_response", "jam"];

const DEVSIM_URL = import.meta.env.VITE_DEVSIM_URL ?? "http://localhost:8090";

interface SimStatus {
  devices: Record<
    string,
    { kind?: string; seq?: number; fault: string; state: Record<string, unknown> }
  >;
}

async function sim(path: string, body?: unknown): Promise<unknown> {
  const res = await fetch(`${DEVSIM_URL}${path}`, {
    method: body === undefined ? "GET" : "POST",
    headers: { "Content-Type": "application/json" },
    body: body === undefined ? undefined : JSON.stringify(body),
  });
  if (!res.ok) throw new Error(`${res.status} ${await res.text()}`);
  return res.json();
}

export function Simulation() {
  const { client } = useHub();
  const [status, setStatus] = useState<SimStatus>();
  const [message, setMessage] = useState<string>();

  const refresh = () =>
    sim("/v1/sim/status")
      .then((s) => setStatus(s as SimStatus))
      .catch(() => setStatus(undefined));
  useEffect(() => {
    void refresh();
    const t = setInterval(() => void refresh(), 2000);
    return () => clearInterval(t);
  }, []);

  const act = (label: string, fn: () => Promise<unknown>) => async () => {
    setMessage(undefined);
    try {
      await fn();
      setMessage(`${label}: sent`);
      void refresh();
    } catch (e) {
      setMessage(`${label} failed: ${e instanceof HubError ? e.message : String(e)}`);
    }
  };

  const lockDoor = (locked: boolean) => requestLock(client, "lock-3", locked);

  if (!status) {
    return (
      <section className="panel">
        <h2>Simulation</h2>
        <p className="muted">
          No device simulator at {DEVSIM_URL}. Start it with{" "}
          <code>pnpm --filter @talos/devsim start</code>.
        </p>
      </section>
    );
  }

  return (
    <section className="panel simulation">
      <h2>Simulation</h2>
      <p className="muted">
        Virtual devices from <code>tools/devsim</code> report over the hub&apos;s device API, the
        same path physical nodes use.
      </p>
      <div className="sim-actions">
        <button
          data-testid="sim-backyard-motion"
          onClick={act("Backyard motion", () => sim("/v1/sim/motion", { device_id: "node-07" }))}
        >
          Person crosses backyard
        </button>
        <button
          onClick={act("Open front door", () =>
            sim("/v1/sim/contact", { device_id: "node-12", open: true }),
          )}
        >
          Open front door
        </button>
        <button
          onClick={act("Close front door", () =>
            sim("/v1/sim/contact", { device_id: "node-12", open: false }),
          )}
        >
          Close front door
        </button>
        <button
          data-testid="sim-node-12-lid-open"
          onClick={act("Open node-12 enclosure", () =>
            sim("/v1/sim/tamper", { device_id: "node-12", open: true }),
          )}
        >
          Open node-12 enclosure
        </button>
        <button
          data-testid="sim-node-12-lid-close"
          onClick={act("Close node-12 enclosure", () =>
            sim("/v1/sim/tamper", { device_id: "node-12", open: false }),
          )}
        >
          Close node-12 enclosure
        </button>
        <button onClick={act("Lock front door", () => lockDoor(true))}>Lock front door</button>
        <button onClick={act("Unlock front door", () => lockDoor(false))}>Unlock front door</button>
      </div>
      <p className="muted small" role="status" aria-live="polite" data-testid="sim-message">
        {message}
      </p>
      <h3>Virtual devices</h3>
      <table className="sim-table">
        <thead>
          <tr>
            <th>Device</th>
            <th>Kind</th>
            <th>State</th>
            <th>Seq</th>
            <th>Fault</th>
          </tr>
        </thead>
        <tbody>
          {Object.entries(status.devices).map(([id, d]) => (
            <tr key={id} data-testid={`sim-device-${id}`}>
              <td className="mono">{id}</td>
              <td className="muted">{d.kind ?? ""}</td>
              <td className="mono muted">
                {Object.entries(d.state).length
                  ? Object.entries(d.state)
                      .map(([k, v]) => `${k} ${String(v)}`)
                      .join(" · ")
                  : "–"}
              </td>
              <td className="mono muted">{d.seq ?? ""}</td>
              <td>
                {FAULTY.includes(id) ? (
                  <div className="seg" role="group" aria-label={`${id} fault`}>
                    {FAULTS.map((f) => (
                      <button
                        key={f}
                        className={d.fault === f ? "on" : undefined}
                        aria-pressed={d.fault === f}
                        aria-label={`${id}: ${f}`}
                        onClick={act(`${id} fault ${f}`, () =>
                          sim("/v1/sim/fault", { device_id: id, fault: f }),
                        )}
                      >
                        {f.replace("_", " ")}
                      </button>
                    ))}
                  </div>
                ) : (
                  <span className="muted">{d.fault}</span>
                )}
              </td>
            </tr>
          ))}
        </tbody>
      </table>
    </section>
  );
}
