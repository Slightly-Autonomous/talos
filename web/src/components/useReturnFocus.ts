// When a device's details close, focus goes back to what opened them, or, if that is gone (a timeline mark the
// timeline has since redrawn), to the device itself on the plan (anything focusable marked data-device). Only
// when focus would otherwise fall to the page: a click elsewhere keeps its own focus.
import { useLayoutEffect, useRef } from "react";

const focusable = (e: Element): e is HTMLElement | SVGElement =>
  (e as HTMLElement).tabIndex >= 0 && typeof (e as HTMLElement).focus === "function";

export function useReturnFocus(picked: string | undefined): void {
  const opener = useRef<Element | null>(null);
  const was = useRef<string | undefined>(undefined);
  useLayoutEffect(() => {
    const before = was.current;
    was.current = picked;
    if (picked && !before) opener.current = document.activeElement;
    if (picked || !before) return;
    const lost = !document.activeElement || document.activeElement === document.body;
    if (!lost) return;
    const back = opener.current;
    if (back && back.isConnected && back !== document.body && focusable(back)) return back.focus();
    const dot = [
      ...document.querySelectorAll(`[data-device="${before.replace(/["\\]/g, "\\$&")}"]`),
    ].find(focusable);
    dot?.focus();
  }, [picked]);
}
