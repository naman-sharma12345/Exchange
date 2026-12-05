// Trading session: POST /api/session once (username kept in localStorage), then the private
// "orders" WebSocket channel keeps the account, open orders and fills current.

import { createContext, useCallback, useContext, useEffect, useMemo, useRef, useState, type ReactNode } from "react";
import { ApiError, get, post, socket } from "./api";
import type { Account, ExecEvent, Fill } from "./types";

interface SessionInfo {
  token: string;
  session: number;
  account: number;
  username: string;
}

export interface OrderRequest {
  symbol: string;
  side: "buy" | "sell";
  type: "limit" | "market" | "stop" | "stop-limit";
  qty: number;
  price?: number;
  stopPrice?: number;
  tif?: "gtc" | "ioc" | "fok" | "day";
  postOnly?: boolean;
  displayQty?: number;
}

interface SessionCtx {
  info: SessionInfo | null;
  account: Account | null;
  error: string | null;
  lastEvent: ExecEvent | null;
  place: (o: OrderRequest) => Promise<number>;
  cancel: (clientOrderId: number) => Promise<void>;
  cancelAll: (symbol: string) => Promise<void>;
  rename: (username: string) => void;
}

const Ctx = createContext<SessionCtx | null>(null);

function defaultUser(): string {
  const saved = localStorage.getItem("kx.user");
  if (saved) return saved;
  const u = `trader-${Math.random().toString(36).slice(2, 7)}`;
  localStorage.setItem("kx.user", u);
  return u;
}

export function SessionProvider({ children }: { children: ReactNode }) {
  const [user, setUser] = useState(defaultUser);
  const [info, setInfo] = useState<SessionInfo | null>(null);
  const [account, setAccount] = useState<Account | null>(null);
  const [error, setError] = useState<string | null>(null);
  const [lastEvent, setLastEvent] = useState<ExecEvent | null>(null);
  const infoRef = useRef<SessionInfo | null>(null);

  const open = useCallback(async () => {
    try {
      const s = await post<SessionInfo>("/api/session", { username: user });
      infoRef.current = s;
      setInfo(s);
      setError(null);
      socket.auth(s.token);
      setAccount(await get<Account>(`/api/account?token=${s.token}`));
    } catch (e) {
      setError((e as Error).message);
      setTimeout(open, 2000);
    }
  }, [user]);

  useEffect(() => {
    open();
  }, [open]);

  // Private stream: snapshot, exec reports, account and position updates.
  useEffect(() => {
    return socket.subscribe("orders", (raw) => {
      const d = raw as { kind: string } & Record<string, unknown>;
      if (d.kind === "snapshot") {
        setAccount(d.account as Account);
        return;
      }
      setAccount((a) => {
        if (!a) return a;
        if (d.kind === "account") {
          return { ...a, cash: d.cash as number, reservedCash: d.reservedCash as number, fees: d.fees as number };
        }
        if (d.kind === "position") {
          const p = { symbol: d.symbol as string, qty: d.qty as number, reserved: d.reserved as number, realizedPnl: d.realizedPnl as number };
          const rest = a.positions.filter((x) => x.symbol !== p.symbol);
          return { ...a, positions: [...rest, p].sort((x, y) => x.symbol.localeCompare(y.symbol)) };
        }
        if (d.kind === "exec") {
          const e = d as unknown as ExecEvent;
          setLastEvent(e);
          const orders = [...a.orders];
          const i = orders.findIndex((o) => o.clientOrderId === e.clientOrderId);
          if (i >= 0) {
            orders[i] = { ...orders[i], status: e.status, leaves: e.leaves, filled: e.cumQty || orders[i].filled, orderId: e.orderId || orders[i].orderId, price: e.type === "Amended" ? e.price : orders[i].price };
          } else {
            orders.push({ clientOrderId: e.clientOrderId, orderId: e.orderId, symbol: e.symbol, side: e.side, type: "", tif: "", price: e.lastPrice || e.price, qty: e.leaves + e.cumQty, leaves: e.leaves, filled: e.cumQty, status: e.status, createdMs: Date.now() });
          }
          let fills = a.fills;
          if (e.type === "Fill" || e.type === "PartialFill") {
            const f: Fill = { seq: e.seq, clientOrderId: e.clientOrderId, symbol: e.symbol, side: e.side, price: e.lastPrice, qty: e.lastQty, maker: e.maker, t: Date.now() };
            fills = [...a.fills, f].slice(-200);
          }
          return { ...a, orders: orders.slice(-300), fills };
        }
        return a;
      });
    });
  }, []);

  const withSession = useCallback(
    async <T,>(fn: (s: SessionInfo) => Promise<T>): Promise<T> => {
      const s = infoRef.current;
      if (!s) throw new Error("no session yet");
      try {
        return await fn(s);
      } catch (e) {
        // The gateway restarted (sessions live in its memory): log on again and retry once.
        if (e instanceof ApiError && e.status === 401) {
          await open();
          if (infoRef.current) return fn(infoRef.current);
        }
        throw e;
      }
    },
    [open],
  );

  const place = useCallback(
    (o: OrderRequest) =>
      withSession(async (s) => {
        const r = await post<{ clientOrderId: number }>("/api/orders", { token: s.token, ...o });
        // The exec report can arrive over the WebSocket before this HTTP response: never add twice.
        setAccount((a) =>
          a && !a.orders.some((x) => x.clientOrderId === r.clientOrderId)
            ? {
                ...a,
                orders: [
                  ...a.orders,
                  { clientOrderId: r.clientOrderId, orderId: 0, symbol: o.symbol, side: o.side, type: o.type, tif: o.tif ?? "", price: o.price ?? 0, qty: o.qty, leaves: o.qty, filled: 0, status: "pending", createdMs: Date.now() },
                ],
              }
            : a,
        );
        return r.clientOrderId;
      }),
    [withSession],
  );

  const cancel = useCallback(
    (clientOrderId: number) => withSession(async (s) => void (await post("/api/cancel", { token: s.token, clientOrderId }))),
    [withSession],
  );
  const cancelAll = useCallback(
    (symbol: string) => withSession(async (s) => void (await post("/api/cancel", { token: s.token, all: true, symbol }))),
    [withSession],
  );
  const rename = useCallback((u: string) => {
    localStorage.setItem("kx.user", u);
    setUser(u);
  }, []);

  const value = useMemo(
    () => ({ info, account, error, lastEvent, place, cancel, cancelAll, rename }),
    [info, account, error, lastEvent, place, cancel, cancelAll, rename],
  );
  return <Ctx.Provider value={value}>{children}</Ctx.Provider>;
}

export function useSession(): SessionCtx {
  const c = useContext(Ctx);
  if (!c) throw new Error("SessionProvider missing");
  return c;
}
