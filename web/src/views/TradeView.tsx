import { useEffect, useMemo, useRef, useState } from "react";
import { Chart, ResPicker } from "../components/Chart";
import { useChannel, usePoll } from "../lib/api";
import { clock, clockMs, decimalsOf, fmt, fmtCompact, pct, signed } from "../lib/format";
import { useSession, type OrderRequest } from "../lib/session";
import type { Book, SymbolInfo, Trade } from "../lib/types";

export function TradeView({ symbol, onSymbol }: { symbol: string; onSymbol: (s: string) => void }) {
  const { data: symbols } = usePoll<SymbolInfo[]>("/api/symbols", 1000);
  const info = symbols?.find((s) => s.symbol === symbol) ?? null;
  const [book, setBook] = useState<Book | null>(null);
  const [res, setRes] = useState(() => Number(localStorage.getItem("kx.res") ?? 60));
  const [showRef, setShowRef] = useState(true);
  const [clickPx, setClickPx] = useState<{ px: number; n: number } | null>(null);

  useEffect(() => setBook(null), [symbol]);
  useChannel<Book>(`book:${symbol}`, setBook);
  useEffect(() => localStorage.setItem("kx.res", String(res)), [res]);

  const pd = decimalsOf(info?.tick ?? 0.01);
  const qd = decimalsOf(info?.lot ?? 1);

  return (
    <div className="tiles trade">
      <section className="tile watch" aria-label="Symbols">
        <div className="tile-head">
          <h2>
            <i>01</i>Markets
          </h2>
        </div>
        <div className="tile-body">
          {symbols?.map((s) => {
            const chg = s.reference > 0 && s.last > 0 ? ((s.last - s.reference) / s.reference) * 100 : NaN;
            return (
              <button key={s.symbol} className="watchrow" aria-current={s.symbol === symbol} onClick={() => onSymbol(s.symbol)}>
                <span className="sym">{s.symbol}</span>
                <span className="px">{s.last > 0 ? fmt(s.last, decimalsOf(s.tick)) : "—"}</span>
                <span className="meta">
                  {s.model === "batch" ? "batch auction" : "continuous"}
                  {s.halted ? " · halted" : ""}
                </span>
                <span className={`chg ${chg > 0 ? "bid" : chg < 0 ? "ask" : "dim"}`}>{Number.isFinite(chg) ? pct(chg) : "vs ref —"}</span>
              </button>
            );
          }) ?? <div className="empty">Waiting for the gateway…</div>}
        </div>
      </section>

      <section className="tile chart-tile" aria-label="Chart">
        <div className="tile-head">
          <div className="quote-head">
            <span className="mono" style={{ fontWeight: 500 }}>
              {symbol}
            </span>
            <span className="big">{book && book.last > 0 ? fmt(book.last, pd) : "—"}</span>
            <span className="kv">
              ref<b>{book ? fmt(book.reference, pd) : "—"}</b>
            </span>
            <span className="kv">
              volume<b>{book ? fmtCompact(book.volume) : "—"}</b>
            </span>
            <span className="kv opt2">
              trades<b>{book ? fmtCompact(book.trades) : "—"}</b>
            </span>
            <span className="kv opt">
              engine time<b>{book ? clock(book.t, true) : "—"}</b>
            </span>
          </div>
          <span className="spacer" />
          <label className="check" title="Overlay the exchange's own candles, recorded by kx-replay">
            <input type="checkbox" checked={showRef} onChange={(e) => setShowRef(e.target.checked)} /> ref
          </label>
          <ResPicker res={res} onRes={setRes} />
        </div>
        <Chart symbol={symbol} res={res} showRef={showRef} decimals={pd} />
      </section>

      <section className="tile book-tile" aria-label="Order book">
        <div className="tile-head">
          <h2>
            <i>02</i>Book
          </h2>
          <span className="spacer" />
          {book?.halted && <span className="chip bad">halted</span>}
          {book && <span className="chip">{book.model}</span>}
          <span className="mono dim" style={{ fontSize: 11 }}>
            seq {book?.seq ?? "—"}
          </span>
        </div>
        <Ladder book={book} pd={pd} qd={qd} onPrice={(px) => setClickPx({ px, n: Date.now() })} />
      </section>

      <section className="tile lower" aria-label="Tape and account">
        <div className="lower-grid">
          <div className="tile">
            <div className="tile-head">
              <h2>
                <i>03</i>Tape
              </h2>
            </div>
            <Tape symbol={symbol} pd={pd} qd={qd} />
          </div>
          <div className="tile">
            <AccountPanel symbols={symbols ?? []} />
          </div>
        </div>
      </section>

      <section className="tile ticket-tile" aria-label="Order ticket">
        <div className="tile-head">
          <h2>
            <i>05</i>Ticket
          </h2>
        </div>
        <Ticket info={info} book={book} preset={clickPx} />
      </section>
    </div>
  );
}

