import { useEffect, useState } from "react";
import type { HubClient } from "@talos/contracts/client";
import { HubProvider, useHub } from "./hub/HubProvider";
import { Connect } from "./pages/Connect";
import { Engineering } from "./pages/Engineering";
import { Live } from "./pages/Live";
import { Replay } from "./pages/Replay";
import { Simulation } from "./pages/Simulation";
import { Configure } from "./pages/Configure";

import { TABS, tabFromHash, tabHash, type Tab } from "./model/view";

// The open page follows the address: back, forward and reload all keep it.
function useTab(): [Tab, (t: Tab) => void] {
  const [tab, setTab] = useState<Tab>(() => tabFromHash(window.location.hash));
  useEffect(() => {
    const onHash = () => setTab(tabFromHash(window.location.hash));
    window.addEventListener("hashchange", onHash);
    return () => window.removeEventListener("hashchange", onHash);
  }, []);
  return [tab, (t) => (window.location.hash = tabHash(t))];
}

export function App() {
  const [conn, setConn] = useState<{ client: HubClient; url: string }>();
  if (!conn) return <Connect onConnected={(client, url) => setConn({ client, url })} />;
  return (
    <HubProvider client={conn.client}>
      <Shell url={conn.url} onDisconnect={() => setConn(undefined)} />
    </HubProvider>
  );
}

function Shell({ url, onDisconnect }: { url: string; onDisconnect: () => void }) {
  const [tab, setTab] = useTab();
  const { status, error, stateStale, property } = useHub();
  return (
    <div className="app">
      <header className="topbar">
        <h1 className="brand">
          <span>Talos</span>
          {property && (
            <>
              <span className="sep">/</span>
              <span className="place mono">{property.id}</span>
            </>
          )}
        </h1>
        <nav role="tablist">
          {TABS.map((t) => (
            <button
              key={t}
              role="tab"
              aria-selected={tab === t}
              className={tab === t ? "tab active" : "tab"}
              onClick={() => setTab(t)}
            >
              {t}
            </button>
          ))}
        </nav>
        <span className={`conn conn-${status}`} title={error} data-testid="connection">
          {status === "live" ? "Live" : status === "connecting" ? "Connecting…" : "Reconnecting…"}
          <span className="conn-url">{url.replace(/^https?:\/\//, "")}</span>
          {stateStale && (
            <span className="conn-stale" data-testid="state-stale">
              {" "}
              · state out of date, shown as unknown
            </span>
          )}
        </span>
        <button className="link" onClick={onDisconnect}>
          Disconnect
        </button>
      </header>
      <main>
        {tab === "Live" && <Live />}
        {tab === "Replay" && <Replay />}
        {tab === "Configure" && <Configure />}
        {tab === "Engineering" && <Engineering />}
        {tab === "Simulation" && <Simulation />}
      </main>
    </div>
  );
}
