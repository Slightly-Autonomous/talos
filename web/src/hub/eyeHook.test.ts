import { describe, expect, test, vi } from "vitest";

describe("the watchingeye hook", () => {
  test("registers with watchingeye when it opened the page, giving a reset and what the app holds", async () => {
    const register = vi.fn();
    (globalThis as { __watchingeye?: unknown }).__watchingeye = { register };
    const { holdForEye } = await import("./eyeHook");
    holdForEye(() => ({ status: "live", throughSeq: 12 }));
    expect(register).toHaveBeenCalledTimes(1);
    const app = register.mock.calls[0]![0] as { reset: () => void; state: () => unknown };
    expect(app.state()).toEqual({ status: "live", throughSeq: 12 });
    expect(typeof app.reset).toBe("function");
  });
});
