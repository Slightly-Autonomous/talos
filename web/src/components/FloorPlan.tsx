// SVG floor plan. Zones are shaded by region-level evidence (never fake XY
// tracks), portals show open/closed/locked, devices show health, and nominal
// sensor coverage is drawn faintly. Words live in hover tips; a device can be
// picked (clicked, or Enter on it) to open its details.
import { useTip } from "./Tip";
import { useScreenUnit } from "./useScreenUnit";
import type { StateResponse } from "@talos/contracts/talos/api/v1/api_pb";
import type { Point, Property } from "@talos/contracts/talos/v1/property_pb";
import {
  bounds,
  deviceHealth,
  portalDisplay,
  portalLabel,
  portalShowsLocked,
  portalStatus,
  wedgePath,
  zoneActivity,
  type HealthTone,
  type RingTone,
  type ZoneActivity,
} from "../model/view";

const ACTIVITY_LABEL: Record<ZoneActivity, string> = {
  active: "motion now",
  recent: "motion in the last 30 s",
  quiet: "no recent motion",
  unknown: "unknown: no fresh motion sensor",
};

interface Props {
  property: Property;
  state: StateResponse | undefined;
  nowMs: number;
  heat?: Map<string, number>;
  /** Dot tone per device; defaults to what the state alone says. */
  tones?: Map<string, HealthTone>;
  /** A ring per device: its latest command's outcome. */
  rings?: Map<string, RingTone>;
  /** What a device's hover tip says, line by line. */
  deviceTip?: (id: string) => string[];
  selected?: string;
  onSelect?: (id: string) => void;
  /** Devices not drawn (a camera host whose recorder view stands for it). */
  omit?: Set<string>;
}

const PAD = 1.5;

