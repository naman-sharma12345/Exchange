# KernelX architecture

KernelX is a single-host exchange whose processes are arranged the way an operating system
arranges a kernel and its user programs. One deterministic matching core sits at the center, and
every Windows mechanism around it has a job you can point at.

```mermaid
flowchart LR
    subgraph agents["Job: agents (256 MiB, 50% CPU caps)"]
        mm[kx-agent mm]
        noise[kx-agent noise]
        snipe[kx-agent sniper]
    end
    subgraph services["Job: services (1 GiB cap)"]
        gw[kx-gateway<br/>IOCP HTTP + WebSocket]
        cd[kx-candles<br/>sparse mmap store]
        feed[kx-feed / kx-replay<br/>market data sources]
    end
    subgraph engine["Job: engine"]
        prim[kx-engine primary<br/>sequencer + core]
        jt[journal thread<br/>SHA-256 chain, group commit]
        rep[kx-engine replica<br/>hot standby]
    end
    sup[kx-supervisor<br/>Job Objects + IOCP]
    browser((browser))

    mm & noise & snipe & gw & feed -- "SPSC rings<br/>(shared sections + doorbell)" --> prim
    prim -- "exec reports<br/>(per-client out rings)" --> mm & gw
    prim -- "seqlocked book pages" --> mm & gw & snipe
    prim -- "trade broadcast ring" --> cd & gw
    prim --> jt -- "journal ring" --> rep
    jt -- "segments + checkpoints" --> disk[(data/)]
    cd -- "*.kxc sparse files" --> disk
    sup -. "spawn, limits, restart, failover" .-> engine & services & agents
    browser <-- "REST + WS" --> gw
```

## Processes

| Process | Role | OS mechanisms |
|---|---|---|
| `kx-supervisor` | Starts everything from a manifest, restarts with backoff, decides engine roles, ordered shutdown | Job Objects (one per group: memory and CPU-rate caps, kill-on-close), the job's IOCP for exit and limit notifications, `PROC_THREAD_ATTRIBUTE_HANDLE_LIST` so children inherit only their log handle, a named-event stop protocol, minidumps on crash |
| `kx-engine` (primary) | Sequencer + deterministic core + journal + market data | Named shared sections, `WaitOnAddress` / event doorbells, MMCSS and pinning (optional), a high-resolution waitable timer for auctions and expiries |
| `kx-engine` (replica) | Tails the journal ring, applies the same records, checkpoints, and promotes itself when the primary dies | Process handle wait on the primary, registry epoch bump |
| `kx-gateway` | HTTP/1.1 + WebSocket edge, web sessions, rate limits, static UI | One thread on an I/O completion port: `AcceptEx`, `WSARecv`/`WSASend`, `TransmitFile` for static files, `SO_EXCLUSIVEADDRUSE`; BCrypt SHA-1 for the WebSocket handshake and the RNG for tokens; journal replays on a worker thread that posts its result back to the port |
| `kx-candles` | OHLCV for 7 resolutions, catch-up from the journal, idempotent by trade id | NTFS sparse files (`FSCTL_SET_SPARSE`), whole-year memory mappings: a year of 1-second candles is ~2 GB logical but only touched pages use disk |
| `kx-agent` | Market maker, noise, momentum, sniper, flooder | A seqlocked scoreboard slot in a shared section |
| `kx-replay` | Binance klines → trades, ITCH 5.0 → order-by-order flow, external clock | Read-only memory-mapped ITCH decoding |
| `kx-feed` | Live Binance / Binance.US / Coinbase stream → reference prices, mirrored trades and depth | WinHTTP WebSockets (the OS's TLS and HTTP stack) |
| `kxctl` | Inspect, control, verify, replay, benchmark, experiments | Everything above, read-only |

## The core is a pure function

`core::Exchange::apply(slot)` takes one sequenced message and mutates the books and the ledger.
It has no clock (time arrives in `Tick` messages or in the message header), no I/O, no
allocation on the hot path and no randomness. Everything else follows from that:

- **The journal is the database.** Each record is the exact 128-byte input slot plus its sequence
  number, chained with SHA-256 (`hash_n = H(hash_{n-1} ‖ record_n)`) and CRC-checked.
  `kxctl verify` re-walks the chain and replays from every checkpoint, re-deriving its state hash.
- **Replication is replay.** The replica applies the same records through the same function, so
  failover needs no state transfer. When the primary's process handle signals, the replica bumps
  the registry epoch, takes over the rings and keeps serving. Clients resend anything not yet
  acknowledged, and duplicates are dropped by `(session, client_order_id)`.
- **Time travel is replay.** `/api/replay?seq=N` loads the newest checkpoint ≤ N, verifies its
  hash, and re-applies the tail on a worker thread (about 30k records in 1.4 s in a debug build).
- **Candles can always be rebuilt.** `kx-candles` stores a trade-id watermark per bucket. After a
  crash it catches up from the journal, and replaying a trade twice changes nothing.

## Order flow and the two schedulers

```
client ring ──► intake scheduler ──► sequencer ──► core.apply ──► output gate ──► client out ring
 (per process)   fifo | drr | stride   (seq++)       (books)        (held until      (exec reports)
                 | cancel-first                                       journaled)
                                           └──► journal thread (hash chain, group commit) ──► replica
```

1. **Intake scheduling.** Each client connection has its own SPSC ring with a ticket weight. The
   sequencer picks the next ring with FIFO round-robin, deficit round-robin, stride scheduling
   (lowest virtual time first), or cancel-first. Price-time priority inside the book is never
   affected; only the order *between traders' messages at the door* changes.
2. **External synchrony.** Reports wait in the output gate until their record is durable to the
   chosen level (`none`, `os` page cache, or `disk` write-through), so "acknowledged" always
   means "journaled". The sequencer itself never waits.
3. **Admission window.** The sequencer may run at most `--window` records (default 256) ahead of
   the journal. This is the fix for a real problem found by the flood experiment:

   > Without the window, a journal-bound engine kept sequencing into a 65k-record queue *after*
   > the scheduler. Every trader's acknowledgement then waited behind everyone's backlog, about
   > 25–30 ms, whatever the intake policy. That is bufferbloat. With the window, the backlog stays
   > in the client rings, where the stride scheduler decides who gets the journal's capacity.

   | intake (4 flooders + 1 trader at 1 order/ms) | trader ack p99 | engine msg/s |
   |---|---|---|
   | stride, no window | 31.3 ms | 651k |
   | FIFO, window 256 | 2.1 ms | 610k |
   | stride, window 256 | **1.15 ms** | 627k |
   | stride, window 128 | 0.68 ms | 614k |

   The floor is roughly window ÷ journal throughput, so the window trades a few percent of
   throughput for latency.

## Memory

- **Demand-paged price ladder.** Each book reserves a window of `2^bits` price levels with
  `VirtualAlloc(MEM_RESERVE)` and commits pages only when a level is first touched. A two-level
  bitmap finds the best bid or ask in O(1) (`_BitScanForward64`). The window slides when the
  reference price moves, unless live levels span it.
- **Order pool.** Fixed-size records in a committed arena, addressed by handle (index +
  generation), so a stale handle can never reach a reused order.
- **Market data.** One seqlocked page per symbol (top 20 levels) that any process maps
  read-only, plus an SPMC broadcast ring of trade prints. A reader that falls behind gets a `lost`
  count and catches up from the journal; the writer never waits.

## Market models and safety

- Continuous matching or **frequent batch auctions** per symbol (`KXOS.B` clears every 100 ms at
  one uniform price), switchable at runtime.
- Price collars around a reference price, and circuit breakers that halt a symbol after an N-bps
  move inside a rolling window, then reopen with an auction.
- Commit-charge style risk: an order reserves cash (or inventory) when it is accepted, the way
  Windows reserves commit for a mapping. If the reservation fails, the order is rejected before it
  can rest.
- Self-trade prevention (cancel newest / oldest / both), post-only, IOC/FOK/GTC/Day, stop and
  stop-limit, iceberg display quantity, in-place amend that keeps priority when size goes down.
- Cancel-on-disconnect: when a client process dies, its ring's `died` flag (set by a process-handle
  wait registered with the thread pool) cancels its sessions' orders.
