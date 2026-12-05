// The operating-system view: what kx-supervisor and the engine expose through shared memory.
// Processes in Job Objects, per-process accounting, the engine's latency histogram, journal
// group-commit, replica lag, client rings, and chaos controls that kill real processes.

import { useMemo, useRef, useState } from "react";
import { post, useChannel } from "../lib/api";
import { bytes, clock, duration, fmt, fmtCompact, fmtInt, nanos } from "../lib/format";
import type { EngineStatus, Processes, Status } from "../lib/types";
import { Spark } from "../components/Spark";

// kx-supervisor event kinds (ipc/services.hpp).
const EVENT_KIND = ["info", "start", "exit", "crash", "memory", "failover", "command"];
const kindName = (k: string | number) => (typeof k === "number" ? EVENT_KIND[k] ?? String(k) : k);

interface CpuSample {
  t: number;
  ns: number;
}

export function KernelView() {
  const [status, setStatus] = useState<Status | null>(null);
  const [procs, setProcs] = useState<Processes | null>(null);
  const [rate, setRate] = useState<number[]>([]);
  const cpuPrev = useRef(new Map<number, CpuSample>());
  const [cpu, setCpu] = useState(new Map<number, number>());
  const [pending, setPending] = useState<string | null>(null);
  const [notice, setNotice] = useState<string | null>(null);

  useChannel<Status>("status", (s) => {
    setStatus(s);
    setRate((r) => [...r.slice(-119), s.engine?.msgsPerSec ?? 0]);
  });
  useChannel<Processes>("processes", (p) => {
    setProcs(p);
    const now = performance.now();
    const next = new Map<number, number>();
    const prev = cpuPrev.current;
    const cores = navigator.hardwareConcurrency || 1;
    for (const x of p.processes) {
      const ns = x.cpuUserNs + x.cpuKernelNs;
      const s = prev.get(x.pid);
      if (s && now > s.t) next.set(x.pid, Math.max(0, ((ns - s.ns) / 1e6 / (now - s.t)) * 100) / cores);
      prev.set(x.pid, { t: now, ns });
    }
    setCpu(next);
  });

  const act = async (action: string, target: string, confirmText?: string) => {
    if (confirmText && !window.confirm(confirmText)) return;
    setPending(`${action}:${target}`);
    try {
      await post("/api/control", { action, target });
      setNotice(`${action} ${target}: posted to the supervisor mailbox`);
    } catch (e) {
      setNotice(`${action} ${target} failed: ${(e as Error).message}`);
    } finally {
      setTimeout(() => setPending(null), 600);
    }
  };

  const e = status?.engine;
  return (
    <div className="tiles kernel">
      <section className="tile" aria-label="Processes">
        <div className="tile-head">
          <h2>
            <i>01</i>Processes · Job Objects
          </h2>
          <span className="spacer" />
          {procs ? (
            <span className="mono dim" style={{ fontSize: 11 }}>
              supervisor pid {procs.supervisorPid} · IOCP job notifications {procs.iocpMessages} · crash dumps {procs.dumps}
            </span>
          ) : null}
          <button
            className="btn small danger"
            disabled={!procs?.alive || pending !== null}
            title="TerminateProcess on the primary engine. The hot standby promotes itself; clients reconnect."
            onClick={() => act("kill", "engine", "Kill the primary engine process now? The replica takes over; a new standby is started.")}
          >
            Kill primary engine
          </button>
        </div>
        <div className="tile-body">
          {!procs?.alive ? (
            <div className="empty">
              <b>No supervisor running</b>
              Start the exchange with <span className="mono">scripts/run.ps1</span> to see processes, jobs and accounting here.
            </div>
          ) : (
            <ProcTable procs={procs} cpu={cpu} pending={pending} act={act} />
          )}
          {procs?.alive && <Jobs procs={procs} pending={pending} act={act} />}
        </div>
      </section>

      <section className="tile" aria-label="Engine">
        <div className="tile-head">
          <h2>
            <i>02</i>Engine
          </h2>
          <span className="spacer" />
          {e && (
            <>
              <span className="chip accent">epoch {e.epoch}</span>
              <span className="chip">{e.role}</span>
              <span className="chip">pid {e.pid}</span>
            </>
          )}
        </div>
        <div className="tile-body">{e ? <EnginePanel e={e} rate={rate} /> : <div className="empty">Waiting for the engine status page…</div>}</div>
      </section>

      <section className="tile" aria-label="Client rings">
        <div className="tile-head">
          <h2>
            <i>03</i>Shared-memory client rings
          </h2>
          <span className="spacer" />
          <span className="mono dim" style={{ fontSize: 11 }}>
            scheduler {e?.scheduler ?? "—"} · fairness {e ? e.fairness.toFixed(3) : "—"}
          </span>
        </div>
        <div className="tile-body">{e && <Rings e={e} />}</div>
      </section>

      <section className="tile" aria-label="Supervisor events">
        <div className="tile-head">
          <h2>
            <i>04</i>Supervisor events
          </h2>
          <span className="spacer" />
          {notice && (
            <span className="mono muted" style={{ fontSize: 11, overflow: "hidden", textOverflow: "ellipsis" }}>
              {notice}
            </span>
          )}
        </div>
        <div className="tile-body events">
          {[...(procs?.events ?? [])].reverse().map((ev) => (
            <div key={ev.n} className={`k-${kindName(ev.kind)}`}>
              <span className="dim">{clock(ev.t)}</span>
              <span>{kindName(ev.kind)}</span>
              <span>{ev.text}</span>
            </div>
          ))}
          {!procs?.events?.length && <div className="empty">No events yet.</div>}
        </div>
      </section>
    </div>
  );
}

