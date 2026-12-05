// Agent scoreboard: each kx-agent process publishes its stats into a shared-memory section
// ("<instance>.agents", one seqlocked slot per process); the gateway reads it without asking them.

import { useState } from "react";
import { useChannel } from "../lib/api";
import { duration, fmt, fmtCompact, fmtInt, signed } from "../lib/format";
import type { Agent } from "../lib/types";

const STRATEGIES: Record<string, string> = {
  mm: "Quotes a ladder of post-only orders around a fair value (a random walk, or the exchange reference with --anchor), skewed by inventory, moved with in-place amends.",
  noise: "Random flow: 35% marketable IOC orders, the rest resting near the mid; cancels its stale orders.",
  momentum: "EMA crossover on the last trade price; crosses the spread with IOC orders up to a position cap.",
  sniper: "Spins on the market-data seqlock version and lifts quotes that went stale against the last trade.",
  flooder: "Stress test: bursts of far-from-market orders and cancels, to exercise the fair scheduler and ticket back-pressure.",
};

export function AgentsView() {
  const [agents, setAgents] = useState<Agent[] | null>(null);
  useChannel<Agent[]>("agents", setAgents);
  const totalPnl = (a: Agent) => a.symbols.reduce((s, x) => s + x.pnl, 0);
  const maxAbs = Math.max(1, ...(agents ?? []).map((a) => Math.abs(totalPnl(a))));
  return (
    <div className="tiles agents">
      <section className="tile" aria-label="Agent scoreboard">
        <div className="tile-head">
          <h2>
            <i>01</i>Agents
          </h2>
          <span className="spacer" />
          <span className="mono dim" style={{ fontSize: 11 }}>
            {agents ? `${agents.length} live` : ""}
          </span>
        </div>
        <div className="tile-body">
          {agents && agents.length === 0 && (
            <div className="empty">
              <b>No agents are running</b>
              The default manifest starts six; or run <span className="mono">kx-agent --strategy mm</span> yourself.
            </div>
          )}
          {agents && agents.length > 0 && (
            <table className="grid">
              <thead>
                <tr>
                  <th>agent</th>
                  <th>strategy</th>
                  <th className="num">pid</th>
                  <th className="num">uptime</th>
                  <th className="num">sent</th>
                  <th className="num">fills</th>
                  <th className="num">rejects</th>
                  <th className="num">open</th>
                  <th>symbol</th>
                  <th className="num">position</th>
                  <th className="num">volume</th>
                  <th className="num">edge</th>
                  <th className="num">P&amp;L</th>
                  <th />
                </tr>
              </thead>
              <tbody>
                {[...agents]
                  .sort((a, b) => totalPnl(b) - totalPnl(a))
                  .flatMap((a) => {
                    const rows = a.symbols.length ? a.symbols : [null];
                    const tp = totalPnl(a);
                    return rows.map((s, i) => (
                      <tr key={`${a.pid}-${i}`} style={i > 0 ? { borderTop: 0 } : undefined}>
                        <td className="mono">{i === 0 ? a.name : ""}</td>
                        <td className="dim">{i === 0 ? a.strategy : ""}</td>
                        <td className="num">{i === 0 ? a.pid : ""}</td>
                        <td className="num">{i === 0 ? duration(a.uptimeMs) : ""}</td>
                        <td className="num">{i === 0 ? fmtCompact(a.sent) : ""}</td>
                        <td className="num">{i === 0 ? fmtCompact(a.fills) : ""}</td>
                        <td className="num">{i === 0 ? (a.sent ? `${fmtInt(a.rejects)} (${((a.rejects / a.sent) * 100).toFixed(1)}%)` : "0") : ""}</td>
                        <td className="num">{i === 0 ? a.open : ""}</td>
                        <td className="mono">{s?.symbol ?? "—"}</td>
                        <td className="num">{s ? fmt(s.position, 4) : ""}</td>
                        <td className="num">{s ? fmtCompact(s.volume) : ""}</td>
                        <td className={`num ${s && s.edgeBps > 0 ? "bid" : s && s.edgeBps < 0 ? "ask" : ""}`}>{s ? `${s.edgeBps.toFixed(2)} bps` : ""}</td>
                        <td className={`num ${s && s.pnl > 0 ? "bid" : s && s.pnl < 0 ? "ask" : ""}`}>{s ? signed(s.pnl) : ""}</td>
                        <td>
                          {i === 0 && (
                            <div className="pnlbar" title={`total ${signed(tp)}`}>
                              <div
                                style={{
                                  left: tp >= 0 ? "50%" : `${50 - (Math.abs(tp) / maxAbs) * 50}%`,
                                  width: `${(Math.abs(tp) / maxAbs) * 50}%`,
                                  background: tp >= 0 ? "var(--bid)" : "var(--ask)",
                                }}
                              />
                            </div>
                          )}
                        </td>
                      </tr>
                    ));
                  })}
              </tbody>
            </table>
          )}
          {!agents && <div className="empty">Waiting for the agent section…</div>}
        </div>
      </section>
      <section className="tile" aria-label="Strategies">
        <div className="tile-head">
          <h2>
            <i>02</i>Strategies
          </h2>
        </div>
        <div className="tile-body prose">
          {Object.entries(STRATEGIES).map(([k, v]) => (
            <div key={k}>
              <h3 className="mono">{k}</h3>
              <p>{v}</p>
            </div>
          ))}
          <h3>Edge</h3>
          <p>Signed distance between the fill price and the mid at the moment of the fill, in basis points. Market makers should earn it; takers pay it.</p>
          <h3>Where the numbers come from</h3>
          <p>
            Every agent is a separate process in the <code>agents</code> Job Object (memory and CPU capped by the kernel). It writes its own scoreboard slot in a named shared-memory section with a seqlock, so this page reads them
            without any message passing.
          </p>
        </div>
      </section>
    </div>
  );
}
