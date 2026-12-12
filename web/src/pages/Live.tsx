// The live view: the property's floor plan, centred, with everything on it. Zones shade with motion,
// device dots carry health, a ring around a dot is its latest command, and a timeline of the last ten
// minutes runs underneath. Words are in hover tips; clicking a device opens its details.
import { useEffect, useState } from "react";
import { useReturnFocus } from "../components/useReturnFocus";
import { HubError } from "@talos/contracts/client";
import { ArmMode } from "@talos/contracts/talos/v1/rule_pb";
import type { Device } from "@talos/contracts/talos/v1/property_pb";
import type { Health } from "@talos/contracts/talos/v1/health_pb";
import { HealthStatus } from "@talos/contracts/talos/v1/health_pb";
import { CommandStatus } from "@talos/contracts/talos/v1/command_pb";
import { FloorPlan } from "../components/FloorPlan";
import { CommandList } from "../components/CommandList";
import { CameraCard } from "../components/CameraCard";
import { useTip } from "../components/Tip";
import { useHub } from "../hub/HubProvider";
import {
  armLabel,
  cameraGroups,
  causeLabel,
  commandRing,
  currentHealth,
  deviceHealth,
  deviceSensors,
  deviceTone,
  formatRemaining,
  maintenanceFor,
  otherTampers,
  outcomeBadge,
  sensorsLabel,
  tamperLabel,
  tamperStatus,
  timelineMarks,
  timelineWindow,
  clusterMarks,
  worstTone,
  type HealthTone,
  type RingTone,
} from "../model/view";
import { endMaintenanceCommandRequest, maintenanceCommandRequest } from "../model/commands";

// Hub health projection (ADR 0014), refreshed periodically. A failed read forgets the last answer.
function useDeviceHealth(): Map<string, Health> {
  const { client, stateStale } = useHub();
  const [polled, setPolled] = useState<{ byDevice: Map<string, Health>; ok: boolean }>({
    byDevice: new Map(),
    ok: false,
  });
  useEffect(() => {
    let stop = false;
    const load = () =>
      client
        .deviceHealth()
        .then(
          (r) =>
            !stop &&
            setPolled({ byDevice: new Map(r.devices.map((h) => [h.deviceId, h])), ok: true }),
        )
        .catch(() => !stop && setPolled({ byDevice: new Map(), ok: false }));
    void load();
    const t = setInterval(load, 5000);
    return () => {
      stop = true;
      clearInterval(t);
    };
  }, [client]);
  return currentHealth(polled, stateStale);
}

export function useNow(intervalMs = 1000): number {
  const [now, setNow] = useState(() => Date.now());
  useEffect(() => {
    const t = setInterval(() => setNow(Date.now()), intervalMs);
    return () => clearInterval(t);
  }, [intervalMs]);
  return now;
}

const ARM: [ArmMode, string, string | undefined][] = [
  [ArmMode.DISARMED, "Disarm", "disarm"],
  [ArmMode.ARMED_HOME, "Home", undefined],
  [ArmMode.ARMED_AWAY, "Away", "arm-away"],
];

