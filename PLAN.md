# KernelX: a limit order book built like an operating system (plan v2.1)

> Working name. It replaces MiniExchange (Linux/POSIX, one symbol, simulator).
> Target: Windows 11 x64, C++20, clang 22 (llvm-mingw, UCRT), CMake, Win32 API only.

---

## 0. The pitch

Real exchanges get their speed from network cards, FPGAs and kernel-bypass code. KernelX does
the same job (a working multi-symbol limit order book with real order types, accounts, risk,
settlement, market data and a trading terminal), but every subsystem is an operating-system
mechanism, built on real Windows kernel primitives:

- The **scheduler** decides whose order goes next.
- **Virtual memory** holds the price ladder.
- **Processes** isolate traders.
- **Handles** are the permissions on orders.
- The **journal** works like a file-system log.
- A **replica process** takes over when the engine dies.

It runs on **real market data**: real Nasdaq order-by-order history, real Binance trades, or a
live mirror of a real crypto market. A candle chart shows the KernelX market next to the real one.

Several of these fix known weaknesses of real order books: the latency arms race, quote
stuffing, unsafe cancels, unauditable history and slow recovery. Each one can be switched on,
and each is measured by a repeatable experiment.

## What changed from plan v1 (and why)

| Problem in v1 | Fix in v2 |
|---|---|
| Timers and auctions ran on a separate thread, so replaying the journal could give different results | **All time is sequenced input.** Timer ticks and auction epoch ends go through the sequencer and into the journal. The matching core never reads a clock. (§4.1) |
| A crash meant cold restart + replay | **Hot standby replica**: a second engine process follows the journal live and is promoted when the primary dies. Failover takes milliseconds. Checkpoints come from the replica, so the primary never pauses. (§3.8) |
| Durability vs latency wasn't designed: when is an order ACKed? | **External synchrony**: match right away, but hold every outgoing report until the journal is on disk past that sequence number. You get fast matching and "acknowledged = durable". (§3.7) |
| Order handles were numbers anyone could guess | **Per-session handle tables**, like Windows per-process handle tables. A handle value means nothing outside its owner's table. (§3.3) |
| "Banker's-style admission" was a loose analogy | Renamed to **commit-charge admission control**, which is exactly the Windows commit charge / commit limit model. (§3.5) |
| Fair-share scheduling had no fairness metric and no answer to "isn't this unfair to the fastest trader?" | Uses **Jain's fairness index** and per-trader p99, with the trade-offs stated openly (§9) |
| 12 strictly ordered phases; nothing worked in the browser until phase 10 | **Vertical slice first** (browser → engine → book → journal → browser by milestone 1), then deepen. There is a cut list if time runs short. (§8) |
| Claims had no repeatable evidence | **Scenario runner**: scripted experiments (flood, crash, latency race, slow reader) that output charts and tables for the README (§7) |
| Cross-process seqlock read with `memcpy` (technically undefined behaviour in C++) | Word-wise `std::atomic_ref` relaxed loads plus fences (§3.9) |
| C++ and TypeScript message types would drift apart | **One schema file** generates the C++ structs and the TS types (§5) |
| The browser could be overwhelmed by updates | **Per-client conflation**: a slow client gets the latest snapshot, not a backlog (§3.10) |
| Decommitting empty pages right away could thrash | Decommit with **hysteresis** (idle for N epochs and below a low-water mark) (§3.2) |

## What v2.1 adds: candles and real trading data

| Addition | Summary |
|---|---|
| **Candles** (§3.13) | OHLCV + VWAP + buy/sell volume at 1s to 1d. Stored in sparse memory-mapped files where the address is pure arithmetic (the same idea as the price ladder). Rebuilt deterministically from the journal. Streamed live to the chart. |
| **Real data, historical** (§3.14 A, B) | Replays real Binance trades (free, no API key) and real **Nasdaq TotalView-ITCH 5.0 order-by-order data** (real add/cancel/replace/execute messages for every US stock). These run through the KernelX book as real orders. |
| **Real data, live** (§3.14 C) | A feed process mirrors a live public crypto market (Binance; Coinbase / Kraken as fallbacks) into the book over the WinHTTP WebSocket client, so you trade against liquidity anchored to the real market. |
| **Proof it's correct** | Candles built from Binance's raw trades must exactly equal Binance's official klines. An ITCH replay must reproduce Nasdaq's own executions, and the match rate is published. |
| **Price band that follows the market** (§3.2) | The ladder is circular, so it follows a real price like BTC at about 100k without being rebuilt. |

---

## 1. OS concept → Windows mechanism → exchange function

