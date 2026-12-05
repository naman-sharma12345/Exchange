// REST helpers and one shared WebSocket with channel subscriptions, reconnect and re-subscribe.

import { useEffect, useRef, useState } from "react";

export class ApiError extends Error {
  constructor(public status: number, message: string) {
    super(message);
  }
}

export async function get<T>(path: string, signal?: AbortSignal): Promise<T> {
  const r = await fetch(path, { signal });
  const text = await r.text();
  if (!r.ok) {
    let msg = text;
    try {
      msg = JSON.parse(text).error ?? text;
    } catch {
      /* not JSON */
    }
    throw new ApiError(r.status, msg || r.statusText);
  }
  return JSON.parse(text) as T;
}

export async function post<T>(path: string, body: unknown): Promise<T> {
  const r = await fetch(path, {
    method: "POST",
    headers: { "content-type": "application/json" },
    body: JSON.stringify(body),
  });
  const text = await r.text();
  let data: unknown = null;
  try {
    data = text ? JSON.parse(text) : null;
  } catch {
    /* not JSON */
  }
  if (!r.ok) {
    const msg = (data as { error?: string } | null)?.error ?? (text || r.statusText);
    throw new ApiError(r.status, msg);
  }
  return data as T;
}

type Listener = (data: unknown, msg: { ch: string; snapshot?: boolean }) => void;

class Socket {
  private ws: WebSocket | null = null;
  private listeners = new Map<string, Set<Listener>>();
  private counts = new Map<string, number>();
  private token: string | null = null;
  private backoff = 250;
  private stateListeners = new Set<(up: boolean) => void>();
  up = false;

  constructor() {
    this.open();
  }

  private open() {
    const proto = location.protocol === "https:" ? "wss" : "ws";
    const ws = new WebSocket(`${proto}://${location.host}/ws`);
    this.ws = ws;
    ws.onopen = () => {
      this.backoff = 250;
      this.setUp(true);
      const chans = [...this.counts.keys()];
      if (chans.length) ws.send(JSON.stringify({ op: "subscribe", channels: chans }));
      if (this.token) ws.send(JSON.stringify({ op: "auth", token: this.token }));
    };
    ws.onmessage = (ev) => {
      let msg: { ch: string; data: unknown; snapshot?: boolean };
      try {
        msg = JSON.parse(ev.data as string);
      } catch {
        return;
      }
      const ls = this.listeners.get(msg.ch);
      if (ls) for (const l of ls) l(msg.data, msg);
    };
    ws.onclose = () => {
      this.setUp(false);
      this.ws = null;
      setTimeout(() => this.open(), this.backoff);
      this.backoff = Math.min(this.backoff * 2, 5000);
    };
    ws.onerror = () => ws.close();
  }

  private setUp(up: boolean) {
    this.up = up;
    for (const l of this.stateListeners) l(up);
  }

  onState(l: (up: boolean) => void) {
    this.stateListeners.add(l);
    return () => this.stateListeners.delete(l);
  }

  private send(o: unknown) {
    if (this.ws?.readyState === WebSocket.OPEN) this.ws.send(JSON.stringify(o));
  }

  subscribe(ch: string, l: Listener): () => void {
    let set = this.listeners.get(ch);
    if (!set) this.listeners.set(ch, (set = new Set()));
    set.add(l);
    const n = (this.counts.get(ch) ?? 0) + 1;
    this.counts.set(ch, n);
    if (n === 1) this.send({ op: "subscribe", channels: [ch] });
    return () => {
      set!.delete(l);
      const m = (this.counts.get(ch) ?? 1) - 1;
      if (m <= 0) {
        this.counts.delete(ch);
        this.send({ op: "unsubscribe", channels: [ch] });
      } else this.counts.set(ch, m);
    };
  }

  // Private order/fill stream for a web session.
  auth(token: string) {
    this.token = token;
    this.send({ op: "auth", token });
  }
}

export const socket = new Socket();

// Subscribe to a channel for the lifetime of a component. The handler may change between renders.
export function useChannel<T>(ch: string | null, handler: (data: T, snapshot: boolean) => void) {
  const ref = useRef(handler);
  ref.current = handler;
  useEffect(() => {
    if (!ch) return;
    return socket.subscribe(ch, (d, m) => ref.current(d as T, !!m.snapshot));
  }, [ch]);
}

// Latest value of a channel.
export function useLatest<T>(ch: string | null): T | null {
  const [v, setV] = useState<T | null>(null);
  useChannel<T>(ch, (d) => setV(d));
  useEffect(() => setV(null), [ch]);
  return v;
}

export function useSocketUp(): boolean {
  const [up, setUp] = useState(socket.up);
  useEffect(() => {
    const off = socket.onState(setUp);
    return () => {
      off();
    };
  }, []);
  return up;
}

// Polls a REST endpoint.
export function usePoll<T>(path: string | null, ms: number): { data: T | null; error: string | null } {
  const [data, setData] = useState<T | null>(null);
  const [error, setError] = useState<string | null>(null);
  useEffect(() => {
    if (!path) return;
    let alive = true;
    const ctl = new AbortController();
    const tick = async () => {
      try {
        const d = await get<T>(path, ctl.signal);
        if (alive) {
          setData(d);
          setError(null);
        }
      } catch (e) {
        if (alive && !(e instanceof DOMException)) setError((e as Error).message);
      }
    };
    tick();
    const id = setInterval(tick, ms);
    return () => {
      alive = false;
      ctl.abort();
      clearInterval(id);
    };
  }, [path, ms]);
  return { data, error };
}
