import { useEffect, useState } from "react";
import { useLatest, useSocketUp } from "./lib/api";
import { clock, fmtInt, nanos } from "./lib/format";
import { SessionProvider } from "./lib/session";
import type { Status } from "./lib/types";
import { AgentsView } from "./views/AgentsView";
import { KernelView } from "./views/KernelView";
import { TradeView } from "./views/TradeView";
import { TravelView } from "./views/TravelView";

type ViewId = "trade" | "kernel" | "travel" | "agents";
const VIEWS: { id: ViewId; label: string; key: string }[] = [
  { id: "trade", label: "Trade", key: "1" },
  { id: "kernel", label: "Kernel", key: "2" },
  { id: "travel", label: "Time travel", key: "3" },
  { id: "agents", label: "Agents", key: "4" },
];

function viewFromHash(): ViewId {
  const h = location.hash.replace("#", "").split("/")[0];
  return (VIEWS.find((v) => v.id === h)?.id ?? "trade") as ViewId;
}

function Mark() {
  return (
    <svg width="18" height="18" viewBox="0 0 32 32" aria-hidden>
      <rect width="32" height="32" rx="6" fill="#232427" />
      <path d="M10 7v18M10 8.5h13M10 16h8M10 23.5h13" stroke="#e0a43a" strokeWidth="3" fill="none" strokeLinecap="square" />
    </svg>
  );
}

export function App() {
  const [view, setView] = useState<ViewId>(viewFromHash);
  const [symbol, setSymbol] = useState(() => localStorage.getItem("kx.symbol") ?? "BTCUSDT");
  const status = useLatest<Status>("status");
  const up = useSocketUp();
  const e = status?.engine;

  useEffect(() => {
    const on = () => setView(viewFromHash());
    window.addEventListener("hashchange", on);
    return () => window.removeEventListener("hashchange", on);
  }, []);
  useEffect(() => {
    if (location.hash !== `#${view}`) history.replaceState(null, "", `#${view}`);
  }, [view]);
  useEffect(() => localStorage.setItem("kx.symbol", symbol), [symbol]);
  useEffect(() => {
    const on = (ev: KeyboardEvent) => {
      const t = ev.target as HTMLElement;
      if (ev.altKey || ev.ctrlKey || ev.metaKey || t.closest("input, select, textarea")) return;
      const v = VIEWS.find((x) => x.key === ev.key);
      if (v) setView(v.id);
    };
    window.addEventListener("keydown", on);
    return () => window.removeEventListener("keydown", on);
  }, []);

  const external = e && Math.abs(e.wallTimeMs - e.logicalTimeMs) > 5000;

  return (
    <SessionProvider>
      <div className="shell">
        <header className="topbar">
          <div className="brand">
            <Mark />
            Exchange <small>exchange kernel</small>
          </div>
          <nav className="tabs" role="tablist" aria-label="Views">
            {VIEWS.map((v) => (
              <button key={v.id} role="tab" className="tab" aria-selected={view === v.id} onClick={() => setView(v.id)}>
                {v.label} <kbd>{v.key}</kbd>
              </button>
            ))}
          </nav>
          <div className="telemetry" aria-live="off">
            <div className="metric">
              <span>engine</span>
              <b>
                <span className={`dot ${up && e ? "ok" : up ? "warn" : "bad"}`} /> {e ? `${e.role} · epoch ${e.epoch}` : up ? "waiting" : "offline"}
              </b>
            </div>
            <div className="metric">
              <span>sequence</span>
              <b>{e ? fmtInt(e.seq) : "—"}</b>
            </div>
            <div className="metric opt">
              <span>msg/s</span>
              <b>{e ? fmtInt(e.msgsPerSec) : "—"}</b>
            </div>
            <div className="metric opt">
              <span>p50 / p99</span>
              <b>{e ? `${nanos(e.latency.p50)} / ${nanos(e.latency.p99)}` : "—"}</b>
            </div>
            <div className="metric">
              <span>{external ? "data clock" : "engine clock"}</span>
              <b className={external ? "accent" : ""}>{e ? clock(e.logicalTimeMs, !!external) : "—"}</b>
            </div>
          </div>
        </header>
        <main className="view">
          {view === "trade" && <TradeView symbol={symbol} onSymbol={setSymbol} />}
          {view === "kernel" && <KernelView />}
          {view === "travel" && <TravelView symbol={symbol} />}
          {view === "agents" && <AgentsView />}
        </main>
        <footer className="statusbar">
          <span>
            <span className={`dot ${up ? "ok" : "bad"}`} /> {up ? "websocket connected" : "reconnecting…"}
          </span>
          <span>journal {e ? `${e.durability} · durable ${fmtInt(e.journal.durableSeq)}` : "—"}</span>
          <span>standby {e ? `lag ${fmtInt(Math.max(0, e.seq - e.replica.seq))}` : "—"}</span>
          <span className="grow" />
          <span>keys 1–4 switch views · click a book price to prefill the ticket</span>
        </footer>
      </div>
    </SessionProvider>
  );
}