function ProcTable({
  procs,
  cpu,
  pending,
  act,
}: {
  procs: Processes;
  cpu: Map<number, number>;
  pending: string | null;
  act: (a: string, t: string, c?: string) => void;
}) {
  return (
    <table className="grid">
      <thead>
        <tr>
          <th>process</th>
          <th>job</th>
          <th>state</th>
          <th className="num">pid</th>
          <th className="num">cpu</th>
          <th className="num">working set</th>
          <th className="num">private</th>
          <th className="num">faults</th>
          <th className="num">handles</th>
          <th className="num">thr</th>
          <th className="num">io write</th>
          <th className="num">restarts</th>
          <th />
        </tr>
      </thead>
      <tbody>
        {procs.processes.map((p) => {
          const c = cpu.get(p.pid) ?? 0;
          const st = p.state;
          const cls = st === "running" ? "ok" : st === "failed" ? "bad" : st === "backoff" || st === "starting" || st === "waiting" ? "warn" : "";
          return (
            <tr key={p.name}>
              <td className="mono">
                {p.name}
                {p.role ? <span className={p.role === "primary" ? "accent" : "dim"}> · {p.role}</span> : null}
              </td>
              <td className="dim">{p.group}</td>
              <td>
                <span className={`chip ${cls}`}>{st}</span>
              </td>
              <td className="num">{p.pid || "—"}</td>
              <td className="num">
                <div style={{ display: "flex", gap: 6, alignItems: "center", justifyContent: "flex-end" }}>
                  <div className="meter accent" style={{ width: 40 }}>
                    <div style={{ width: `${Math.min(100, c * 4)}%` }} />
                  </div>
                  {c.toFixed(1)}%
                </div>
              </td>
              <td className="num">{bytes(p.workingSet)}</td>
              <td className="num">{bytes(p.privateBytes)}</td>
              <td className="num">{fmtCompact(p.pageFaults)}</td>
              <td className="num">{p.handles}</td>
              <td className="num">{p.threads}</td>
              <td className="num">{bytes(p.ioWrite)}</td>
              <td className="num">{p.restarts}</td>
              <td className="right">
                <button className="btn small ghost" disabled={pending !== null || st !== "running"} onClick={() => act("restart", p.name)} title="Graceful stop (named event), then start">
                  Restart
                </button>
                <button
                  className="btn small ghost"
                  disabled={pending !== null || st !== "running"}
                  onClick={() => act("kill", p.name, `TerminateProcess ${p.name} (pid ${p.pid})? The supervisor restarts it with backoff.`)}
                  title="TerminateProcess - the supervisor notices through the job's IOCP and restarts it"
                >
                  Kill
                </button>
              </td>
            </tr>
          );
        })}
      </tbody>
    </table>
  );
}

