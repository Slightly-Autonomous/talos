import { expect, test } from "@playwright/test";
// Found by the UI sweep: a hover tip with long event lines ran off the page and made it scroll.
test("hover tips on the plan's timeline stay inside the window", async ({ page }) => {
  await page.setViewportSize({ width: 1440, height: 900 });
  await page.goto("/");
  await page.getByTestId("hub-token").fill("dev-owner-token");
  await page.getByTestId("connect").click();
  await page.getByTestId("connection").waitFor();
  await page.getByRole("tab", { name: "Simulation" }).click();
  await page.getByTestId("sim-backyard-motion").click();
  await page.getByRole("button", { name: "Lock front door", exact: true }).click();
  await page.getByRole("tab", { name: "Live" }).click();
  await page.waitForTimeout(4000);
  const marks = page.locator(".timeline .mark");
  let worst = 0;
  for (let i = 0; i < (await marks.count()); i++) {
    await marks.nth(i).hover();
    await page.waitForTimeout(50);
    const w = await page.evaluate(() =>
      Math.max(
        document.documentElement.scrollWidth - innerWidth,
        document.documentElement.scrollHeight - innerHeight,
      ),
    );
    worst = Math.max(worst, w);
  }
  expect(worst).toBe(0);
});
