import { sweep } from "watchingeye";
import eye from "./eye.config";

// Every sweep (selftest, routes, monkey) for Talos web; playwright.sweep.config.ts runs each as a project.
sweep(eye);