export function FloorPlan({
  property,
  state,
  nowMs,
  heat,
  tones,
  rings,
  deviceTip,
  selected,
  onSelect,
  omit,
}: Props) {
  const { ref: wrap, tipOn, tip } = useTip<HTMLDivElement>();
  const b = bounds(property);
  const w = b.maxX - b.minX + 2 * PAD;
  const h = b.maxY - b.minY + 2 * PAD;
  // Property y points "up/away"; SVG y points down.
  const X = (x: number) => x - b.minX + PAD;
  const Y = (y: number) => b.maxY - y + PAD;
  const pts = (ps: Point[]) => ps.map((p) => `${X(p.x)},${Y(p.y)}`).join(" ");
  const activity = zoneActivity(property, state, nowMs);
  const portals = portalStatus(property, state);
  const maxHeat = heat ? Math.max(1, ...heat.values()) : 1;
  const unit = useScreenUnit<SVGSVGElement>(w, h);

  return (
    <div className="plan-wrap" ref={wrap}>
      <svg
        ref={unit.ref}
        style={unit.style}
        className="floorplan"
        viewBox={`0 0 ${w} ${h}`}
        // With devices to pick it is a group of controls, not a picture.
        role={onSelect ? "group" : "img"}
        aria-label={`Floor plan of ${property.id}`}
      >
        <defs>
          {/* Unknown is hatched: never a flat colour that could read as clear. */}
          <pattern
            id="unknown-hatch"
            width="0.35"
            height="0.35"
            patternUnits="userSpaceOnUse"
            patternTransform="rotate(45)"
          >
            <rect width="0.35" height="0.35" fill="var(--raised)" />
            <line x1="0" y1="0" x2="0" y2="0.35" className="hatch-line" />
          </pattern>
        </defs>
        {property.zones.map((z) => {
          const a: ZoneActivity = activity.get(z.id) ?? "unknown";
          const c = z.polygon.reduce((acc, p) => ({ x: acc.x + p.x, y: acc.y + p.y }), {
            x: 0,
            y: 0,
          });
          const n = Math.max(1, z.polygon.length);
          const heatLevel = heat ? (heat.get(z.id) ?? 0) / maxHeat : undefined;
          return (
            <g
              key={z.id}
              className="zone-g"
              data-testid={`zone-${z.id}`}
              data-activity={a}
              role="img"
              tabIndex={0}
              aria-label={`${z.name || z.id}: ${heat ? `${heat.get(z.id) ?? 0} motion reports` : ACTIVITY_LABEL[a]}`}
              {...tipOn([
                z.name || z.id,
                heat ? `${heat.get(z.id) ?? 0} motion reports` : ACTIVITY_LABEL[a],
              ])}
            >
              <polygon
                points={pts(z.polygon)}
                className={`zone zone-${a}`}
                style={
                  heatLevel !== undefined
                    ? { fill: "var(--text)", fillOpacity: 0.04 + 0.32 * heatLevel }
                    : undefined
                }
              />
              <text x={X(c.x / n)} y={Y(c.y / n)} className="zone-label">
                {z.name || z.id}
                {heat ? ` · ${heat.get(z.id) ?? 0}` : ""}
              </text>
            </g>
          );
        })}
        {property.devices.flatMap((d) =>
          d.position
            ? d.coverage.map((cov, i) => (
                <path
                  key={`${d.id}-cov-${i}`}
                  className="coverage"
                  d={wedgePath(
                    X(d.position!.x),
                    Y(d.position!.y),
                    -cov.headingDeg,
                    cov.halfAngleDeg,
                    cov.rangeM,
                  )}
                />
              ))
            : [],
        )}
        {property.walls.map((wall, i) =>
          wall.a && wall.b ? (
            <line
              key={`wall-${i}`}
              className="wall"
              x1={X(wall.a.x)}
              y1={Y(wall.a.y)}
              x2={X(wall.b.x)}
              y2={Y(wall.b.y)}
            />
          ) : null,
        )}
        {property.assets.map((asset) => {
          const s = asset.segment;
          if (!s?.a || !s.b) return null;
          const st = portals.get(asset.id);
          const shown = portalDisplay(st);
          const locked = portalShowsLocked(st);
          // data-open/data-locked carry what is shown: a stale report is
          // "unknown", never its last value. data-last-* keep that for debugging.
          return (
            <g
              key={asset.id}
              data-testid={`portal-${asset.id}`}
              data-open={shown === "unknown" ? "unknown" : String(shown === "open")}
              data-locked={st?.locked === undefined || st.lockedStale ? "unknown" : String(locked)}
              data-stale={String(!!st?.stale)}
              data-last-open={String(st?.open)}
              data-last-locked={String(st?.locked)}
              className="portal-g"
              role="img"
              tabIndex={0}
              aria-label={`${asset.id}: ${portalLabel(st)}`}
              {...tipOn([asset.id.replace(/_/g, " "), portalLabel(st)])}
            >
              <line
                className={`portal portal-${shown} ${locked ? "portal-locked" : ""}`}
                x1={X(s.a.x)}
                y1={Y(s.a.y)}
                x2={X(s.b.x)}
                y2={Y(s.b.y)}
              ></line>
              {/* A wider invisible line, so a thin door is easy to hover. */}
              <line className="hit" x1={X(s.a.x)} y1={Y(s.a.y)} x2={X(s.b.x)} y2={Y(s.b.y)} />
            </g>
          );
        })}
        {property.devices.map((d) => {
          if (!d.position || omit?.has(d.id)) return null;
          const tone = tones?.get(d.id) ?? deviceHealth(state, d.id);
          const ring = rings?.get(d.id);
          const lines = deviceTip?.(d.id) ?? [d.id, tone];
          const cx = X(d.position.x);
          const cy = Y(d.position.y);
          return (
            <g
              key={d.id}
              data-testid={`device-${d.id}`}
              data-device={d.id}
              data-ring={ring}
              className={`device-g${selected === d.id ? " picked" : ""}`}
              role={onSelect ? "button" : undefined}
              tabIndex={onSelect ? 0 : undefined}
              aria-label={lines.join(" · ")}
              aria-pressed={onSelect ? selected === d.id : undefined}
              onClick={onSelect ? () => onSelect(d.id) : undefined}
              onKeyDown={
                onSelect
                  ? (e) => {
                      if (e.key === "Enter" || e.key === " ") {
                        e.preventDefault();
                        onSelect(d.id);
                      }
                    }
                  : undefined
              }
              {...tipOn(lines)}
            >
              {/* Larger than the dot, smaller than the gap to a close neighbour. */}
              <circle cx={cx} cy={cy} r={0.36} className="hit" />
              {ring && (
                <circle
                  cx={cx}
                  cy={cy}
                  r={0.46}
                  className={`ring ring-${ring}`}
                  data-eye-check="command"
                />
              )}
              <circle
                cx={cx}
                cy={cy}
                r={0.26}
                className={`device device-${tone}`}
                data-eye-check="health"
              />
            </g>
          );
        })}
      </svg>
      {tip}
    </div>
  );
}
