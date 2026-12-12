// The watchingeye hook (web/sweep): does nothing unless watchingeye opened the page. Its UI sweep resets the
// site's own browser state before each replay and saves what the site believed with every screen it checks.
import { eye } from "watchingeye/app";

let held: () => unknown = () => undefined;

/** What the site holds now, for the sweep: plain JSON (protobuf bigints as numbers). */
export function holdForEye(f: () => unknown): void {
  held = f;
}

eye({
  reset: () => {
    sessionStorage.clear();
    localStorage.clear();
  },
  state: () => held(),
});
