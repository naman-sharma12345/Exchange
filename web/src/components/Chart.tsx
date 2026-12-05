// Candles from Exchange's own sparse candle store, optionally overlaid with the exchange's
// reference candles ("ref.SYMBOL", written by kx-replay) so you can see how faithfully the
// replay reproduced the real day.

import { useEffect, useRef, useState } from "react";
import {
  ColorType,
  CrosshairMode,
  createChart,
  type IChartApi,
  type ISeriesApi,
  type UTCTimestamp,
} from "lightweight-charts";
import { get, useChannel } from "../lib/api";
import type { Candle } from "../lib/types";

const RES: { s: number; label: string }[] = [
  { s: 1, label: "1s" },
  { s: 60, label: "1m" },
  { s: 300, label: "5m" },
  { s: 900, label: "15m" },
  { s: 3600, label: "1h" },
  { s: 14400, label: "4h" },
  { s: 86400, label: "1D" },
];

const css = (v: string) => getComputedStyle(document.documentElement).getPropertyValue(v).trim();

export function ResPicker({ res, onRes }: { res: number; onRes: (r: number) => void }) {
  return (
    <div className="seg" role="group" aria-label="Candle resolution">
      {RES.map((r) => (
        <button key={r.s} aria-pressed={r.s === res} onClick={() => onRes(r.s)}>
          {r.label}
        </button>
      ))}
    </div>
  );
}

export function Chart({ symbol, res, showRef, decimals }: { symbol: string; res: number; showRef: boolean; decimals: number }) {
  const host = useRef<HTMLDivElement>(null);
  const chart = useRef<IChartApi | null>(null);
  const candles = useRef<ISeriesApi<"Candlestick"> | null>(null);
  const volume = useRef<ISeriesApi<"Histogram"> | null>(null);
  const ref = useRef<ISeriesApi<"Line"> | null>(null);
  const [legend, setLegend] = useState<{ own: number; ref: number; empty: boolean }>({ own: 0, ref: 0, empty: false });

  useEffect(() => {
    if (!host.current) return;
    const c = createChart(host.current, {
      autoSize: true,
      layout: {
        background: { type: ColorType.Solid, color: css("--panel") },
        textColor: css("--muted"),
        fontFamily: "IBM Plex Mono, monospace",
        fontSize: 11,
      },
      grid: { vertLines: { color: "#1d1e21" }, horzLines: { color: "#1d1e21" } },
      rightPriceScale: { borderColor: css("--rule") },
      // Fixed bar width: a handful of bars must not be stretched across the whole pane.
      timeScale: { borderColor: css("--rule"), timeVisible: true, secondsVisible: true, barSpacing: 9, minBarSpacing: 2, rightOffset: 6 },
      crosshair: {
        mode: CrosshairMode.Normal,
        vertLine: { color: "#4a4c51", labelBackgroundColor: "#2a2c30" },
        horzLine: { color: "#4a4c51", labelBackgroundColor: "#2a2c30" },
      },
    });
    const up = css("--bid");
    const down = css("--ask");
    candles.current = c.addCandlestickSeries({
      upColor: up,
      downColor: down,
      borderVisible: false,
      wickUpColor: up,
      wickDownColor: down,
    });
    volume.current = c.addHistogramSeries({ priceScaleId: "vol", priceFormat: { type: "volume" }, lastValueVisible: false, priceLineVisible: false });
    c.priceScale("vol").applyOptions({ scaleMargins: { top: 0.82, bottom: 0 } });
    ref.current = c.addLineSeries({ color: css("--accent"), lineWidth: 1, lineStyle: 2, priceLineVisible: false, lastValueVisible: false, crosshairMarkerVisible: false });
    chart.current = c;
    return () => {
      c.remove();
      chart.current = null;
    };
  }, []);

  useEffect(() => {
    candles.current?.applyOptions({ priceFormat: { type: "price", precision: decimals, minMove: 1 / 10 ** decimals } });
  }, [decimals]);

  // Initial history whenever symbol / resolution / overlay change.
  useEffect(() => {
    let alive = true;
    const load = async () => {
      const [own, refc] = await Promise.all([
        get<Candle[]>(`/api/candles?symbol=${encodeURIComponent(symbol)}&res=${res}&limit=1500`).catch(() => [] as Candle[]),
        showRef ? get<Candle[]>(`/api/candles?symbol=${encodeURIComponent(symbol)}&res=${res}&limit=1500&series=ref`).catch(() => [] as Candle[]) : Promise.resolve([] as Candle[]),
      ]);
      if (!alive) return;
      candles.current?.setData(own.map((k) => ({ time: k.t as UTCTimestamp, open: k.o, high: k.h, low: k.l, close: k.c })));
      volume.current?.setData(own.map((k) => ({ time: k.t as UTCTimestamp, value: k.v, color: k.c >= k.o ? "rgba(79,174,143,0.35)" : "rgba(208,98,76,0.35)" })));
      ref.current?.setData(refc.map((k) => ({ time: k.t as UTCTimestamp, value: k.c })));
      setLegend({ own: own.length, ref: refc.length, empty: own.length === 0 });
      const ts = chart.current?.timeScale();
      ts?.applyOptions({ barSpacing: 9 });
      ts?.scrollToRealTime();
    };
    load();
    return () => {
      alive = false;
    };
  }, [symbol, res, showRef]);

  useChannel<Candle[]>(`candles:${symbol}:${res}`, (rows) => {
    for (const k of rows) {
      try {
        candles.current?.update({ time: k.t as UTCTimestamp, open: k.o, high: k.h, low: k.l, close: k.c });
        volume.current?.update({ time: k.t as UTCTimestamp, value: k.v, color: k.c >= k.o ? "rgba(79,174,143,0.35)" : "rgba(208,98,76,0.35)" });
      } catch {
        /* an older bar than the last one (e.g. after an instance reset): ignore */
      }
    }
    if (rows.length) setLegend((l) => (l.empty ? { ...l, empty: false } : l));
  });
  useChannel<Candle[]>(showRef ? `ref:${symbol}:${res}` : null, (rows) => {
    for (const k of rows) {
      try {
        ref.current?.update({ time: k.t as UTCTimestamp, value: k.c });
      } catch {
        /* ignore out-of-order */
      }
    }
    if (rows.length) setLegend((l) => (l.ref === 0 ? { ...l, ref: rows.length } : l));
  });

  return (
    <div className="chart-host">
      <div ref={host} />
      <div className="chart-legend">
        <span>
          <i className="sw" style={{ background: "var(--bid)" }} />
          Exchange trades
        </span>
        {showRef && legend.ref > 0 && (
          <span>
            <i className="sw" style={{ background: "var(--accent)" }} />
            exchange reference
          </span>
        )}
      </div>
      {legend.empty && (
        <div className="empty" style={{ position: "absolute", top: 40, left: 0, zIndex: 2 }}>
          <b>No trades at this resolution yet</b>
          Candles appear as soon as the first trade prints.
        </div>
      )}
    </div>
  );
}