export function Live() {
  const { client, property, state, entries } = useHub();
  const now = useNow();
  const health = useDeviceHealth();
  const [picked, setPicked] = useState<string>();
  useReturnFocus(picked);
  const [error, setError] = useState<string>();

  useEffect(() => {
    const onKey = (e: KeyboardEvent) => e.key === "Escape" && setPicked(undefined);
    window.addEventListener("keydown", onKey);
    return () => window.removeEventListener("keydown", onKey);
  }, []);

  async function arm(mode: ArmMode) {
    setError(undefined);
    try {
      await client.setArmMode(mode);
    } catch (e) {
      setError(`Arming refused: ${e instanceof HubError ? e.message : String(e)}`);
    }
  }

  async function maintenance(deviceId: string, start: boolean) {
    setError(undefined);
    try {
      const r = await client.requestCommand(
        start ? maintenanceCommandRequest(deviceId) : endMaintenanceCommandRequest(deviceId),
      );
      if (r.status === CommandStatus.DENIED) setError(`Maintenance refused: ${r.reason}`);
    } catch (e) {
      setError(e instanceof HubError ? e.message : String(e));
    }
  }

  if (!property) return <p className="muted stage-loading">Loading property…</p>;

  // Everything known about one device, for its dot, its tip and its details.
  const view = (d: Device) => {
    const projected = health.get(d.id);
    const tamper = tamperStatus(property, state, d.id);
    const causes = otherTampers(property, state, d.id);
    const anyOpen = tamper?.display === "open" || causes.some((c) => c.status.display === "open");
    const maint = maintenanceFor(state, d.id, now);
    const [label, tone] = deviceTone(
      projected?.status,
      deviceHealth(state, d.id),
      anyOpen,
      maint !== undefined || projected?.status === HealthStatus.MAINTENANCE,
    );
    return {
      d,
      projected,
      tamper,
      causes,
      maint,
      label,
      tone,
      ring: commandRing(state, d.id, now),
    };
  };
  const views = new Map(property.devices.map((d) => [d.id, view(d)]));
  // A camera host whose recorder view is on the plan is drawn by that view's dot, which then shows the worse
  // of the two: an open camera lid must never hide behind a healthy recorder.
  const omit = new Set(
    property.devices
      .filter((d) => property.devices.some((v) => v.hostDeviceId === d.id && v.position))
      .map((d) => d.id),
  );
  const tones = new Map<string, HealthTone>(
    [...views].map(([id, v]) => {
      const host = v.d.hostDeviceId ? views.get(v.d.hostDeviceId) : undefined;
      return [id, host ? worstTone(v.tone, host.tone) : v.tone];
    }),
  );
  const rings = new Map<string, RingTone>();
  for (const [id, v] of views) if (v.ring) rings.set(id, v.ring.tone);
  const camera = (id: string) =>
    cameraGroups(property).find((g) => g.host.id === id || g.views.some((v) => v.id === id));
  const tipFor = (id: string) => {
    const v = views.get(id)!;
    const lines = [id, v.label];
    const host = v.d.hostDeviceId ? views.get(v.d.hostDeviceId) : undefined;
    if (host) {
      lines.push(`camera ${host.d.id} · ${host.label}`);
      if (host.tamper?.display === "open") lines.push("camera enclosure open");
    }
    if (v.tamper?.display === "open") lines.push("enclosure open");
    if (v.ring)
      lines.push(
        `${v.ring.command.command?.operation} · ${outcomeBadge(v.ring.command.outcome).label}`,
      );
    return lines;
  };
  // Devices with no place on the plan, and no camera view placed for them, sit in a dock.
  const docked = property.devices.filter(
    (d) => !d.position && !property.devices.some((v) => v.hostDeviceId === d.id && v.position),
  );
  const pickedGroup = picked ? camera(picked) : undefined;
  const windowMs = timelineWindow(entries, state, now);
  const pickedDevices = pickedGroup
    ? [pickedGroup.host, ...pickedGroup.views]
    : property.devices.filter((d) => d.id === picked);

  return (
    <div className="stage">
      <div className="stage-top">
        <span data-testid="arm-mode" className="sr-only">
          {armLabel(state?.armMode)}
        </span>
        <div className="seg" role="group" aria-label={`Arm mode: ${armLabel(state?.armMode)}`}>
          {ARM.map(([mode, text, testid]) => (
            <button
              key={mode}
              data-testid={testid}
              className={state?.armMode === mode ? "on" : undefined}
              aria-pressed={state?.armMode === mode}
              onClick={() => void arm(mode)}
            >
              {text}
            </button>
          ))}
        </div>
        {error && (
          <p role="alert" className="error toast" data-testid="maint-error">
            {error}
          </p>
        )}
      </div>

      <FloorPlan
        property={property}
        state={state}
        nowMs={now}
        tones={tones}
        rings={rings}
        deviceTip={tipFor}
        omit={omit}
        selected={picked}
        onSelect={(id) => setPicked((p) => (p === id ? undefined : id))}
      />

      {docked.length > 0 && (
        <Dock
          devices={docked}
          tones={tones}
          tipFor={tipFor}
          picked={picked}
          onPick={(id) => setPicked((p) => (p === id ? undefined : id))}
        />
      )}

      <Timeline
        windowMs={windowMs}
        marks={timelineMarks(entries, state, now, windowMs)}
        onPick={(id) => setPicked(id)}
      />
      <Legend />

      {picked && pickedDevices.length > 0 && (
        <aside className="inspector" aria-label={`Details of ${picked}`} data-testid="inspector">
          <button className="close" aria-label="Close details" onClick={() => setPicked(undefined)}>
            ×
          </button>
          {pickedGroup && <CameraCard group={pickedGroup} />}
          {pickedDevices.map((d) => {
            const v = views.get(d.id)!;
            return (
              <DeviceDetail
                key={d.id}
                v={v}
                onMaintenance={(start) => void maintenance(d.id, start)}
              />
            );
          })}
          <h3>Commands</h3>
          <CommandList state={state} deviceIds={pickedDevices.map((d) => d.id)} />
        </aside>
      )}
    </div>
  );
}

