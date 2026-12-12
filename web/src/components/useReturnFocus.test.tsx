import { fireEvent, render, screen } from "@testing-library/react";
import { useState } from "react";
import { expect, test } from "vitest";
import { useReturnFocus } from "./useReturnFocus";

function Page({ redraw }: { redraw: boolean }) {
  const [picked, setPicked] = useState<string>();
  const [gen, setGen] = useState(0);
  useReturnFocus(picked);
  return (
    <div>
      <button data-device="node-07" aria-label="node-07 dot" />
      {/* A timeline mark, redrawn (a new element) while the details are open when `redraw` is set. */}
      <button
        key={gen}
        aria-label="mark"
        onClick={() => {
          setPicked("node-07");
          if (redraw) setGen((g) => g + 1);
        }}
      />
      {picked && <button aria-label="Close details" onClick={() => setPicked(undefined)} />}
    </div>
  );
}

// Found by watchingeye: closing a device's details from a timeline mark left focus on the page.
test("closing the details puts focus back on what opened them", () => {
  render(<Page redraw={false} />);
  const mark = screen.getByRole("button", { name: "mark" });
  mark.focus();
  fireEvent.click(mark);
  screen.getByRole("button", { name: "Close details" }).focus();
  fireEvent.click(screen.getByRole("button", { name: "Close details" }));
  expect(document.activeElement).toBe(screen.getByRole("button", { name: "mark" }));
});

test("if that is gone (the timeline redrew), focus goes to the device on the plan", () => {
  render(<Page redraw />);
  const mark = screen.getByRole("button", { name: "mark" });
  mark.focus();
  fireEvent.click(mark);
  fireEvent.click(screen.getByRole("button", { name: "Close details" }));
  expect(document.activeElement).toBe(screen.getByRole("button", { name: "node-07 dot" }));
});
