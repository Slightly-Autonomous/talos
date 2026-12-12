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

// Found by watchingeye: the camera's view wedge lay over the backyard and patio and caught the pointer, so
// those zones never showed their tips there.
test("a zone under a camera's view still shows its tip", async ({ page }) => {
  await page.setViewportSize({ width: 1440, height: 900 });
  await page.goto("/");
  await page.getByTestId("hub-token").fill("dev-owner-token");
  await page.getByTestId("connect").click();
  await page.getByTestId("connection").waitFor();
  const wedge = await page.locator("path.coverage").first().boundingBox();
  const zone = await page.getByTestId("zone-patio").boundingBox();
  expect(wedge && zone).toBeTruthy();
  // A point inside both: the patio, under the wedge.
  const x = Math.max(wedge!.x, zone!.x) + 4;
  const y = Math.max(wedge!.y, zone!.y) + 4;
  const under = await page.evaluate(
    ([px, py]) =>
      document.elementFromPoint(px!, py!)?.closest("[data-testid]")?.getAttribute("data-testid"),
    [x, y],
  );
  expect(under).toBe("zone-patio");
});