function Ladder({ book, pd, qd, onPrice }: { book: Book | null; pd: number; qd: number; onPrice: (px: number) => void }) {
  const { account } = useSession();
  const mine = useMemo(() => {
    const s = new Set<number>();
    for (const o of account?.orders ?? []) if (book && o.symbol === book.symbol && (o.status === "open" || o.status === "partial")) s.add(o.price);
    return s;
  }, [account, book]);
  if (!book) return <div className="empty">Loading book…</div>;
  const rows = 14;
  const asks = book.asks.slice(0, rows);
  const bids = book.bids.slice(0, rows);
  const max = Math.max(1, ...asks.map((l) => l[1]), ...bids.map((l) => l[1]));
  const bestBid = bids[0]?.[0];
  const bestAsk = asks[0]?.[0];
  const spread = bestBid !== undefined && bestAsk !== undefined ? bestAsk - bestBid : NaN;
  const mid = (bestBid + bestAsk) / 2;
  const auctionIn = book.nextAuctionMs ? Math.max(0, book.nextAuctionMs - book.t) : 0;
  return (
    <div className="ladder">
      {book.model === "batch" && (
        <div className="auction">
          <span>
            next auction <b className="accent">{auctionIn} ms</b>
          </span>
          <span>
            indicative {book.indicativePrice > 0 ? `${fmt(book.indicativePrice, pd)} × ${fmt(book.indicativeVolume, qd)}` : "no cross"}
          </span>
        </div>
      )}
      <div className="ladder-head">
        <span>price</span>
        <span>size</span>
        <span>#</span>
      </div>
      <div className="side asks">
        {[...asks].reverse().map(([p, q, n]) => (
          <div key={p} className={`lrow${mine.has(p) ? " mine" : ""}`} onClick={() => onPrice(p)}>
            <div className="bar" style={{ width: `${(q / max) * 100}%`, background: "var(--ask-dim)" }} />
            <span className="ask">{fmt(p, pd)}</span>
            <span>{fmt(q, qd)}</span>
            <span className="ord">{n}</span>
          </div>
        ))}
      </div>
      <div className="spread">
        <span className="muted">spread {Number.isFinite(spread) ? fmt(spread, pd) : "—"}</span>
        <span>{Number.isFinite(spread) && mid > 0 ? `${((spread / mid) * 1e4).toFixed(1)} bps` : ""}</span>
        <span className="muted">mid {Number.isFinite(mid) ? fmt(mid, pd + 1) : "—"}</span>
      </div>
      <div className="side">
        {bids.map(([p, q, n]) => (
          <div key={p} className={`lrow${mine.has(p) ? " mine" : ""}`} onClick={() => onPrice(p)}>
            <div className="bar" style={{ width: `${(q / max) * 100}%`, background: "var(--bid-dim)" }} />
            <span className="bid">{fmt(p, pd)}</span>
            <span>{fmt(q, qd)}</span>
            <span className="ord">{n}</span>
          </div>
        ))}
      </div>
    </div>
  );
}

function Tape({ symbol, pd, qd }: { symbol: string; pd: number; qd: number }) {
  const [trades, setTrades] = useState<Trade[]>([]);
  const newest = useRef(0);
  useEffect(() => setTrades([]), [symbol]);
  useChannel<Trade[]>(`trades:${symbol}`, (rows, snapshot) => {
    setTrades((t) => {
      const merged = snapshot ? [...rows].reverse() : [...[...rows].reverse(), ...t];
      return merged.slice(0, 120);
    });
  });
  const fresh = trades[0]?.id ?? 0;
  const prev = newest.current;
  newest.current = fresh;
  if (!trades.length)
    return (
      <div className="empty">
        <b>No prints on {symbol} yet</b>Trades appear here as they happen.
      </div>
    );
  return (
    <div className="tile-body tape">
      {trades.map((t) => (
        <div key={t.id} className={`trow${t.id > prev && prev ? " fresh" : ""}`}>
          <span className="dim">
            {clockMs(t.t).slice(0, 8)}
            <span className="ms">{clockMs(t.t).slice(8)}</span>
          </span>
          <span className={t.side === "buy" ? "bid" : "ask"}>{fmt(t.price, pd)}</span>
          <span>{fmt(t.qty, qd)}</span>
          <span>{t.auction ? "AUCT" : t.side === "buy" ? "BUY" : "SELL"}</span>
        </div>
      ))}
    </div>
  );
}