- Connection identity: a ring key is slot + generation. After a full restart the registry is new
  and generations start again, so a new client can receive a key that sessions in the journal still
  hold. The engine treats a connection no engine has attached before as brand new: it retires the
  old sessions under that key (cancelling their orders), forgets their ring positions, and never
  delivers their reports to the newcomer. A client the engine disconnects (for example for not
  reading its reports) notices and exits, and the supervisor restarts it.

## Real data

| Source | Path | What it proves |
|---|---|---|
| Binance daily klines (`scripts/fetch-binance.ps1`, SHA-256 verified) | `kx-replay binance` re-trades each candle's open → low/high → close path between two house accounts, on an external clock | KernelX's own 1h candles for 2026-12-03 match Binance's OHLC exactly (`ref.BTCUSDT` overlay) |
| Nasdaq TotalView-ITCH 5.0 | `kx-replay itch` maps the file read-only, replays adds/executions/cancels/replaces order by order | On a clean instance the top-5 book after 200k messages is **identical** to an independent ITCH reference book |
| Synthetic ITCH | `kx-replay itch-synth` writes protocol-exact files from a simulated FIFO book | Real days are 5–10 GB; the generator gives the same decoder a deterministic, reproducible input |
| Live crypto | `kx-feed` over WinHTTP WebSockets, with fallbacks | Reference prices follow the live market; optional mirrored trades and depth quotes |

## The web console

React + TypeScript + Vite + lightweight-charts, served by the gateway from `web/dist`:

- **Trade**: watchlist, candles with the exchange-reference overlay, depth ladder (batch-auction
  countdown and indicative price), tape, ticket, account, orders and fills.
- **Kernel**: supervisor processes and Job Objects with live CPU, memory, handles and IO; engine
  latency histogram, journal group commit, replica lag, client rings; kill/restart buttons and
  "Kill primary engine" for a live failover.
- **Time travel**: the journal as a timeline with its checkpoints. Pick a sequence number, rebuild
  the exchange there, and compare that book with the live one.
- **Agents**: the shared-memory scoreboard (positions, P&L, edge in bps).