type View = {
  d: Device;
  projected: Health | undefined;
  tamper: ReturnType<typeof tamperStatus>;
  causes: ReturnType<typeof otherTampers>;
  maint: ReturnType<typeof maintenanceFor>;
  label: string;
  tone: HealthTone;
};

function DeviceDetail({ v, onMaintenance }: { v: View; onMaintenance: (start: boolean) => void }) {
  const { d, projected, tamper, causes, maint, label, tone } = v;
  const sensors = deviceSensors(d);
  return (
    <section className="detail" data-testid={`health-${d.id}`} data-device={d.id}>
      <div className="detail-head">
        <span className={`dot dot-${tone}`} role="img" aria-label={label} data-eye-check="health" />
        <span className="dev-id">{d.id}</span>
        <span className="muted">{label}</span>
      </div>
      {sensors && (
        <div className="muted small" data-testid={`sensors-${d.id}`} data-sensors={sensors.kind}>
          {sensorsLabel(sensors)}
        </div>
      )}
      {tamper && (
        <div
          className={tamper.display === "open" ? "error small" : "muted small"}
          data-testid={`tamper-${d.id}`}
          data-tamper={tamper.display}
          role={tamper.display === "open" ? "alert" : undefined}
        >
          {tamperLabel(tamper)}
        </div>
      )}
      {causes.map((c) => (
        <div
          key={c.capability}
          className={c.status.display === "open" ? "error small" : "muted small"}
          data-testid={`${c.capability}-${d.id}`}
          data-tamper={c.status.display}
          role={c.status.display === "open" ? "alert" : undefined}
        >
          {causeLabel(c)}
        </div>
      ))}
      {projected?.recommendedAction && (
        <div className="muted small">
          {projected.evidence.join("; ")} · {projected.recommendedAction}
        </div>
      )}
      {tamper &&
        (maint ? (
          <div className="small">
            <span data-testid={`maint-${d.id}`} data-maintenance="on">
              tamper alarm off for {formatRemaining(maint.remainingMs)}
            </span>{" "}
            <button data-testid={`maint-end-${d.id}`} onClick={() => onMaintenance(false)}>
              End maintenance
            </button>
          </div>
        ) : (
          <button
            className="small-button"
            data-testid={`maint-start-${d.id}`}
            title="Turns this device's tamper alarm off for 30 minutes, to open it"
            onClick={() => onMaintenance(true)}
          >
            Maintenance (30 min)
          </button>
        ))}
    </section>
  );
}