function AccountPanel({ symbols }: { symbols: SymbolInfo[] }) {
  const { account, info, cancel, error } = useSession();
  const [tab, setTab] = useState<"orders" | "positions" | "fills">("orders");
  const dec = (sym: string) => {
    const s = symbols.find((x) => x.symbol === sym);
    return { pd: decimalsOf(s?.tick ?? 0.01), qd: decimalsOf(s?.lot ?? 1), last: s?.last ?? 0 };
  };
  const open = (account?.orders ?? []).filter((o) => o.status === "open" || o.status === "partial" || o.status === "pending");
  const done = (account?.orders ?? []).filter((o) => !(o.status === "open" || o.status === "partial" || o.status === "pending")).slice(-40).reverse();
  return (
    <>
      <div className="tile-head">
        <h2>
          <i>04</i>Account
        </h2>
        <div className="seg" role="tablist">
          <button aria-pressed={tab === "orders"} onClick={() => setTab("orders")}>
            orders {open.length ? `(${open.length})` : ""}
          </button>
          <button aria-pressed={tab === "positions"} onClick={() => setTab("positions")}>
            positions
          </button>
          <button aria-pressed={tab === "fills"} onClick={() => setTab("fills")}>
            fills
          </button>
        </div>
        <span className="spacer" />
        <span className="mono dim who" style={{ fontSize: 11 }} title={info ? "Your web session (account id)" : error ?? undefined}>
          {info ? `${info.username} · #${info.account}` : error ? "not connected" : "connecting…"}
        </span>
      </div>
      <div className="tile-body">
        {tab === "orders" && (
          <table className="grid">
            <thead>
              <tr>
                <th>symbol</th>
                <th>side</th>
                <th className="num">price</th>
                <th className="num">filled / qty</th>
                <th>status</th>
                <th />
              </tr>
            </thead>
            <tbody>
              {[...open, ...done].map((o) => {
                const d = dec(o.symbol);
                const live = o.status === "open" || o.status === "partial";
                return (
                  <tr key={o.clientOrderId}>
                    <td className="mono">{o.symbol}</td>
                    <td className={o.side === "buy" ? "bid" : "ask"}>{o.side}</td>
                    <td className="num">{o.price ? fmt(o.price, d.pd) : "mkt"}</td>
                    <td className="num">
                      {fmt(o.filled, d.qd)} / {fmt(o.qty, d.qd)}
                    </td>
                    <td>
                      <span className={`chip ${o.status === "filled" ? "ok" : o.status === "rejected" ? "bad" : live ? "accent" : ""}`}>{o.status}</span>
                    </td>
                    <td className="right">
                      {live && (
                        <button className="btn small ghost" onClick={() => cancel(o.clientOrderId)}>
                          Cancel
                        </button>
                      )}
                    </td>
                  </tr>
                );
              })}
            </tbody>
          </table>
        )}
        {tab === "orders" && !account?.orders.length && (
          <div className="empty">
            <b>No orders yet</b>Use the ticket, or click a price in the book to prefill it.
          </div>
        )}
        {tab === "positions" && account && (
          <table className="grid">
            <thead>
              <tr>
                <th>asset</th>
                <th className="num">quantity</th>
                <th className="num">reserved</th>
                <th className="num">mark value</th>
                <th className="num">realized P&amp;L</th>
              </tr>
            </thead>
            <tbody>
              <tr>
                <td className="mono">cash</td>
                <td className="num">{fmt(account.cash, 2)}</td>
                <td className="num">{fmt(account.reservedCash, 2)}</td>
                <td className="num">{fmt(account.cash, 2)}</td>
                <td className="num dim">fees {fmt(account.fees, 2)}</td>
              </tr>
              {account.positions.map((p) => {
                const d = dec(p.symbol);
                return (
                  <tr key={p.symbol}>
                    <td className="mono">{p.symbol}</td>
                    <td className="num">{fmt(p.qty, d.qd)}</td>
                    <td className="num">{fmt(p.reserved, d.qd)}</td>
                    <td className="num">{fmt(p.qty * d.last, 2)}</td>
                    <td className={`num ${p.realizedPnl > 0 ? "bid" : p.realizedPnl < 0 ? "ask" : ""}`}>{signed(p.realizedPnl)}</td>
                  </tr>
                );
              })}
            </tbody>
          </table>
        )}
        {tab === "fills" && (
          <table className="grid">
            <thead>
              <tr>
                <th>seq</th>
                <th>symbol</th>
                <th>side</th>
                <th className="num">price</th>
                <th className="num">qty</th>
                <th>role</th>
              </tr>
            </thead>
            <tbody>
              {[...(account?.fills ?? [])].reverse().map((f) => {
                const d = dec(f.symbol);
                return (
                  <tr key={`${f.seq}-${f.clientOrderId}`}>
                    <td className="mono dim">{f.seq}</td>
                    <td className="mono">{f.symbol}</td>
                    <td className={f.side === "buy" ? "bid" : "ask"}>{f.side}</td>
                    <td className="num">{fmt(f.price, d.pd)}</td>
                    <td className="num">{fmt(f.qty, d.qd)}</td>
                    <td className="dim">{f.maker ? "maker" : "taker"}</td>
                  </tr>
                );
              })}
            </tbody>
          </table>
        )}
      </div>
    </>
  );
}

