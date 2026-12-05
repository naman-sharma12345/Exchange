// Shapes of the kx-gateway REST/WebSocket payloads.

export type Level = [price: number, qty: number, orders: number];

export interface SymbolInfo {
  symbol: string;
  id: number;
  priceScale: number;
  qtyScale: number;
  tick: number;
  lot: number;
  model: "continuous" | "batch";
  last: number;
  reference: number;
  volume: number;
  trades: number;
  halted: boolean;
}

export interface Book {
  symbol: string;
  seq: number;
  t: number;
  last: number;
  reference: number;
  volume: number;
  turnover: number;
  trades: number;
  model: "continuous" | "batch";
  halted: boolean;
  indicativePrice: number;
  indicativeVolume: number;
  nextAuctionMs: number;
  haltUntilMs: number;
  bids: Level[];
  asks: Level[];
}

export interface Trade {
  id: number;
  seq: number;
  t: number;
  price: number;
  qty: number;
  side: "buy" | "sell";
  auction: boolean;
}

export interface Candle {
  t: number; // bucket start, unix seconds
  o: number;
  h: number;
  l: number;
  c: number;
  v: number;
  n: number;
  vwap: number;
}

export interface ClientRing {
  slot: number;
  gen: number;
  pid: number;
  kind: string;
  name: string;
  inDepth: number;
  outDepth: number;
  inHighWater: number;
  outFull: number;
  msgsIn: number;
  msgsOut: number;
  dropped: number;
  tickets: number;
  sessions: number;
  pass: number;
}

export interface EngineStatus {
  pid: number;
  role: string;
  epoch: number;
  seq: number;
  logicalTimeMs: number;
  wallTimeMs: number;
  startedMs: number;
  msgsTotal: number;
  msgsPerSec: number;
  trades: number;
  orders: number;
  rejects: number;
  cancels: number;
  auctions: number;
  halts: number;
  parks: number;
  wakeups: number;
  doorbells: number;
  ticksInjected: number;
  scheduler: string;
  fairness: number;
  durability: string;
  journal: {
    records: number;
    bytes: number;
    commits: number;
    durableSeq: number;
    avgGroup: number;
    flushP50Ns: number;
    flushP99Ns: number;
    flushMaxNs: number;
    gateHeld: number;
    window?: number;
    windowStalls?: number;
  };
  replica: { state: number; seq: number; checkpointSeq: number };
  stateHash: string;
  latency: { p50: number; p99: number; p999: number; max: number; applyP50: number; applyP99: number; hist: number[] };
  memory: {
    workingSet: number;
    commit: number;
    pageFaults: number;
    cpuUserNs: number;
    cpuKernelNs: number;
    contextSwitches: number;
    cpu: number;
    timerWheel: number;
  };
  clients: ClientRing[];
}

export interface Status {
  engine: EngineStatus;
  [k: string]: unknown;
}

export interface Proc {
  name: string;
  group: string;
  role: string;
  pid: number;
  state: string;
  restarts: number;
  lastExit: number;
  startedMs: number;
  cpuUserNs: number;
  cpuKernelNs: number;
  workingSet: number;
  privateBytes: number;
  pageFaults: number;
  handles: number;
  threads: number;
  ioRead: number;
  ioWrite: number;
}

export interface JobGroup {
  name: string;
  memoryLimit: number;
  cpuRate: number;
  active: number;
  total: number;
  terminated: number;
  cpuNs: number;
  peakProcessMemory: number;
  peakJobMemory: number;
  memoryLimitHits: number;
}

export interface SupEvent {
  n: number;
  t: number;
  kind: number | string;
  text: string;
}

export interface Processes {
  supervisorPid: number;
  heartbeatMs: number;
  alive: boolean;
  iocpMessages: number;
  dumps: number;
  processes: Proc[];
  groups: JobGroup[];
  events: SupEvent[];
}

export interface AgentSym {
  symbol: string;
  position: number;
  volume: number;
  fills: number;
  pnl: number;
  edgeBps: number;
}

export interface Agent {
  name: string;
  strategy: string;
  pid: number;
  uptimeMs: number;
  sent: number;
  fills: number;
  rejects: number;
  open: number;
  throttled: number;
  symbols: AgentSym[];
}

export interface Journal {
  segments: { name: string; bytes: number }[];
  checkpoints: { seq: number; bytes: number }[];
}

export interface ReplayBook {
  symbol: string;
  last: number;
  volume: number;
  trades: number;
  model: string;
  halted: boolean;
  bids: Level[];
  asks: Level[];
}

export interface ReplayResult {
  seq: number;
  requested: number;
  fromSeq: number;
  replayed: number;
  ms: number;
  stateHash: string;
  logicalTimeMs: number;
  invariants: boolean;
  stats: { messages: number; orders: number; rejects: number; trades: number; cancels: number; auctions: number; halts: number; stp: number };
  books: ReplayBook[];
}

export interface Order {
  clientOrderId: number;
  orderId: number;
  symbol: string;
  side: "buy" | "sell";
  type: string;
  tif: string;
  price: number;
  qty: number;
  leaves: number;
  filled: number;
  status: string;
  createdMs: number;
}

export interface Fill {
  seq: number;
  clientOrderId: number;
  symbol: string;
  side: "buy" | "sell";
  price: number;
  qty: number;
  maker: boolean;
  t: number;
}

export interface Position {
  symbol: string;
  qty: number;
  reserved: number;
  realizedPnl: number;
}

export interface Account {
  username: string;
  session: number;
  account: number;
  cash: number;
  reservedCash: number;
  fees: number;
  positions: Position[];
  orders: Order[];
  fills: Fill[];
}

export interface ExecEvent {
  kind: "exec";
  type: string;
  clientOrderId: number;
  orderId: number;
  seq: number;
  symbol: string;
  side: "buy" | "sell";
  price: number;
  lastPrice: number;
  lastQty: number;
  leaves: number;
  cumQty: number;
  maker: boolean;
  reason: string;
  status: string;
}
