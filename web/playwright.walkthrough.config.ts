// Screenshot walkthrough of the website (not part of CI). Boots the same real
// hub + devsim + web as the E2E suite and saves PNGs to docs/walkthrough/.
//   pnpm -C web walkthrough
import base from "./playwright.config";
import { defineConfig } from "@playwright/test";

export default defineConfig({
  ...base,
  testDir: "walkthrough",
  timeout: 120_000,
  use: { ...base.use, viewport: { width: 1440, height: 900 }, deviceScaleFactor: 2 },
});