function Ticket({ info, book, preset }: { info: SymbolInfo | null; book: Book | null; preset: { px: number; n: number } | null }) {
  const { place, lastEvent, cancelAll } = useSession();
  const [side, setSide] = useState<"buy" | "sell">("buy");
  const [type, setType] = useState<OrderRequest["type"]>("limit");
  const [price, setPrice] = useState("");
  const [stop, setStop] = useState("");
  const [qty, setQty] = useState("");
  const [tif, setTif] = useState<"gtc" | "ioc" | "fok" | "day">("gtc");
  const [postOnly, setPostOnly] = useState(false);
  const [busy, setBusy] = useState(false);
  const [msg, setMsg] = useState<{ ok: boolean; text: string } | null>(null);
  const [touched, setTouched] = useState(false);
  const pd = decimalsOf(info?.tick ?? 0.01);
  const sym = info?.symbol ?? "";

  // Sensible defaults when switching symbol: one lot-ish size and the touch price.
  useEffect(() => {
    setPrice("");
    setStop("");
    setQty(info ? String(info.lot >= 1 ? 10 : Number((info.lot * 100).toFixed(decimalsOf(info.lot)))) : "");
    setMsg(null);
    setTouched(false);
  }, [sym]); // eslint-disable-line react-hooks/exhaustive-deps

  useEffect(() => {
    if (preset) {
      setPrice(preset.px.toFixed(pd));
      if (type === "market") setType("limit");
    }
  }, [preset]); // eslint-disable-line react-hooks/exhaustive-deps

  useEffect(() => {
    if (!lastEvent || lastEvent.symbol !== sym) return;
    if (lastEvent.type === "Reject") setMsg({ ok: false, text: `rejected: ${lastEvent.reason}` });
    else if (lastEvent.type === "Fill" || lastEvent.type === "PartialFill")
      setMsg({ ok: true, text: `${lastEvent.type === "Fill" ? "filled" : "partial"} ${lastEvent.lastQty} @ ${fmt(lastEvent.lastPrice, pd)}` });
    else if (lastEvent.type === "Ack") setMsg({ ok: true, text: `accepted · order ${lastEvent.orderId} · seq ${lastEvent.seq}` });
  }, [lastEvent]); // eslint-disable-line react-hooks/exhaustive-deps

  const touch = side === "buy" ? book?.asks[0]?.[0] : book?.bids[0]?.[0];
  const q = Number(qty);
  const p = Number(price);
  const qtyErr = !qty || !(q > 0) ? "Enter a quantity" : info && q < info.lot ? `Minimum ${info.lot}` : null;
  const needsPrice = type === "limit" || type === "stop-limit";
  const priceErr = needsPrice && !(p > 0) ? "Enter a limit price" : null;
  const stopErr = (type === "stop" || type === "stop-limit") && !(Number(stop) > 0) ? "Enter a trigger price" : null;
  const notional = (needsPrice ? p : touch ?? book?.last ?? 0) * (q || 0);

  const submit = async (e: React.FormEvent) => {
    e.preventDefault();
    setTouched(true);
    if (!info || qtyErr || priceErr || stopErr) return;
    setBusy(true);
    try {
      const id = await place({
        symbol: info.symbol,
        side,
        type,
        qty: q,
        price: needsPrice ? p : undefined,
        stopPrice: type === "stop" || type === "stop-limit" ? Number(stop) : undefined,
        tif: type === "market" ? "ioc" : tif,
        postOnly: type === "limit" && postOnly ? true : undefined,
      });
      setMsg({ ok: true, text: `sent · client order ${id}` });
    } catch (err) {
      setMsg({ ok: false, text: (err as Error).message });
    } finally {
      setBusy(false);
    }
  };

  return (
    <form className="ticket tile-body" onSubmit={submit} noValidate>
      <div className="sidepick" role="group" aria-label="Side">
        <button type="button" className="b" aria-pressed={side === "buy"} onClick={() => setSide("buy")}>
          Buy
        </button>
        <button type="button" className="s" aria-pressed={side === "sell"} onClick={() => setSide("sell")}>
          Sell
        </button>
      </div>
      <div className="row2">
        <div className="field">
          <label htmlFor="t-type">Type</label>
          <select id="t-type" value={type} onChange={(e) => setType(e.target.value as OrderRequest["type"])}>
            <option value="limit">Limit</option>
            <option value="market">Market</option>
            <option value="stop">Stop</option>
            <option value="stop-limit">Stop limit</option>
          </select>
        </div>
        <div className="field">
          <label htmlFor="t-tif">Time in force</label>
          <select id="t-tif" value={type === "market" ? "ioc" : tif} disabled={type === "market"} onChange={(e) => setTif(e.target.value as typeof tif)}>
            <option value="gtc">GTC</option>
            <option value="day">Day</option>
            <option value="ioc">IOC</option>
            <option value="fok">FOK</option>
          </select>
        </div>
      </div>
      <div className="row2">
        {needsPrice ? (
          <div className="field">
            <label htmlFor="t-px">Limit price</label>
            <input id="t-px" inputMode="decimal" value={price} placeholder={touch ? touch.toFixed(pd) : ""} onChange={(e) => setPrice(e.target.value)} />
            {touched && priceErr && <span className="err">{priceErr}</span>}
          </div>
        ) : (
          <div className="field">
            <label>Price</label>
            <input disabled value={touch ? `≈ ${touch.toFixed(pd)}` : "best available"} />
          </div>
        )}
        <div className="field">
          <label htmlFor="t-qty">Quantity</label>
          <input id="t-qty" inputMode="decimal" value={qty} onChange={(e) => setQty(e.target.value)} />
          {touched && qtyErr && <span className="err">{qtyErr}</span>}
        </div>
      </div>
      {(type === "stop" || type === "stop-limit") && (
        <div className="field">
          <label htmlFor="t-stop">Trigger price</label>
          <input id="t-stop" inputMode="decimal" value={stop} onChange={(e) => setStop(e.target.value)} />
          {touched && stopErr && <span className="err">{stopErr}</span>}
        </div>
      )}
      {type === "limit" && (
        <label className="check">
          <input type="checkbox" checked={postOnly} onChange={(e) => setPostOnly(e.target.checked)} /> Post-only (reject instead of taking liquidity)
        </label>
      )}
      <button className={`btn ${side === "buy" ? "buy" : "sell"}`} disabled={busy || !info}>
        {side === "buy" ? "Buy" : "Sell"} {sym}
      </button>
      <div className="foot">
        <span>notional ≈ {fmt(notional, 2)}</span>
        <button type="button" className="btn small ghost" onClick={() => sym && cancelAll(sym)}>
          Cancel all {sym}
        </button>
      </div>
      {msg && <div className={`toast ${msg.ok ? "ok" : "bad"}`}>{msg.text}</div>}
    </form>
  );
}
