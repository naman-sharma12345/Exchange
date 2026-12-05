// Time travel: rebuild the whole exchange at any journal sequence number. The gateway loads the
// nearest checkpoint at or below it, verifies its state hash, and re-applies the hash-chained
// journal through the same deterministic core the engine runs - on a worker thread, so the
// gateway's IOCP loop keeps serving.

import { useEffect, useMemo, useRef, useState } from "react";
import { get, useLatest, usePoll } from "../lib/api";
import { bytes, clock, decimalsOf, fmt, fmtInt } from "../lib/format";
import type { Book, Journal, ReplayBook, ReplayResult, Status, SymbolInfo } from "../lib/types";

export function TravelView({ symbol }: { symbol: string }) {
  const status = useLatest<Status>("status");
  const { data: journal } = usePoll<Journal>("/api/journal", 3000);
  const { data: symbols } = usePoll<SymbolInfo[]>("/api/symbols", 5000);
  const head = status?.engine?.seq ?? 0;
  const [seq, setSeq] = useState<number | null>(null);
  const [sym, setSym] = useState(symbol);
  const [result, setResult] = useState<ReplayResult | null>(null);
  const [busy, setBusy] = useState(false);
  const [err, setErr] = useState<string | null>(null);
  const live = useLatest<Book>(`book:${sym}`);
  const track = useRef<HTMLDivElement>(null);
  const dragging = useRef(false);

  useEffect(() => {
    if (seq === null && head > 0) setSeq(Math.max(1, Math.round(head / 2)));
  }, [head, seq]);

  const pickAt = (clientX: number) => {
    const el = track.current;
    if (!el || !head) return;
    const r = el.getBoundingClientRect();
    const f = Math.min(1, Math.max(0, (clientX - r.left) / r.width));
    setSeq(Math.max(1, Math.round(f * head)));
  };

  const rebuild = async (at: number) => {
    setBusy(true);
    setErr(null);
    try {
      setResult(await get<ReplayResult>(`/api/replay?seq=${at}&depth=12`));
    } catch (e) {
      setErr((e as Error).message);
    } finally {
      setBusy(false);
    }
  };

  const cps = journal?.checkpoints ?? [];
  const baseCp = seq ? [...cps].reverse().find((c) => c.seq <= seq) : undefined;
  const info = symbols?.find((s) => s.symbol === sym);
  const pd = decimalsOf(info?.tick ?? 0.01);
  const qd = decimalsOf(info?.lot ?? 1);
  const past = result?.books.find((b) => b.symbol === sym) ?? null;
  const ticks = useMemo(() => (head ? [0, 0.25, 0.5, 0.75, 1].map((f) => Math.round(f * head)) : []), [head]);

  return (
    <div className="tiles travel">
      <section className="tile" aria-label="Journal timeline">
        <div className="tile-head">
          <h2>
            <i>01</i>Journal timeline
          </h2>
          <span className="spacer" />
          <span className="mono dim" style={{ fontSize: 11 }}>
            {journal ? `${journal.segments.length} segment${journal.segments.length === 1 ? "" : "s"} · ${bytes(journal.segments.reduce((a, s) => a + s.bytes, 0))} · ${cps.length} checkpoints` : ""}
          </span>
        </div>
        <div className="timeline">
          <div
            ref={track}
            className="track"
            role="slider"
            tabIndex={0}
            aria-label="Journal sequence number"
            aria-valuemin={1}
            aria-valuemax={head}
            aria-valuenow={seq ?? 0}
            onPointerDown={(e) => {
              dragging.current = true;
              (e.target as HTMLElement).setPointerCapture?.(e.pointerId);
              pickAt(e.clientX);
            }}
            onPointerMove={(e) => dragging.current && pickAt(e.clientX)}
            onPointerUp={() => (dragging.current = false)}
            onKeyDown={(e) => {
              if (!seq) return;
              const step = e.shiftKey ? Math.max(1, Math.round(head / 20)) : Math.max(1, Math.round(head / 200));
              if (e.key === "ArrowRight") setSeq(Math.min(head, seq + step));
              if (e.key === "ArrowLeft") setSeq(Math.max(1, seq - step));
              if (e.key === "Enter") rebuild(seq);
            }}
          >
            {head > 0 && <div className="durable" style={{ width: `${((status?.engine.journal.durableSeq ?? 0) / head) * 100}%` }} />}
            {head > 0 && cps.map((c) => <div key={c.seq} className="cp" style={{ left: `${(c.seq / head) * 100}%` }} title={`checkpoint @ ${fmtInt(c.seq)} (${bytes(c.bytes)})`} />)}
            {head > 0 && seq !== null && <div className="cursor" style={{ left: `${(seq / head) * 100}%` }} />}
          </div>
          <div className="track-axis">
            {ticks.map((t, i) => (
              <span key={i}>{fmtInt(t)}</span>
            ))}
          </div>
          <div className="travel-controls">
            <div className="field">
              <label htmlFor="tt-seq">Sequence</label>
              <input id="tt-seq" inputMode="numeric" value={seq ?? ""} onChange={(e) => setSeq(Number(e.target.value.replace(/\D/g, "")) || 1)} />
            </div>
            <div className="field">
              <label htmlFor="tt-sym">Book</label>
              <select id="tt-sym" value={sym} onChange={(e) => setSym(e.target.value)}>
                {(symbols ?? [{ symbol } as SymbolInfo]).map((s) => (
                  <option key={s.symbol}>{s.symbol}</option>
                ))}
              </select>
            </div>
            <button className="btn primary" disabled={busy || !seq} onClick={() => seq && rebuild(seq)}>
              {busy ? "Rebuilding…" : "Rebuild exchange at this sequence"}
            </button>
            <button className="btn" disabled={busy || !head} onClick={() => rebuild(head)} title="Replays to the head: its state hash should match the live engine's next checkpoint">
              Replay to head
            </button>
            <span className="muted" style={{ fontSize: 12, alignSelf: "center" }}>
              {baseCp ? `starts from checkpoint ${fmtInt(baseCp.seq)}, replays ${fmtInt((seq ?? 0) - baseCp.seq)} records` : seq ? "no checkpoint below: replays from genesis" : ""}
            </span>
          </div>
          {err && <div className="toast bad">{err}</div>}
        </div>
        {result && (
          <div className="proof">
            <span>
              at seq <b>{fmtInt(result.seq)}</b>
            </span>
            <span>
              from checkpoint <b>{fmtInt(result.fromSeq)}</b>
            </span>
            <span>
              replayed <b>{fmtInt(result.replayed)}</b> records in <b>{result.ms.toFixed(1)} ms</b>
            </span>
            <span>
              logical time <b>{clock(result.logicalTimeMs, true)}</b>
            </span>
            <span>
              state hash <b>{result.stateHash}</b>
            </span>
            <span>
              invariants <b className={result.invariants ? "bid" : "ask"}>{result.invariants ? "hold" : "VIOLATED"}</b>
            </span>
          </div>
        )}
      </section>

      <section className="tile" aria-label="Then and now">
        <div className="compare" style={{ height: "100%" }}>
          <section style={{ display: "flex", flexDirection: "column", minHeight: 0 }}>
            <div className="tile-head">
              <h2>
                <i>02</i>
                {sym} at seq {result ? fmtInt(result.seq) : "—"}
              </h2>
            </div>
            <div className="tile-body">{past ? <MiniBook bids={past.bids} asks={past.asks} pd={pd} qd={qd} last={past.last} /> : <div className="empty"><b>Pick a point on the timeline</b>Then rebuild: the book is reconstructed from the journal, not from a snapshot.</div>}</div>
          </section>
          <section style={{ display: "flex", flexDirection: "column", minHeight: 0 }}>
            <div className="tile-head">
              <h2>
                <i>03</i>
                {sym} live · seq {live ? fmtInt(live.seq) : "—"}
              </h2>
            </div>
            <div className="tile-body">{live ? <MiniBook bids={live.bids.slice(0, 12)} asks={live.asks.slice(0, 12)} pd={pd} qd={qd} last={live.last} /> : <div className="empty">Loading…</div>}</div>
          </section>
          <section style={{ display: "flex", flexDirection: "column", minHeight: 0 }}>
            <div className="tile-head">
              <h2>
                <i>04</i>All markets at seq {result ? fmtInt(result.seq) : "—"}
              </h2>
            </div>
            <div className="tile-body">
              {result && <AllBooks books={result.books} symbols={symbols ?? []} />}
              {result && (
                <table className="grid">
                  <tbody>
                    {Object.entries(result.stats).map(([k, v]) => (
                      <tr key={k}>
                        <td className="muted">{k}</td>
                        <td className="num">{fmtInt(v)}</td>
                      </tr>
                    ))}
                  </tbody>
                </table>
              )}
            </div>
          </section>
        </div>
      </section>
    </div>
  );
}