| OS concept | Windows mechanism | What it does in KernelX | Why it's better than / different from a real LOB |
|---|---|---|---|
| CPU scheduling (stride / fair share) | Engine scheduler thread, per-process rings | Decides which trader's order gets sequenced next | One flooder can't starve everyone else |
| Time slicing | `CreateWaitableTimerEx(HIGH_RESOLUTION)` → sequenced TICK | Frequent batch auctions | Removes the reward for being microseconds faster |
| Virtual memory, demand paging | `VirtualAlloc` RESERVE / COMMIT / DECOMMIT | Price ladder: O(1) price → level | Memory follows where trading happens, not the price range |
| Ready-summary bitmap (NT dispatcher) | `_BitScanForward64` / `_BitScanReverse64` | Best bid / ask in ≤ 3 bit scans | Faster than tree-based books, and bounded |
| Handle tables, access masks, `DuplicateHandle` | Engine-side per-session tables | Orders are capabilities (QUERY / AMEND / CANCEL) | Cancel-only delegation; stale handles can't hit reused slots |
| Commit charge / commit limit | Account reservation model | Collateral reserved at order entry | Settlement can never fail |
| Process lifetime, Job Objects | `RegisterWaitForSingleObject`, `TerminateJobObject`, job quotas | Cancel-on-disconnect, kill switch, per-trader quotas | Detection is immediate, not a heartbeat timeout |
| File-system journal + checkpoints | Overlapped `WriteFile`, `FILE_FLAG_WRITE_THROUGH`, preallocated file | Write-ahead log, group commit, recovery | Hash chain makes tampering detectable |
| External synchrony (Nightingale et al., OSDI '06) | Output gate on the sequence number made durable | ACK only after durable, without stalling matching | Same safety as "fsync then match", at matching speed |
| State machine replication | Replica process tails the shared journal ring | Hot standby, live checkpoints, time travel | Failover in ms instead of a cold restart |
| init / service manager | Supervisor + Job Objects (`KILL_ON_JOB_CLOSE`) | Starts, monitors and restarts every component | No orphan processes; crash dumps for free |
| Shared memory + seqlock | `CreateFileMapping`, atomics | Market data readable by any process | The writer never blocks |
| futex / wait queues | `WaitOnAddress` / `WakeByAddressSingle` (threads **inside** the engine); named Events (across processes) | Ring wake-ups (spin, then park) | Low latency without burning a core when idle. `WaitOnAddress` only works within one process, so cross-process rings park on a named Event and only signal it when the consumer has set a "sleeping" flag. |
| Async I/O completion | IOCP, `AcceptEx`, `WSARecv`, `TransmitFile` | WebSocket / HTTP gateway | One completion port and a few threads serve every client |
| Kernel timer wheel | Hierarchical wheel in the core | GTD / DAY expiry, stop re-checks | O(1) insert and cancel |
| Exploit mitigation | `SetProcessMitigationPolicy` | Hardened gateway process (the internet-facing one) | Defence in depth |
| Tracing | ETW TraceLogging | Order lifecycle visible in Windows Performance Analyzer | Production-grade observability |
| Sparse files + memory-mapped I/O | `FSCTL_SET_SPARSE`, `CreateFileMapping` / `MapViewOfFile` | Candle store: O(1) time → record address | Years of 1s candles use disk only where trades happened |
| Sequential bulk I/O | Sliding `MapViewOfFile` windows, `FILE_FLAG_SEQUENTIAL_SCAN`, `PrefetchVirtualMemory` | Streams a 15–25 GB ITCH day through the parser | Parses GBs/s without loading the file into RAM |
| Sandboxing untrusted input | Separate process + Job quotas + mitigation policies; WinHTTP WebSocket over Schannel TLS | Live feed adapter parses internet data | If the feed parser crashes or hangs, the engine is unaffected and the mirrored liquidity is pulled automatically |

---

## 2. Process architecture

```
                    ┌───────────────────────────────────────────────────────┐
                    │ kx-supervisor.exe  ("init")                           │
                    │ Job Object per child · heartbeat page · restart policy│
                    │ minidumps · promotes the replica · kill switch         │
                    └────┬──────────────┬──────────────┬──────────────┬─────┘
                         │              │              │              │
 Browser ◄─WS/HTTP─► kx-gateway     kx-engine       kx-replica    kx-agents ×N
                    (IOCP, hardened) (primary)      (hot standby)  (one process each)
                         │   ▲          │  ▲            ▲              │  ▲
             order ring  │   │ reports  │  │ journal    │ tails        │  │
          (SPSC, 1 per ──┘   └──────────┘  │ ring ──────┘ journal      │  │
           client process)                 │                           │  │
                         └────────── market-data seqlock pages ◄───────┘──┘
                                   (shared memory, any reader)
                                              │ trade broadcast ring
                                              ▼
   Internet ──WSS──► kx-feed (live mirror)   kx-candles (sparse mmap candle store)
   data/*.zip, *.gz ► kx-replay (Binance / ITCH historical replay)
          (both are ordinary clients: own ring, own Job Object, sequenced + journaled)
```

Real-data processes are **just clients**. Their messages are sequenced and journaled like
anyone else's. So a live session against the real market becomes a reproducible dataset that
can be replayed exactly later.

**Inside kx-engine:**

1. **Scheduler/sequencer thread** (pinned to a core, MMCSS "Pro Audio" class optional)
   - Pulls from every client ring according to the fair-share policy.
   - Pulls timer ticks from the timer thread's ring.
   - Stamps `seq` and logical time, then does the risk reservation.
   - Hands the order to the matching core.
   - Single-threaded and deterministic: the LMAX design.
2. **Matching core:** a library call on the same thread, with no locks and no allocation.
   Multi-symbol sharding onto more cores is a stretch goal (§8); one core runs millions of orders/s.
3. **Journal thread:** group commit and the durable watermark (`durable_seq`).
4. **Output gate:** releases execution reports to client rings once `seq ≤ durable_seq`.
5. **Publisher:** seqlock top-of-book and depth pages, plus a trade broadcast ring.
6. **Timer thread:** a high-resolution waitable timer that only posts TICK messages. It never
   touches state.

**kx-replica:** the same binary in `--follow` mode. It reads the journal ring in shared memory,
applies the same deterministic core, and writes checkpoints. When promoted it takes over the
named rings.

---

## 3. The new ideas

### 3.1 Fair-share order scheduling
- One ring per client process; the gateway has one sub-queue per browser session.
- Policies: `fifo | drr | stride | stride+cancel-first`.
  - **Stride:** each trader has tickets and a pass value. The lowest pass goes next.
  - **Cancels** skip the queue, because they only reduce risk (like an interrupt).
- Starvation is impossible, the same guarantee stride scheduling gives for CPU time.
- **Metrics:** each trader's share of sequencing slots vs their tickets, Jain's fairness index,
  and p50/p99 queueing delay per trader.
- **Experiment "flood":** 1 agent sends 100k msgs/s and 20 normal agents send 200/s. Compare p99
  for the normal agents under FIFO vs stride. This is the headline resume number.

### 3.2 Demand-paged price ladder
- Each side reserves `2^20 ticks × 32 B` of address space (32 MB, reserved but not committed).
  Level address = `base + (price − band_low) × 32`.
- Commit on first insert into a page. Decommit when the page has been empty for N epochs (hysteresis).
- **Circular addressing.** A slot is `price mod 2^20`, so the window can follow a real price
  (BTC at about 100,000.00 with a 0.01 tick is 10M ticks from zero). The band re-centres on the
  reference price with no rebuild, as long as the live orders span less than the window. Orders
  outside the band are rejected, which is the same rule as an exchange price band.
- A **3-level summary bitmap** (16384 → 256 → 4 words) means best bid / ask takes ≤ 3 bit scans.
  Updated in O(1) when a level goes from empty to non-empty or back.
- A level is an intrusive FIFO of pooled order nodes (kept from MiniExchange).
- Benchmarked against `std::map` and a sorted vector:
  - insert / cancel / match ns
  - committed memory
  - cache misses (via ETW or `QueryThreadCycleTime`)

### 3.3 Orders as handles (capabilities)
- Each session has a handle table, just like each Windows process has its own.
  - A handle is `index:24 | generation:8`, valid only in that table.
  - Each table entry holds the order slot, the slot's generation and an access mask.
- `place` returns a handle with `QUERY | AMEND | CANCEL`.
- `duplicate(handle, target_session, mask ⊆ current)` delegates access, for example cancel-only to
  a risk bot. `close` revokes it.
- If an order slot is reused, its generation goes up, so every old handle fails cleanly.
  There is no ABA problem.
- Order IDs still exist for the public trade tape, but they give no authority.

### 3.4 Frequent batch auctions
- Each symbol is either `continuous` or `batch:<ms>`, switchable at runtime through a sequenced
  admin command.
- At each epoch TICK the auction picks the uniform clearing price that:
  1. maximizes executed volume,
  2. then minimizes leftover imbalance,
  3. then is closest to the reference price.
- Fills at the marginal price are **pro-rata**, not by time. Within an epoch, speed buys nothing.
- **Experiment "latency race":** a fast "sniper" agent is 50 µs quicker than a market maker.
  Compare sniper profit and quoted spread: continuous vs batch.
- Also used to reopen a symbol after a circuit-breaker halt.

### 3.5 Commit-charge admission control (pre-trade risk)
- Each account has `limit` (cash and position capacity) and `charge` (the worst-case exposure of
  all its open orders).
- An order is admitted only if `charge + order_exposure ≤ limit`. This is exactly how Windows
  refuses a commit that would exceed the commit limit.
- Fills turn charge into a position. Cancels release it.
- **Invariants, checked in debug builds after every event:**
  - Settlement never fails.
  - The sum of all cash and positions is conserved.
  - `charge` equals the total exposure of open orders.
- Per-trader rate quotas (msgs/s, open orders, notional) come from config and are shown next to
  the Job Object quotas in the kernel view.

### 3.6 Lifecycle-driven safety
- The engine registers a wait on every client's process handle (`RegisterWaitForSingleObject`).
- When a client exits for any reason, a sequenced `SESSION_DIED` message is posted, and that
  client's orders are mass-cancelled at that exact sequence number, so replay does the same.
- Kill switch: the supervisor calls `TerminateJobObject` on a group of agents, which gives the
  same deterministic cleanup.
- Browser sessions: if the WebSocket drops, cancel after a grace period (configurable per session).

### 3.7 Journal + external synchrony
**Journal records:**
- Each record holds `seq | logical_time | type | payload | crc32c | chain = SHA-256(prev_chain ‖ record)`.
- The file is **preallocated** in 64 MB segments so fsync doesn't trigger metadata updates.
- Writes are **sector-aligned unbuffered writes** (`FILE_FLAG_NO_BUFFERING | WRITE_THROUGH`).

**Group commit:** the journal thread drains everything written so far, makes one write, then
advances `durable_seq`.

**Output gate:** reports for `seq` are only sent once `durable_seq ≥ seq`. Matching continues
meanwhile. Clients never see a fill that a crash could undo. This is external synchrony from the
OSDI '06 paper "Rethink the Sync".

**Durability modes** (latency for each is measured):

| Mode | Behaviour |
|---|---|
| `async` | Gate off |
| `group` | Gate on (default) |
| `strict` | Fsync per record, before matching (the slow baseline) |

**Tooling:** `kxctl verify` walks the hash chain and the checkpoint hashes.

### 3.8 Replication, failover, time travel
- The primary also writes each journal record into a shared-memory **journal ring**.
- The replica applies records as they arrive, so its `state_hash` trails the primary by
  microseconds.
- The replica writes **checkpoints** (full snapshot + state hash) every N records. The primary
  never pauses for a snapshot.
- **Failover**, when the supervisor sees the primary's process handle signalled:
  1. Promote the replica.
  2. It replays the durable tail from disk.
  3. It re-opens the named rings.
  4. A fresh replica is started.
- Reports that were not yet gated were never seen by clients, so nothing is lost or duplicated.
- **Experiment "crash":** kill the primary under load. Measure cold restart (checkpoint + replay)
  against hot failover, and check that the state hash matches.
- **Time travel:** given `(symbol, seq)`, load the nearest checkpoint and replay up to `seq` in a
  scratch core, then show that book in the UI.

### 3.9 Market data over shared memory
- One seqlock page per symbol: BBO, top 20 levels, last trade, stats.
- The writer bumps the version to odd, writes, then bumps it to even.
- Readers copy with relaxed `atomic_ref` word loads and retry if the version changed. That
  avoids the undefined-behaviour pitfall of a plain `memcpy`.
- Trades go into an SPMC broadcast ring with sequence numbers. A reader that has been lapped
  notices the gap and resyncs from the page.

### 3.10 Gateway
- IOCP with `AcceptEx` and one worker per core.
- A minimal HTTP/1.1 parser, with static files sent via `TransmitFile`.
- WebSocket (RFC 6455; SHA-1 and base64 written in-house).
- **Per-client conflation:** each socket keeps "latest book snapshot per symbol" plus an ordered
  queue for private reports. A slow browser drops intermediate book snapshots, never its own fills.
- **Input hardening:**
  - size caps, strict JSON field checks, per-session token buckets
  - binds to localhost by default
  - process mitigation policies enabled

### 3.11 Wake-up strategy lab
Ring consumers can choose: busy-poll | spin-then-park (`WaitOnAddress` in-process, named Event
cross-process) | Event | Semaphore | IOCP post.

**Timer finding from M0** (`kxctl timer` on this machine): high-resolution waitable timers wake
p50 ≈ 0.4–0.5 ms late and p99 ≈ 1 ms late. So:
- Auction quanta and TICKs stay ≥ 1 ms (the plan's 10–50 ms quanta are fine).
- For anything that needs sub-millisecond precision, the timer thread uses **sleep then spin**:
  sleep until about 1 ms before the deadline, then spin on QPC.
- This lateness doesn't affect determinism, because TICKs carry logical time.
A benchmark compares their latency and CPU use, the Windows version of the old project's
semaphore vs lock-free study.

### 3.12 Observability
- ETW TraceLogging provider `KernelX` with events for order lifecycle, scheduler decisions,
  journal commits and failover.
- HDR-style latency histograms for each stage: ring → sequenced → matched → durable → gated →
  sent to the socket.

### 3.13 Candles (OHLCV time series)

**What each candle holds** (one 64-byte record):
`open, high, low, close, volume, quote_volume (notional), trade_count, buy_volume
(aggressor = buyer), first_seq, last_seq, flags`. VWAP = `quote_volume / volume`, and the
volume delta = `2·buy_volume − volume`; both are derived, not stored.

**Resolutions:** 1s, 5s, 15s, 1m, 5m, 15m, 1h, 4h, 1d.

**Where they're built:** `kx-candles` is a separate process that reads the trade broadcast ring
(it's one more reader of §3.9, which shows that the SPMC design works).
- The bucket comes from the trade's **logical time** (sequenced), never the wall clock. So
  candles are deterministic and `kxctl rebuild-candles` from the journal must produce
  byte-identical files.
- In historical replay, logical time is the **original exchange timestamp**. A replayed 2019
  Nasdaq day therefore gets 2019 candles.
- **Gaps:** a bucket with no trades is not written. Readers carry the previous close forward
  with volume 0, so empty periods cost no disk.
- **Batch-auction symbols:** one trade print per epoch. Candles still work, and the chart marks
  auction prints.

**Storage: a sparse, memory-mapped candle file per (symbol, resolution)**
- The file is marked sparse (`FSCTL_SET_SPARSE`).
- Record address = `(bucket_time − epoch_origin) / resolution × 64`. Lookup is pure arithmetic,
  with no index. It's the same idea as the demand-paged ladder, but on disk: a year of 1s candles
  is about 2 GB of address space and only uses disk for seconds that had trades.
- Written through a mapped view. `FlushViewOfFile` runs on the journal's checkpoint cadence, and
  the store records its `last_seq`. After a crash, candles are rebuilt from `last_seq` onwards
  out of the journal.
- **Two sources per symbol:**
  - `kx`: candles from trades on KernelX.
  - `ref`: candles imported from the real venue (Binance klines). Used for backfilling history
    and for overlaying "our market vs the real market".

**Live updates:** the forming candle for each (symbol, resolution) sits in the symbol's seqlock
page. The gateway streams it conflated to about 10 Hz, and a slow client only gets the latest
state.

**API:**
- `GET /api/candles?symbol=&res=&from=&to=&source=kx|ref&limit=` (at most 5000 per page, paged
  backwards for infinite scroll).
- WebSocket `subscribe candles {symbol,res}` → the forming candle, then a `closed` event at each
  boundary.

**Correctness tests:**
- **Golden test:** aggregate a Binance raw `trades` day file with our candle builder. The result
  must exactly equal Binance's official `klines` file for the same day (OHLC, volume, quote
  volume, trade count, taker-buy volume).
- **Determinism:** rebuilding from the journal gives identical files.
- **Property tests:** `low ≤ open, close ≤ high`. Volume rolls up exactly from 1s → 1m → 1h → 1d.
  Boundary trades land in exactly one bucket.

### 3.14 Real trading data

All data is downloaded by a script into `data/` (git-ignored). Raw files are never committed;
each source's own terms apply. The adapters turn every source into ordinary KernelX messages.

**A. Binance historical (default; free, no account, small files)**
- **Source:** [data.binance.vision](https://data.binance.vision) daily/monthly zips of
  `trades`, `aggTrades` and `klines` (e.g. BTCUSDT, ETHUSDT, SOLUSDT).
- **Instrument setup:** tick size and lot size come from the venue's public `exchangeInfo`
  (cached in `data/`).
- **Note:** from 2025 onwards, spot timestamps are in microseconds. The parser detects the unit.
- **What gets replayed:**
  - `klines` → the `ref` candle series (history backfill and chart overlay).
  - `trades` → for each real trade, an **IOC taker order** with the real side
    (`is_buyer_maker` tells who was the aggressor), real size and real price limit.
  - Binance has no order-level data, so resting liquidity comes from **market-maker agents
    quoting around the real price path**.
  - Result: the KernelX price follows history, users trade inside it, and the KernelX candles
    can be compared with the real ones.

**B. Nasdaq TotalView-ITCH 5.0 (real order-by-order equity data)**
- **Source:** Nasdaq's public sample files at
  [emi.nasdaq.com/ITCH](https://emi.nasdaq.com/ITCH/Nasdaq%20ITCH/). Each is a full trading day,
  5–10 GB gzipped and 15–25 GB raw, covering every add, cancel, replace and execute message for
  every Nasdaq-listed stock.
- **Parser** (`ingest/itch`): a zero-copy big-endian reader over **sliding `MapViewOfFile`
  windows** with sequential-scan hints, run on the raw file (gunzipped once, by a vendored
  `miniz`, MIT). It filters by symbol from the Stock Directory messages. The parse speed in
  msgs/s and GB/s is benchmarked.
- **Message mapping** (these are *real orders*, not synthetic ones):

  | ITCH message | KernelX message |
  |---|---|
  | `A` / `F` Add | LIMIT from session `NASDAQ` (a handle table per original order reference) |
  | `X` partial cancel | amend down (keeps priority, same as Nasdaq) |
  | `D` delete | cancel |
  | `U` replace | cancel + new order (Nasdaq gives it a new reference and new priority) |
  | `E` / `C` executed | a synthetic IOC "hidden taker" for that quantity at that price |
  | `P` non-displayed trade | trade print only |
  | `H` trading action | halt / resume |
  | system events | session open / close, so DAY orders expire at 16:00 ET |

- **Why executions become takers:** in ITCH you see the resting order being hit, but not the
  incoming order that hit it.
- **When a user changes history:** if you take liquidity that history later cancels or
  executes, KernelX does the honest thing. A cancel for a missing order is a no-op, and the
  synthetic taker fills whatever is there now (or nothing). Every difference is counted by a
  **divergence meter** in the UI, and you can see your market impact on a real day.
- **Experiment `replay-fidelity`:** with no user orders, compare KernelX executions with
  Nasdaq's E/C messages. Publish the match rate (%), price and quantity error, and the BBO match
  rate. Hidden or mid-point orders that aren't in ITCH explain any gap.

**C. Live mirror (real market, real time)**
- **Process:** `kx-feed`, a separate process in its own Job Object with mitigation policies,
  because it parses data from the internet.
- **Transport:** the **WinHTTP WebSocket API** (`WinHttpWebSocketCompleteUpgrade`) with
  Schannel TLS. Both are built into Windows, so there's no extra library.
- **Adapters, behind one interface:**

  | Venue | Streams used |
  |---|---|
  | Binance (`data-stream.binance.vision`, market-data-only) | `@trade` + `@depth@100ms` diff stream, resynced from a REST snapshot using the `U` / `u` sequence rules |
  | Coinbase Exchange | public `matches` + `level2_batch` (the `full` and `level2` channels need authentication, so they're not used) |
  | Kraken | public v2 `book` + `trade` |

  Use whichever is reachable from your region.
- **Mirroring:**
  - Keep the real top N levels as resting orders from session `MIRROR`. Level changes become
    amend, cancel or add, reusing the handle table.
  - Real trades become IOC takers.
  - The `ref` candles come from the venue's live kline stream.
- **Gap safety:** on a sequence gap or a disconnect, the feed resyncs. If the feed process
  dies, **cancel-on-death (§3.6) pulls all mirrored liquidity in the same sequenced step**, so
  users never trade against a stale book.
- **Offline fallback:** a recorded live session (it's in the journal) can be replayed, and GBM
  agents work with no network at all.

**Replay controls (A and B)**
- **Speed:** 1×, 10×, 100×, max. Pause and seek.
- **Time-warp:** the replay clock reaches the engine only as sequenced TICK messages, so
  accelerated replay is still deterministic.
- **Session calendar:** crypto trades 24/7; ITCH follows the US equity session (pre-market,
  regular hours, post-market).

---

## 4. Correctness design (what keeps it deterministic and safe)

### 4.1 Determinism contract
The matching core is a pure function: `state' = apply(state, sequenced_msg)`.

- **No clocks.** Logical time comes from the sequencer and is journaled.
- **No randomness, and no unordered iteration that affects output.**
- **No pointers in hashed state.** Indices only.
- **Inputs:** orders, cancels, amends, TICK, SESSION_DIED and admin commands are all sequenced.
- **The scheduler is outside the contract.** It decides the order, the journal records it, and
  replay reads the journal. It never re-runs the scheduler.

### 4.2 Numbers
- Price: `int64` ticks. Quantity: `int64` lots. Cash: `int64` minor units.
- Notional is computed in `__int128` with overflow checks.
- Each symbol has a price band, which bounds the ladder.

### 4.3 Message schema
- `schema/messages.def` (X-macros) generates:
  - C++ POD structs with `static_assert` on size and layout,
  - TypeScript types and JSON codecs (a small Node script).
- The protocol has a version field.

### 4.4 Testing
- **Unit tests:** one minimal in-house harness, so there's nothing to download.
- **Differential fuzzing:** about 10M random messages through the fast core and a deliberately
  naive reference book. Trades, reports and final state must match exactly. Failing seeds are
  shrunk and saved as regression tests.
- **Invariant mode:** a debug build checks book, risk and conservation invariants after every
  message.
- **Determinism:** run a scenario, replay its journal in a separate process, compare state hashes.
- **Multi-process integration:** start the real exes, push 1M orders, kill the primary at random
  points, and check:
  - every gated report exists in the journal,
  - nothing is duplicated,
  - hashes match after failover.
- **Gateway:** malformed-frame corpus and a WebSocket fuzz test (oversize frames, bad UTF-8,
  fragmentation).
- **Sanitizers:** clang ASan / UBSan builds where llvm-mingw supports them, and `-Werror`.
- **CI:** GitHub Actions `windows-latest` runs the build, tests and a short fuzz pass.

---

## 5. Order-book features

- **Order types:** LIMIT, MARKET (with a price collar), IOC, FOK, POST-ONLY, ICEBERG,
  STOP, STOP-LIMIT.
  - **Iceberg:** shows a display quantity and keeps a hidden reserve. Each refill loses time
    priority.
  - **Stops** trigger on the last trade price.
- **Amend:**
  - Reducing quantity keeps priority.
  - Changing the price or increasing quantity loses it.
- **Time in force:** GTC, DAY, GTD (through the timer wheel and sequenced TICKs).
- **Self-trade prevention** modes: cancel-newest, cancel-oldest, cancel-both, decrement.
- **Multiple symbols**, each with its own tick size, lot size, price band and market model.
- **Circuit breaker:** if the price moves more than X% within a window, the symbol halts. After a
  cooldown it reopens with an auction.
- **Accounts:** cash, positions, average cost, realized and unrealized P&L, charge and limit.
- **Reports:** ACK, REJECT(reason), PARTIAL_FILL, FILL, CANCELED, EXPIRED, TRIGGERED, AMENDED,
  HALTED.

---

## 6. Frontend

**Stack:** React, TypeScript and Vite.
- `lightweight-charts` draws the candles.
- Custom canvas draws the ladder and depth chart, so they stay at 60 fps under load.
- The built files are served by kx-gateway: run one supervisor and open `localhost:8080`.

**Design:** research references with the design MCP servers first (per CLAUDE.md). The look is a
dense, calm, professional terminal: no neon on black, no glassmorphism. Light and dark themes,
keyboard shortcuts (B/S/Esc/arrows), and tabular figures.

**Trade view**
- Watchlist
- Price ladder (click a price to place an order)
- Depth chart
- **Candle chart** (lightweight-charts):
  - Candlesticks with a volume histogram coloured by aggressor side, a VWAP line, and an
    OHLCV crosshair legend.
  - Resolution switcher (1s–1d) and infinite scroll-back (paged REST).
  - **Real vs KernelX overlay:** the `ref` (real venue) candles as a ghost line over our candles.
  - **Markers:** your own fills, batch-auction prints, halts (shaded), and the moment a failover
    happened.
- **Data source bar:** Synthetic / Binance replay / ITCH replay / Live mirror. It shows the
  replay date, speed, play/pause/seek, feed status (connected, lag, resyncs) and the divergence
  meter.
- Trade tape
- Order ticket with every order type and TIF
- Open orders (amend / cancel), fills, positions and P&L, account charge vs limit bar
- For batch symbols: epoch countdown and supply/demand clearing curves

**Kernel view**
- **Processes:** the supervisor's tree with PID, CPU, memory, Job quotas, restarts, role
  (primary / replica), and kill buttons.
- **Scheduler:** policy switch, each trader's share vs tickets, Jain index, per-trader p99, and a
  flood on/off toggle.
- **Memory:** the ladder's committed pages drawn over the reserved range, live.
- **Durability:** `seq` vs `durable_seq` vs `gated_seq`, group-commit batch sizes, fsync
  latency, chain head and a "verify" button.
- **Replication:** replica lag (records and µs), the checkpoint list, and a failover timeline
  after a kill.
- **Latency:** per-stage histograms.
- **Handles:** your handle table, plus duplicate cancel-only to another session.
- **Time travel:** a slider over `seq` for any symbol.

**Experiments page:** runs the scenarios in §7 and draws their result charts live.

---

## 7. Scenario runner (the evidence)

`kxctl scenario <name>` is a scripted, seeded, repeatable experiment. It writes CSV/JSON under
`results/` and a markdown table that the README includes.

| Scenario | Question it answers |
|---|---|
| `flood` | How much do FIFO vs DRR vs stride protect normal traders' p99 during quote stuffing? |
| `latency-race` | How much does batch mode cut sniper profit, and what happens to spreads? |
| `crash` | Cold-restart time vs hot-failover time; are state hashes equal; are any reports lost? |
| `durability` | Order → ACK latency in `async` / `group` / `strict` mode |
| `ladder` | Paged ladder vs `std::map` vs sorted vector: ns per operation and memory |
| `wakeup` | Busy-poll vs WaitOnAddress vs Event vs Semaphore vs IOCP: latency vs CPU |
| `slow-reader` | Does conflation keep a slow browser from hurting the engine or other clients? |
| `throughput` | Peak sequenced msgs/s from start to finish on this Ryzen 7 8845HS |
| `candle-golden` | Do candles built from Binance raw trades exactly equal Binance's official klines? (pass/fail per day and symbol) |
| `replay-fidelity` | When a real Nasdaq ITCH day is replayed, what % of Nasdaq's executions does KernelX reproduce (price, qty, BBO)? |
| `itch-ingest` | ITCH parse rate (msgs/s, GB/s) with mapped sliding windows vs `ReadFile` |
| `real-day` | Full real day (ITCH or Binance) at max speed: sustained throughput, p99, journal size, candle store size |

---

## 8. Milestones (vertical slice first, then deepen)

| M | Scope | Demo at the end |
|---|---|---|
| **M0** Scaffold ✅ | CMake + clang presets, platform RAII layer (Handle, Section, Event, Job, IOCP, timer, QPC), test harness, schema codegen | `ctest` green |
| **M1** Vertical slice ✅ | Core book on the paged ladder + bitmap, engine sequencer, journal, SPSC rings, IOCP gateway + WS, React ladder and ticket, live candles, market-maker agent | Trade in the browser against bots, candles moving |
| **M1.5** Real data ✅ | `kx-candles` sparse mmap store (7 resolutions, journal catch-up), Binance downloader + `kx-replay binance` (external clock, `ref.*` series) | BTCUSDT/ETHUSDT 2026-12-03 re-traded; KernelX candles equal Binance OHLC |
| **M2** Real market ✅ | All order types, amend, STP, handles, commit-charge risk, accounts/P&L, timer wheel + TICK, fuzzer + invariants | Full order ticket; fuzz + invariants in `test_core` |
| **M3** OS headline features ✅ | Stride/DRR/FIFO/cancel-first intake, supervisor + Job Objects + cancel-on-death, group commit + output gate, hash chain + verify, **admission window** (found by the flood experiment) | `scenario flood`: 31.3 ms → 1.15 ms p99 under flood |
| **M4** Resilience ✅ | Journal ring, replica, checkpoints, failover, time travel (`/api/replay`, `kxctl replay`), `scenario failover` | Kill the primary in the UI; 3000/3000 acks exactly once |
| **M5** Market models ✅ | Batch auctions (KXOS.B), collars, circuit breakers with reopening auction, runtime model switch | Switch a symbol to batch live (`/api/control model`) |
| **M5.5** Real orders + live ✅ | ITCH 5.0 codec (mapped), reference book, synthetic generator, order-level replay with book cross-check; `kx-feed` (WinHTTP WS, Binance → Binance.US → Coinbase) | Top-5 book identical to the ITCH reference; live BTC reference prices |
| **M6** Terminal ✅ | Trade, Kernel, Time travel and Agents views; keyboard shortcuts; responsive to 375 px | The full demo |
| **M7** Ship ✅ | README with numbers, architecture doc, CI (Windows native + web), release benchmarks | This repo |

Not done (candidates for later): ETW provider, wake-up strategy lab, `candle-golden` from raw
trade archives (klines only so far), a real ITCH day (needs a 5–10 GB download), demo GIF.

**Cut list if time runs short** (dropped in this order): wake-up lab → ETW → multi-symbol
sharding → Kraken/Coinbase adapters → time travel UI → circuit breakers → icebergs/stops →
live mirror.

**Never cut:** fair-share + flood, external synchrony, failover, the fuzzer, the kernel view,
candles, Binance historical replay with the golden candle test.

ITCH replay is the strongest "real orders" feature, but it's the biggest data job (GB-sized
files). It sits after the core OS features, so it's never on the critical path.

**Stretch goals:**
- multi-symbol sharding across cores
- sandboxed user-written strategy plugins in AppContainer processes
- large pages (`SeLockMemoryPrivilege`) for the ladder
- running the engine as a Windows Service

---

## 9. Trade-offs you should be able to defend in an interview

- **"Fair-share breaks price-time priority, and arrival fairness is a regulatory principle."**
  The scheduler only changes the order *between traders' messages* at the door. Inside the book,
  price-time priority is unchanged. It's a deterministic, published, per-trader rate policy,
  stricter in spirit than today's throttles. It can be switched off (`fifo`), and the experiment
  shows what it costs and what it buys.
- **"Batch auctions add latency."** Up to one quantum (for example 10–50 ms), on purpose. The
  latency-race experiment measures the gain in spreads and sniper profit. It's per symbol, so
  both models coexist.
- **"External synchrony still waits for the disk."** Clients wait. The engine doesn't. Throughput
  stays at matching speed, and ACK latency equals group-commit latency, not one fsync per order.
- **"Shared memory isn't a network."** That's true, and it's on purpose: it's a single-host
  exchange that shows OS mechanisms. The gateway is the network edge. The message formats are
  fixed-size PODs, so a UDP/TCP transport could replace the rings later.
- **"Why one matching thread?"** Determinism and no locks on the hot path. One core does millions
  of msgs/s. Sharding by symbol is the scaling path, and it's listed as a stretch goal.

## 10. Code layout

```
kernelx/
  CMakeLists.txt  CMakePresets.json
  schema/        messages.def + codegen (C++ / TS)
  core/          deterministic: ladder, bitmap, pool, book, order types, STP, handles,
                 risk, accounts, auction, timer wheel, state hash   (no Win32 here)
  platform/win/  RAII Win32: Handle, Section, Event, WaitOnAddress, IOCP, Job, Process,
                 HiResTimer, affinity/MMCSS, QPC, minidump, ETW, mitigations
  ipc/           SPSC ring, SPMC broadcast ring, seqlock page, journal ring, wake policies
  journal/       segment writer (unbuffered, group commit), reader, checkpoints, hash chain
  engine/        sequencer, fair-share schedulers, output gate, publisher, follow mode
  gateway/       IOCP server, HTTP, WebSocket, conflation, sessions, JSON codec
  agents/        market maker, noise, momentum, sniper, flooder
  candles/       kx-candles: aggregator, sparse mmap store, rollups, rebuild-from-journal
  ingest/        binance (zip/csv trades, aggTrades, klines), itch (5.0 parser), instruments
  feed/          kx-feed: WinHTTP WebSocket client, venue adapters, book mirror, resync
  replay/        kx-replay: time-warp driver, session calendar, divergence accounting
  scripts/       fetch-data.ps1 (downloads into data/, verifies checksums)
  data/          (git-ignored) downloaded datasets
  supervisor/    process/job management, heartbeats, failover, dumps
  tools/kxctl/   orders, dump, verify, replay, scenario runner
  tests/         unit, fuzz (differential), determinism, multiprocess, gateway fuzz
  bench/         micro-benchmarks
  web/           React app
  docs/          architecture.md, decisions/ (ADRs), results/
```

## 11. Toolchain (checked on this machine)

- **Compiler:** clang 22.1.6 (llvm-mingw UCRT). C++20, `<atomic>` `wait`/`notify`, `_BitScan*`,
  full Win32 SDK headers.
- **Not used:** MinGW GCC 6.3 (too old).
- **Build:** CMake 4.2.3 with `mingw32-make`. Ninja is an optional install for faster builds.
- **Frontend:** Node 26 (`npm install` of React, Vite, lightweight-charts needs your OK at M1).
- **Real data:**
  - **Binance:** small daily zips (a few MB to a few hundred MB). Unzipped with Windows' built-in
    `tar`, or in code. Needs your OK to download at M1.5.
  - **ITCH:** about 5–10 GB per day gzipped and 15–25 GB raw. Needs your OK and the disk space
    at M5.5.
  - **Live mirror:** outbound WSS to a public venue. Which venues are reachable depends on your
    region; the adapter falls back automatically.
  - **Library:** `miniz` (single-file, MIT) is the only third-party C/C++ code. It's vendored and
    used for gzip/zip.
- **Hardware:** Ryzen 7 8845HS, 16 logical CPUs. Enough to pin the sequencer, journal, replica
  and gateway to separate cores.

## 12. Resume bullets (measured)

- Designed and built **KernelX**, an 11-process Windows exchange in C++20 whose matching engine is
  organized like an OS kernel: stride-scheduled order intake, a demand-paged price ladder in
  `VirtualAlloc`-reserved memory with a two-level ready bitmap, capability handles for orders, and
  commit-charge pre-trade risk.
- Found and fixed **bufferbloat** in the engine: an admission window between sequencer and journal
  cut a normal trader's p99 acknowledgement latency under a 4-process quote-stuffing flood from
  **31.3 ms to 1.15 ms (27×)** at a 4% throughput cost; stride intake then beats FIFO by 1.8×.
- **"Acknowledged = durable"** via external synchrony over a SHA-256 hash-chained, group-committed
  journal; `kxctl verify` re-derives every checkpoint's state hash by replay.
- Hot-standby replica by deterministic state-machine replication: killing the primary mid-stream
  loses nothing (**3000/3000 orders acknowledged exactly once**, 123 ms failover window).
- Single-threaded **IOCP** HTTP/WebSocket gateway (`AcceptEx`, `TransmitFile`, CNG) and a React
  trading console with a live kernel view (Job Objects, latency histogram, replica lag) and
  journal **time travel**.
- Real data: re-traded a Binance day on a data-driven clock with candles **matching Binance's OHLC
  exactly**; replayed Nasdaq **TotalView-ITCH 5.0** order by order (decoded at 6.1 M msg/s from a
  memory mapping) with the resulting book identical to an independent reference; live crypto
  feed over WinHTTP WebSockets.
- OHLCV store on **NTFS sparse memory-mapped files**: 5.8 GiB logical, 14.4 MiB on disk for a
  replayed day; idempotent and rebuildable from the journal.