function Jobs({ procs, pending, act }: { procs: Processes; pending: string | null; act: (a: string, t: string, c?: string) => void }) {
  return (
    <>
      <div className="section-label">Job objects (one per group; limits enforced by the kernel)</div>
      <table className="grid">
        <thead>
          <tr>
            <th>job</th>
            <th className="num">active / total</th>
            <th className="num">memory cap / process</th>
            <th className="num">peak process</th>
            <th className="num">cpu cap</th>
            <th className="num">cpu time</th>
            <th className="num">limit hits</th>
            <th />
          </tr>
        </thead>
        <tbody>
          {procs.groups.map((g) => (
            <tr key={g.name}>
              <td className="mono">{g.name}</td>
              <td className="num">
                {g.active} / {g.total}
              </td>
              <td className="num">
                {g.memoryLimit ? (
                  <div style={{ display: "flex", gap: 6, alignItems: "center", justifyContent: "flex-end" }}>
                    <div className={`meter ${g.peakProcessMemory / g.memoryLimit > 0.8 ? "warn" : ""}`} style={{ width: 60 }}>
                      <div style={{ width: `${Math.min(100, (g.peakProcessMemory / g.memoryLimit) * 100)}%` }} />
                    </div>
                    {bytes(g.memoryLimit)}
                  </div>
                ) : (
                  <span className="dim">none</span>
                )}
              </td>
              <td className="num">{bytes(g.peakProcessMemory)}</td>
              <td className="num">{g.cpuRate ? `${g.cpuRate}%` : <span className="dim">none</span>}</td>
              <td className="num">{nanos(g.cpuNs)}</td>
              <td className="num">{g.memoryLimitHits}</td>
              <td className="right">
                {g.name !== "engine" && (
                  <button
                    className="btn small danger"
                    disabled={pending !== null || g.active === 0}
                    onClick={() => act("kill-group", g.name, `TerminateJobObject on "${g.name}"? Every process in it dies at once, then restarts.`)}
                  >
                    Kill job
                  </button>
                )}
              </td>
            </tr>
          ))}
        </tbody>
      </table>
    </>
  );
}

function EnginePanel({ e, rate }: { e: EngineStatus; rate: number[] }) {
  const lag = Math.max(0, e.seq - (e.replica?.seq ?? 0));
  const hist = e.latency.hist;
  const lo = 8;
  const hi = 27;
  const buckets = hist.slice(lo, hi);
  const total = buckets.reduce((a, b) => a + b, 0) || 1;
  const max = Math.max(1, ...buckets);
  const p50b = Math.floor(Math.log2(Math.max(1, e.latency.p50)));
  const replicaState = ["none", "following", "promoting", "promoted"][e.replica?.state ?? 0] ?? String(e.replica?.state);
  const uptime = e.wallTimeMs - e.startedMs;
  const logicalSkew = e.logicalTimeMs && Math.abs(e.wallTimeMs - e.logicalTimeMs) > 5000;
  return (
    <>
      <div className="stats">
        <div className="stat">
          <span>sequence</span>
          <b>{fmtInt(e.seq)}</b>
          <small>uptime {duration(uptime)}</small>
        </div>
        <div className="stat">
          <span>messages / s</span>
          <b>{fmtInt(e.msgsPerSec)}</b>
          <Spark values={rate} width={110} height={18} />
        </div>
        <div className="stat">
          <span>wire → apply p50 / p99</span>
          <b>{nanos(e.latency.p50)}</b>
          <small>
            p99 {nanos(e.latency.p99)} · apply {nanos(e.latency.applyP50)}
          </small>
        </div>
        <div className="stat">
          <span>{logicalSkew ? "logical clock (external)" : "logical clock"}</span>
          <b>{clock(e.logicalTimeMs)}</b>
          <small>{logicalSkew ? clock(e.logicalTimeMs, true).slice(0, 10) : "follows wall clock"}</small>
        </div>
        <div className="stat">
          <span>journal ({e.durability})</span>
          <b>{bytes(e.journal.bytes)}</b>
          <small>
            group {e.journal.avgGroup.toFixed(2)} · flush p99 {nanos(e.journal.flushP99Ns)}
          </small>
        </div>
        <div className="stat">
          <span>durable seq</span>
          <b>{fmtInt(e.journal.durableSeq)}</b>
          <small>output gate held {fmtInt(e.journal.gateHeld)}×</small>
        </div>
        <div className="stat">
          <span>hot standby</span>
          <b className={lag > 1000 ? "ask" : ""}>lag {fmtInt(lag)}</b>
          <small>
            {replicaState} · checkpoint {fmtInt(e.replica?.checkpointSeq ?? 0)}
          </small>
        </div>
        <div className="stat">
          <span>engine process</span>
          <b>{bytes(e.memory.workingSet)}</b>
          <small>
            faults {fmtCompact(e.memory.pageFaults)} · cpu {e.memory.cpu}
          </small>
        </div>
      </div>
      <div className="section-label">Latency histogram · log₂ buckets · hot bucket = median</div>
      <div className="hist" role="img" aria-label={`Latency histogram, median ${nanos(e.latency.p50)}`}>
        {buckets.map((n, i) => (
          <div key={i} className={i + lo === p50b ? "hot" : ""} style={{ height: `${n ? Math.max(3, (Math.sqrt(n) / Math.sqrt(max)) * 100) : 0}%` }} title={`${nanos(2 ** (i + lo))} – ${nanos(2 ** (i + lo + 1))}: ${fmtInt(n)} (${((n / total) * 100).toFixed(1)}%)`} />
        ))}
      </div>
      <div className="hist-axis">
        <span>{nanos(2 ** lo)}</span>
        <span>{nanos(2 ** Math.round((lo + hi) / 2))}</span>
        <span>{nanos(2 ** hi)}</span>
      </div>
      <div className="split2" style={{ borderTop: "1px solid var(--rule)" }}>
        <div>
          <div className="section-label">Matching</div>
          <KV rows={[["orders", fmtInt(e.orders)], ["trades", fmtInt(e.trades)], ["cancels", fmtInt(e.cancels)], ["rejects", fmtInt(e.rejects)], ["auctions", fmtInt(e.auctions)], ["halts", fmtInt(e.halts)]]} />
        </div>
        <div>
          <div className="section-label">Sequencer wait strategy</div>
          <KV
            rows={[
              ["parks (WaitOnAddress)", fmtInt(e.parks)],
              ["wake-ups", fmtInt(e.wakeups)],
              ["doorbells", fmtInt(e.doorbells)],
              ["ticks injected", fmtInt(e.ticksInjected)],
              ["journal commits", fmtInt(e.journal.commits)],
              ["admission window", e.journal.window ? `${fmtInt(e.journal.window)} records` : "unbounded"],
              ["window stalls (journal-bound)", fmtInt(e.journal.windowStalls ?? 0)],
              ["state hash", e.stateHash === "0" ? "at checkpoints" : e.stateHash.slice(0, 12)],
            ]}
          />
        </div>
      </div>
    </>
  );
}

