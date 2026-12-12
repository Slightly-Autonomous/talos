// How big one screen pixel is in a drawing's own units, as the CSS variable --u on the drawing. Labels sized in
// plan units use it to stay readable however small the plan is drawn (index.css: max(…, calc(10 * var(--u)))).
import { useLayoutEffect, useRef, useState, type CSSProperties, type RefObject } from "react";

export function useScreenUnit<E extends Element>(
  unitsWide: number,
  unitsTall: number,
): { ref: RefObject<E | null>; style: CSSProperties } {
  const ref = useRef<E>(null);
  const [u, setU] = useState<number>();
  useLayoutEffect(() => {
    const el = ref.current;
    if (!el) return;
    const measure = () => {
      // The drawing fits its box ("meet"): the tighter of the two directions sets its scale.
      const r = el.getBoundingClientRect();
      const pxPerUnit = Math.min(r.width / unitsWide, r.height / unitsTall);
      setU(pxPerUnit > 0 && Number.isFinite(pxPerUnit) ? 1 / pxPerUnit : undefined);
    };
    measure();
    if (typeof ResizeObserver === "undefined") return;
    const ro = new ResizeObserver(measure);
    ro.observe(el);
    return () => ro.disconnect();
  }, [unitsWide, unitsTall]);
  return {
    ref,
    style: (u === undefined ? {} : { "--u": `${+u.toPrecision(4)}px` }) as CSSProperties,
  };
}
