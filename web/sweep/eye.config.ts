// Talos web for watchingeye: how to start a real hub, devsim and site for a scenario, the states worth looking
// at, and the style (web/style.yaml). Every screen is checked for overlap, clipping, WCAG 2.2, keyboard focus,
// colours and scales outside the style, and any success on screen the hub's own data does not back.
import { defineEye, type Scenario } from "watchingeye";
import { hub, sim, startTalos, TOKEN, truthOf, type Talos } from "./talos";

const wait = (ms: number) => new Promise((r) => setTimeout(r, ms));

export default defineEye<Talos, Scenario<Talos>>({
  name: "Talos web",
  start: () => startTalos(),
  style: "../style.yaml",
  // Every verdict colour (web/style.yaml): a dot, ring, row or camera card (data-device) is checked against
  // the hub's own health, latest command and stream status for that device, by the check it names
  // (data-eye-check). Only VERIFIED may draw green; amber must be the hub's unverified or degraded.
  evidence: {
    verdicts: { pass: "#7ACB98", warn: "#D9B76E", fail: "#E5675F" },
    truth: () => truthOf(),
    scopeAttr: "data-device",
  },
  // Replays reuse one Talos: a fresh hub journal and the devices as they booted between replays.
  reset: (app) => app.reset(),
  reuse: true,
  tipAttrs: ["title", "aria-label"],
  // The site keeps its hub connection in memory: a fresh page (or a reload) shows the connect form first.
  ready: async (page) => {
    const token = page.getByTestId("hub-token");
    if (await token.isVisible().catch(() => false)) {
      await token.fill(TOKEN);
      await page.getByTestId("connect").click();
    }
    await page.getByTestId("connection").waitFor({ timeout: 15_000 });
  },
  secrets: ["token"],
  scenarios: [
    {
      name: "quiet",
      about: "Disarmed, every device healthy, nothing happening",
      monkey: true,
      setup: async () => ["/"],
    },
    {
      name: "intrusion",
      about:
        "Armed away, a person crosses the backyard: the speaker warns and the camera bookmarks",
      setup: async () => {
        await hub("/v1/arm", { mode: "ARM_MODE_ARMED_AWAY" });
        await sim("/v1/sim/motion", { device_id: "node-07" });
        await wait(4000);
        return ["/"];
      },
    },
    {
      name: "silent-speaker",
      about: "The speaker acknowledges but never plays: its command must never show as verified",
      monkey: true,
      setup: async () => {
        await sim("/v1/sim/fault", { device_id: "patio_speaker", fault: "silent_ack" });
        await hub("/v1/arm", { mode: "ARM_MODE_ARMED_AWAY" });
        await sim("/v1/sim/motion", { device_id: "node-07" });
        await wait(4500);
        return ["/"];
      },
    },
    {
      name: "door-open",
      about: "The front door and node-12's enclosure are open",
      setup: async () => {
        await sim("/v1/sim/contact", { device_id: "node-12", open: true });
        await sim("/v1/sim/tamper", { device_id: "node-12", open: true });
        await wait(1500);
        return ["/"];
      },
    },
    {
      name: "hub-gone",
      about: "The hub stops: everything it reported goes stale and must show as unknown",
      setup: async () => ["/"],
      after: async (app) => {
        await app.stopHub();
        await wait(3000);
      },
      expected: [/ERR_CONNECTION_REFUSED/, /Failed to fetch/, /net::ERR/],
    },
  ],
  monkey: {
    // Never disconnect (it only drops to the token form) and never start maintenance windows on repeat.
    avoid: /disconnect|maintenance|revoke/i,
    steps: 60,
  },
});