function MiniBook({ bids, asks, pd, qd, last }: { bids: [number, number, number][]; asks: [number, number, number][]; pd: number; qd: number; last: number }) {
  const max = Math.max(1, ...bids.map((l) => l[1]), ...asks.map((l) => l[1]));
  return (
    <div className="ladder" style={{ height: "auto" }}>
      <div className="ladder-head">
        <span>price</span>
        <span>size</span>
        <span>#</span>
      </div>
      {[...asks].reverse().map(([p, q, n]) => (
        <div key={`a${p}`} className="lrow" style={{ cursor: "default" }}>
          <div className="bar" style={{ width: `${(q / max) * 100}%`, background: "var(--ask-dim)" }} />
          <span className="ask">{fmt(p, pd)}</span>
          <span>{fmt(q, qd)}</span>
          <span className="ord">{n}</span>
        </div>
      ))}
      <div className="spread">
        <span className="muted">last</span>
        <span>{last ? fmt(last, pd) : "—"}</span>
      </div>
      {bids.map(([p, q, n]) => (
        <div key={`b${p}`} className="lrow" style={{ cursor: "default" }}>
          <div className="bar" style={{ width: `${(q / max) * 100}%`, background: "var(--bid-dim)" }} />
          <span className="bid">{fmt(p, pd)}</span>
          <span>{fmt(q, qd)}</span>
          <span className="ord">{n}</span>
        </div>
      ))}
      {!bids.length && !asks.length && <div className="empty">Empty book at this point.</div>}
    </div>
  );
}

function AllBooks({ books, symbols }: { books: ReplayBook[]; symbols: SymbolInfo[] }) {
  return (
    <table className="grid">
      <thead>
        <tr>
          <th>symbol</th>
          <th className="num">last</th>
          <th className="num">bid</th>
          <th className="num">ask</th>
          <th className="num">trades</th>
          <th>model</th>
        </tr>
      </thead>
      <tbody>
        {books.map((b) => {
          const s = symbols.find((x) => x.symbol === b.symbol);
          const pd = decimalsOf(s?.tick ?? 0.01);
          return (
            <tr key={b.symbol}>
              <td className="mono">{b.symbol}</td>
              <td className="num">{b.last ? fmt(b.last, pd) : "—"}</td>
              <td className="num bid">{b.bids[0] ? fmt(b.bids[0][0], pd) : "—"}</td>
              <td className="num ask">{b.asks[0] ? fmt(b.asks[0][0], pd) : "—"}</td>
              <td className="num">{fmtInt(b.trades)}</td>
              <td className="dim">
                {b.model}
                {b.halted ? " · halted" : ""}
              </td>
            </tr>
          );
        })}
      </tbody>
    </table>
  );
}