function Dock({
  devices,
  tones,
  tipFor,
  picked,
  onPick,
}: {
  devices: Device[];
  tones: Map<string, HealthTone>;
  tipFor: (id: string) => string[];
  picked: string | undefined;
  onPick: (id: string) => void;
}) {
  const { ref, tipOn, tip } = useTip<HTMLDivElement>();
  return (
    <div className="dock" ref={ref} aria-label="Devices not on the plan" role="group">
      {devices.map((d) => (
        <button
          key={d.id}
          className={`dock-dot dot dot-${tones.get(d.id)}${picked === d.id ? " picked" : ""}`}
          data-eye-check="health"
          data-device={d.id}
          aria-label={tipFor(d.id).join(" · ")}
          aria-pressed={picked === d.id}
          onClick={() => onPick(d.id)}
          {...tipOn(tipFor(d.id))}
        />
      ))}
      {tip}
    </div>
  );
}

function Timeline({
  windowMs,
  marks,
  onPick,
}: {
  windowMs: number;
  marks: ReturnType<typeof timelineMarks>;
  onPick: (id: string) => void;
}) {
  const { ref, tipOn, tip } = useTip<HTMLDivElement>("above");
  // One bucket per 28 px of line, so every mark is a full 24 px target with room around it.
  const [buckets, setBuckets] = useState(48);
  useEffect(() => {
    const el = ref.current;
    if (!el || typeof ResizeObserver === "undefined") return;
    const ro = new ResizeObserver(() => setBuckets(Math.max(8, Math.floor(el.clientWidth / 28))));
    ro.observe(el);
    return () => ro.disconnect();
  }, [ref]);
  return (
    <div className="timeline" ref={ref} data-eye-volatile>
      <ol
        data-testid="recent-events"
        aria-label={`Events in the last ${windowMs / 60_000} minutes`}
      >
        {clusterMarks(marks, buckets).map((g) => (
          <li key={g.key} style={{ left: `${g.x * 100}%` }}>
            <button
              className={`mark mark-${g.tone}${g.texts.length > 1 ? " mark-many" : ""}`}
              onClick={() => g.deviceId && onPick(g.deviceId)}
              {...tipOn(
                g.texts.length > 8
                  ? [...g.texts.slice(-8), `and ${g.texts.length - 8} earlier`]
                  : g.texts,
              )}
            >
              <span className="sr-only">{g.texts.join("; ")}</span>
            </button>
          </li>
        ))}
      </ol>
      <span className="tl-label tl-start" aria-hidden>
        {windowMs >= 3600_000 ? "1 h" : `${windowMs / 60_000} min`}
      </span>
      <span className="tl-label tl-now" aria-hidden>
        now
      </span>
      {tip}
    </div>
  );
}

function Legend() {
  return (
    <div className="legend-wrap">
      <button className="legend-key" aria-label="Legend" aria-describedby="legend-card">
        ?
      </button>
      <div className="legend-card" id="legend-card" role="tooltip">
        <div className="legend-row">
          <span className="swatch zone-active" /> motion now
        </div>
        <div className="legend-row">
          <span className="swatch zone-recent" /> motion in the last 30 s
        </div>
        <div className="legend-row">
          <span className="swatch zone-quiet" /> no recent motion
        </div>
        <div className="legend-row">
          <span className="swatch zone-unknown" /> unknown: no fresh sensor
        </div>
        <div className="legend-row">
          <span className="dot dot-fresh" /> healthy <span className="dot dot-stale" /> degraded{" "}
          <span className="dot dot-fault" /> fault <span className="dot dot-unknown" /> unknown
        </div>
        <div className="legend-row">
          <span className="ring-key ring-key-good" /> verified{" "}
          <span className="ring-key ring-key-warn" /> unverified{" "}
          <span className="ring-key ring-key-pending" /> pending
        </div>
        <p className="legend-note">
          Zones are regions: a motion sensor cannot say where in the zone someone is. Click a device
          for its details.
        </p>
      </div>
    </div>
  );
}
