// Hover tips: the words behind a mark on the plan or the timeline. One card, placed at the pointer inside
// the element `useTip` is given, with a first line that names the thing and quieter lines after it.
import { useRef, useState, type PointerEvent, type ReactElement, type RefObject } from "react";

interface TipState {
  x: number;
  y: number;
  lines: string[];
}

// Tips wrap at TIP_MAX_PX and flip to the pointer's left near the right edge, so they never widen the page.
// Under a strip at the bottom of the page (the timeline) they open above the pointer.
const TIP_MAX_PX = 360;

export function useTip<E extends HTMLElement>(
  place: "below" | "above" = "below",
): {
  ref: RefObject<E | null>;
  tipOn: (lines: string[]) => {
    onPointerMove: (e: PointerEvent) => void;
    onPointerLeave: () => void;
  };
  tip: ReactElement | null;
} {
  const ref = useRef<E>(null);
  const [tip, setTip] = useState<TipState>();
  const tipOn = (lines: string[]) => ({
    onPointerMove: (e: PointerEvent) => {
      const r = ref.current?.getBoundingClientRect();
      if (r) setTip({ x: e.clientX - r.left, y: e.clientY - r.top, lines });
    },
    onPointerLeave: () => setTip(undefined),
  });
  const card = tip ? (
    <div
      className={`tip tip-${place}${tip.x > (ref.current?.clientWidth ?? 0) - TIP_MAX_PX - 24 ? " tip-left" : ""}`}
      role="tooltip"
      style={{ left: tip.x, top: tip.y }}
    >
      {tip.lines.map((l, i) => (
        <div key={i} className={i ? "tip-sub" : "tip-head"}>
          {l}
        </div>
      ))}
    </div>
  ) : null;
  return { ref, tipOn, tip: card };
}
