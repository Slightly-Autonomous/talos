import { expect, test, type Page } from "@playwright/test";
import { mkdirSync } from "node:fs";
import { fileURLToPath } from "node:url";

const out = fileURLToPath(new URL("../../docs/walkthrough/", import.meta.url));
mkdirSync(out, { recursive: true });
let n = 0;
const shot = async (page: Page, name: string) => {
  n += 1;
  await page.waitForTimeout(400);
  await page.screenshot({
    path: `${out}${String(n).padStart(2, "0")}-${name}.png`,
    fullPage: true,
  });
};

test("website walkthrough", async ({ page }) => {
  await page.goto("/");
  await page.getByTestId("hub-token").fill("dev-owner-token");
  await shot(page, "connect");
  await page.getByTestId("connect").click();
  await expect(page.getByTestId("connection")).toContainText("Live");
  await shot(page, "live-disarmed");

  await page.getByTestId("arm-away").click();
  await expect(page.getByTestId("arm-mode")).toHaveText("Armed away");

  await page.getByRole("tab", { name: "Simulation" }).click();
  await expect(page.getByTestId("sim-backyard-motion")).toBeVisible();
  await shot(page, "simulation-panel");
  await page.getByTestId("sim-backyard-motion").click();

  await page.getByRole("tab", { name: "Live" }).click();
  await expect(page.getByTestId("zone-backyard")).toHaveAttribute("data-activity", "active");
  // The speaker's warning verified: a green ring on its dot. Pointing at it says what it is.
  const speaker = page.getByTestId("device-patio_speaker");
  await expect(speaker).toHaveAttribute("data-ring", "good");
  await shot(page, "live-intrusion-verified-warning");
  await speaker.hover();
  await expect(page.getByRole("tooltip")).toContainText("Verified");
  await shot(page, "live-hover-speaker");
  await page.mouse.move(0, 0);

  // Door open (shows an open portal), then close it again.
  await page.getByRole("tab", { name: "Simulation" }).click();
  await page.getByRole("button", { name: "Open front door" }).click();
  await page.getByRole("tab", { name: "Live" }).click();
  await expect(page.getByTestId("portal-front_door")).toHaveAttribute("data-open", "true");
  await shot(page, "live-front-door-open");
  await page.getByRole("tab", { name: "Simulation" }).click();
  await page.getByRole("button", { name: "Close front door" }).click();

  // A speaker that only ACKs: never shown as verified.
  await page.getByRole("tab", { name: "Live" }).click();
  await expect(page.getByTestId("zone-backyard")).not.toHaveAttribute("data-activity", "active", {
    timeout: 20_000,
  });
  await page.getByRole("tab", { name: "Simulation" }).click();
  await page.getByRole("button", { name: "patio_speaker: silent_ack" }).click();
  await page.getByTestId("sim-backyard-motion").click();
  await page.getByRole("tab", { name: "Live" }).click();
  await expect(page.getByTestId("device-patio_speaker")).toHaveAttribute("data-ring", "warn", {
    timeout: 20_000,
  });
  // Clicking the speaker opens its details: the command acknowledged but never seen to play.
  await page.getByTestId("device-patio_speaker").click();
  await expect(page.getByTestId("command-audio.speak").first().getByTestId("outcome")).toHaveText(
    "Unverified",
  );
  await shot(page, "live-unverified-speaker");
  await page.keyboard.press("Escape");
  await page.getByRole("tab", { name: "Simulation" }).click();
  await page.getByRole("button", { name: "patio_speaker: none" }).click();

  // Replay: start of history vs end, with heatmap.
  await page.getByRole("tab", { name: "Replay" }).click();
  const slider = page.getByTestId("replay-slider");
  await expect(slider).toBeVisible();
  await slider.fill((await slider.getAttribute("min"))!);
  await expect(page.getByTestId("replay-arm")).toHaveText("Disarmed");
  await shot(page, "replay-start-of-history");
  await slider.fill((await slider.getAttribute("max"))!);
  await expect(page.getByTestId("replay-arm")).toHaveText("Armed away");
  await shot(page, "replay-end-with-heatmap");

  // Configure: layout editor and rule editor with preview.
  await page.getByRole("tab", { name: "Configure" }).click();
  await page.getByTestId("layout-zone").selectOption("patio");
  await page.getByTestId("layout-zone-name").fill("Back patio");
  await expect(page.getByTestId("layout-diff")).toBeVisible();
  await shot(page, "configure-layout-editor");
  await page.getByTestId("save-layout").click();
  await expect(page.getByTestId("save-status")).toContainText("Saved as revision");

  await page.getByRole("button", { name: "Rules" }).click();
  await page.getByTestId("rule-select").selectOption("__new");
  await page.getByTestId("rule-id").fill("front_door_chime");
  await page.getByTestId("rule-trigger").selectOption("contact.opened");
  await page.getByTestId("rule-zone").selectOption("hallway");
  await page.getByTestId("rule-target").selectOption("patio_speaker");
  await page.getByTestId("rule-text").fill("Front door opened");
  await page.getByTestId("rule-preview").click();
  await expect(page.getByTestId("preview-summary")).toBeVisible();
  await shot(page, "configure-rule-editor-preview");

  // Engineering view.
  await page.getByRole("tab", { name: "Engineering" }).click();
  await page.getByRole("combobox", { name: "Device" }).selectOption("node-07");
  await expect(page.getByTestId("journal-table")).toBeVisible();
  await shot(page, "engineering");
});
