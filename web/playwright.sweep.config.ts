// The UI sweep, run by watchingeye (not part of CI yet). Build the site first; `pnpm -C web sweep` does both.
// Projects: selftest, routes, monkey (sweep/eye.sweep.ts) and flows (the e2e specs under the observer).
// Findings, screenshots and replay specs go to web/.ui-sweep/.
import { defineConfig } from "@playwright/test";
import { fileURLToPath } from "node:url";
import { sweepConfig } from "watchingeye";

const out = fileURLToPath(new URL("./.ui-sweep", import.meta.url));
const base = sweepConfig({ out, sweeps: "sweep", title: "Talos web UI sweep" });

// One hub and one devsim on the dev ports: scenarios run one at a time.
export default defineConfig({ ...base, workers: 1, fullyParallel: false });