function KV({ rows }: { rows: [string, string][] }) {
  return (
    <table className="grid">
      <tbody>
        {rows.map(([k, v]) => (
          <tr key={k}>
            <td className="muted">{k}</td>
            <td className="num">{v}</td>
          </tr>
        ))}
      </tbody>
    </table>
  );
}

function Rings({ e }: { e: EngineStatus }) {
  const rows = useMemo(() => [...e.clients].sort((a, b) => a.slot - b.slot), [e.clients]);
  return (
    <table className="grid">
      <thead>
        <tr>
          <th>slot</th>
          <th>client</th>
          <th>kind</th>
          <th className="num">pid</th>
          <th className="num">in depth</th>
          <th className="num">out depth</th>
          <th className="num">msgs in</th>
          <th className="num">msgs out</th>
          <th className="num">tickets</th>
          <th className="num">dropped</th>
        </tr>
      </thead>
      <tbody>
        {rows.map((c) => (
          <tr key={`${c.slot}-${c.gen}`}>
            <td className="mono dim">
              {c.slot}.{c.gen}
            </td>
            <td className="mono">{c.name}</td>
            <td className="dim">{c.kind}</td>
            <td className="num">{c.pid}</td>
            <td className="num">
              <div style={{ display: "flex", gap: 6, alignItems: "center", justifyContent: "flex-end" }}>
                <div className="meter accent" style={{ width: 40 }}>
                  <div style={{ width: `${Math.min(100, (c.inDepth / Math.max(1, c.inHighWater)) * 100)}%` }} />
                </div>
                {fmtInt(c.inDepth)}
              </div>
            </td>
            <td className="num">{fmtInt(c.outDepth)}</td>
            <td className="num">{fmtCompact(c.msgsIn)}</td>
            <td className="num">{fmtCompact(c.msgsOut)}</td>
            <td className="num">{c.tickets}</td>
            <td className={`num ${c.dropped ? "ask" : ""}`}>{fmt(c.dropped, 0)}</td>
          </tr>
        ))}
      </tbody>
    </table>
  );
}
