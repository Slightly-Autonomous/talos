import { render } from "@testing-library/react";
import { afterEach, expect, test, vi } from "vitest";
import { useScreenUnit } from "./useScreenUnit";

function Plan({ width, height = 10 }: { width: number; height?: number }) {
  const { ref, style } = useScreenUnit<SVGSVGElement>(width, height);
  return <svg ref={ref} style={style} viewBox={`0 0 ${width} ${height}`} data-testid="plan" />;
}

afterEach(() => vi.restoreAllMocks());

// Found by watchingeye: zone and device labels are sized in plan units, so a plan drawn small (1024 px wide,
// or the editor) drew them under 9 px. The plan says how big one screen pixel is in its units (--u), and the
// labels' CSS keeps them at 10 px or more.
test("a plan says how big one screen pixel is in its own units", () => {
  vi.spyOn(SVGElement.prototype, "getBoundingClientRect").mockReturnValue({
    width: 400,
    height: 1000,
  } as DOMRect);
  const { getByTestId } = render(<Plan width={20} />);
  // 20 units over 400 px: one pixel is 0.05 units.
  expect(getByTestId("plan").style.getPropertyValue("--u")).toBe("0.05px");
});

test("until it is laid out it says nothing, and labels keep their own size", () => {
  vi.spyOn(SVGElement.prototype, "getBoundingClientRect").mockReturnValue({
    width: 0,
    height: 0,
  } as DOMRect);
  const { getByTestId } = render(<Plan width={20} />);
  expect(getByTestId("plan").style.getPropertyValue("--u")).toBe("");
});

// The live plan is tall (15 × 34 m) in a wide box: its height sets the scale, as SVG's own "meet" does.
test("a plan limited by its height takes its scale from the height", () => {
  vi.spyOn(SVGElement.prototype, "getBoundingClientRect").mockReturnValue({
    width: 984,
    height: 340,
  } as DOMRect);
  const { getByTestId } = render(<Plan width={15} height={34} />);
  expect(getByTestId("plan").style.getPropertyValue("--u")).toBe("0.1px");
});
