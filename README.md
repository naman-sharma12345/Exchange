# Exchange

**A working stock exchange for one computer, built the way an operating system is built.**

Exchange is a multi-process exchange written in C++20 for Windows. You can trade on it from a
browser. It runs a real limit order book with real order types, accounts, risk checks, market
data and candles. It is fed by real market data: a recorded Binance day, Nasdaq's order-by-order
ITCH format, or a live crypto stream.

What makes it different is how it is put together. Every part of the exchange is an
operating-system mechanism, and every one does a real job:

- The engine **schedules** traders the way a kernel schedules processes.
- The price ladder is **virtual memory**, paged in on demand.
- Orders are **handles**, like file handles.
- The trade log is a **write-ahead journal** with a hash chain.
- A **standby process** takes over when the engine is killed.
- A **supervisor** runs everything inside Windows Job Objects.

Each of these choices is measured with a repeatable experiment (see [Results](#results)).

> Internally the processes and tools keep the `kx` prefix (`kx-engine`, `kxctl`, ...) from the
> project's working name, KernelX.

![Trade view](docs/img/trade.png)

---

## Contents

- [What it is](#what-it-is)
- [What it can do](#what-it-can-do)
- [How it differs from a traditional order book](#how-it-differs-from-a-traditional-order-book)
- [How it differs from a traditional stock market](#how-it-differs-from-a-traditional-stock-market)
- [Is it better?](#is-it-better)
- [Results](#results)
- [Quick start](#quick-start)
- [The console](#the-console)
- [Repository layout](#repository-layout)
- [Data sources](#data-sources)

---

## What it is

An exchange has one core job: take orders from many traders, decide fairly who trades with whom
and at what price, and tell everyone what happened. Behind that are hard questions:

- What does "fair" mean when thousands of messages arrive at once?
- How do you prove afterwards that nothing was changed?
- What happens when the matching computer dies mid-trade?

Real exchanges answer these with custom hardware, network cards and large teams. Exchange answers
them with the ideas operating systems have used for decades (scheduling, paging, journaling,
replication, process isolation) and real Windows kernel primitives. It runs as about 11
cooperating processes on one machine:

| Process | Role |
|---|---|
| `kx-engine` (primary) | The sequencer and matching engine: orders the input, matches it, journals it |
| `kx-engine` (replica) | A hot standby that replays the same journal and takes over if the primary dies |
| `kx-gateway` | The HTTP + WebSocket server behind the web console and the REST API |
| `kx-candles` | Builds OHLCV candles at 7 resolutions into sparse memory-mapped files |
| `kx-agent` × 6 | Trading bots: market makers, noise traders, momentum, a latency "sniper" |
| `kx-feed` / `kx-replay` | Bring in real market data (live crypto, recorded Binance days, Nasdaq ITCH) |
| `kx-supervisor` | The "init system": starts everything, applies limits, restarts what crashes |
| `kxctl` | Command-line control: status, kill, verify, replay, benchmarks, experiments |

The full design is in [docs/architecture.md](docs/architecture.md).

## What it can do

**Trading**
- Five instruments: BTCUSDT and ETHUSDT (crypto, real reference prices), KXOS (continuous
  trading), KXOS.B (the same market run as **frequent batch auctions** every 100 ms) and NQSYN
  (a Nasdaq-style book replayed from ITCH data).
- **Order types:** limit, market, stop, stop-limit.
- **Time in force:** GTC, Day, IOC, FOK.
- **Order options:** post-only, iceberg (hidden size), and in-place amends that keep queue
  priority when size goes down.
- Self-trade prevention, price collars around a reference price, and circuit breakers that halt a
  symbol after a sharp move and reopen it with an auction.
- **Pre-trade risk:** cash or inventory is reserved the moment an order is accepted, so an
  account can never trade money it does not have.
- Accounts, positions, realized P&L and fees. Trades settle instantly in the engine's ledger.
- **Cancel-on-disconnect:** if a trader's process dies, the kernel notifies the engine and all its
  orders are pulled.

**Reliability and audit**
- Every input is written to a **hash-chained journal** (SHA-256, like a blockchain without the
  mining) before anyone is told it happened. `kxctl verify` re-checks the whole chain and
  re-derives every checkpoint.
- **Hot-standby failover:** kill the engine mid-stream and the replica takes over in about
  120 ms. In the test run, every order was acknowledged exactly once.
- **Time travel:** rebuild the entire exchange as it was at any past sequence number and compare
  it with now.
- Supervised processes with memory and CPU limits, automatic restart, crash dumps and clean
  shutdown.

**Real data**
- Re-trades a real Binance day so that the exchange's own candles match Binance's official OHLC
  exactly.
- Replays Nasdaq TotalView-ITCH 5.0 order by order. After 200,000 messages, the top-5 book matches
  an independent reference book exactly.
- Live mode follows Binance or Coinbase in real time over WebSockets.

**Console** (React + TypeScript): candles with a real-market overlay, depth ladder, tape, order
ticket, account. A Kernel view shows the processes, Job Objects, latency histogram, journal and
client rings live. You can kill the primary engine from the browser and watch the failover.

![Kernel view](docs/img/kernel.png)

## How it differs from a traditional order book

A traditional limit order book, the kind every exchange runs, is a price-time priority queue.
The best price trades first; at the same price, whoever arrived first trades first. Exchange keeps
that rule exactly inside the book. What changes is everything around it.

| | Traditional order book | Exchange |
|---|---|---|
| **Who gets in first** | Strict arrival order. The fastest connection always wins, which drives the latency arms race (co-location, microwave links, FPGAs). | Each trader has their own input queue, and a **fair-share scheduler** (stride or deficit round-robin, as in OS CPU scheduling) decides whose message enters next. Inside the book, price-time priority is unchanged. |
| **Under a message flood** | Quote stuffing can delay everyone behind the flooder. | Measured: with 4 flooding processes, a normal trader's p99 acknowledgement time falls from 31.3 ms to 1.15 ms (27× better) once the admission window and stride scheduling are on. |
| **Order identity** | An order ID is just a number. Anyone who knows it may try to cancel it. | Orders are **capability handles** (index + generation, like OS handles). They can be shared or revoked, and a stale handle can never hit a reused slot. |
| **Memory for prices** | Usually a tree or hash map of price levels. | A **demand-paged ladder**: about a million price levels reserved in virtual memory, physical pages committed only when touched, best price found in O(1) with a two-level bitmap. |
| **Matching style** | Continuous matching. | Continuous *or* **frequent batch auctions** (one uniform price every 100 ms), switchable per symbol at runtime. |
| **Proof of history** | Internal logs, trusted because the operator says so. | A **hash chain** anyone can re-verify, plus deterministic replay: the same journal always rebuilds the same state, down to the state hash. |
| **Crash recovery** | Proprietary failover, often with a manual step. | The replica replays the same journal in real time and promotes itself when the primary's process handle signals. Clients resend; duplicates are dropped by ID. |

Several of these ideas exist in some real venues: IEX's 350 µs speed bump, periodic auctions on
some European venues, cancel-on-disconnect at most futures exchanges. Exchange puts them into one
system as OS mechanisms, where each can be switched on and measured.

## How it differs from a traditional stock market

A stock market is much more than its order book. Here is what a real market has, and what
Exchange does instead.

| | Traditional stock market (e.g. NYSE, Nasdaq, NSE) | Exchange |
|---|---|---|
| **Access** | Through a licensed broker, who passes orders to the exchange. | Any process or browser connects directly with an account. |
| **Settlement** | Trades are cleared by a clearing house and settle later (T+1 in the US and India): shares and cash move a day after the trade. | Settlement is **instant**: cash and positions move atomically in the engine's ledger at the moment of the fill. Risk is reserved up front, so there is no counterparty risk to clear. |
| **Venues** | Many competing venues linked by rules (e.g. the US NBBO), plus dark pools. | One venue, one book per symbol. |
| **Trading hours** | Fixed sessions with opening and closing auctions. | Runs 24/7, like crypto. Auctions are used for batch symbols and to reopen after a halt. |
| **Market makers** | Registered firms with obligations and rebates. | Bot processes (`kx-agent`) quote the market, each isolated in a Job Object with CPU and memory limits. |
| **Halts** | Exchange-wide circuit breakers and per-stock price bands (e.g. US LULD). | Per-symbol circuit breakers and price collars, then reopening with an auction. |
| **Regulation and money** | Regulated (SEC, SEBI, ...), real money, real securities, surveillance teams. | Simulated cash and assets. No regulator, no real money. |
| **Scale** | Thousands of symbols, millions of messages per second across data centres. | 5 symbols on one Windows PC: about 0.8 M msgs/s in the matching core, about 600k msgs/s end to end. |

## Is it better?

**In some specific ways, yes, and the claims are measured, not asserted:**

- **Fairer under load.** In the flood experiment, fair-share intake plus an admission window cut a
  normal trader's tail latency **27×** for a throughput cost of about 4%. On a plain FIFO
  exchange, a flood degrades everyone.
- **Verifiable.** Anyone with the journal can check that history was not altered and rebuild
  every state the exchange ever had. Most real venues cannot offer this to their participants.
- **Simpler to recover.** Failover needs no state transfer, because the core is a pure function
  of the journal. The replica is already in the same state.
- **Simpler settlement.** Instant, pre-funded settlement removes the clearing step and the
  counterparty risk that a T+1 market has to manage.

**In other ways, no, and it is not meant to replace a real exchange:**

- **Speed and scale.** Production exchanges match in single-digit microseconds on specialised
  hardware across data centres. Exchange runs on one Windows machine.
- **Single host.** The standby protects against the engine process dying, not against the
  machine dying. Real venues replicate across sites.
- **No real money or regulation.** Brokers, clearing, custody, surveillance and legal rules make
  real markets trustworthy, and none of them are here.
- **Fair-share intake is a policy choice.** It gives each trader an equal share of the engine
  rather than rewarding the fastest. That is fairer to ordinary participants, but some argue that
  speed competition improves prices. Exchange lets you switch the policy and measure the effect
  rather than settle the debate.

In short, Exchange is a **research and teaching exchange**. It shows, with numbers, how
operating-system ideas can make an order book fairer, auditable and easy to recover. It is not a
faster or more complete stock market.

---

## Results

Ryzen 7 8845HS, Windows 11, release build.

| What | Result | Reproduce |
|---|---|---|
| **Bufferbloat fix: admission window** | Under a 4-process quote-stuffing flood, a normal trader's ack p99 drops from **31.3 ms → 1.15 ms (27×)**; throughput 651k → 627k msg/s | `kxctl scenario flood` |
| **Fair-share intake** | With the window on, stride scheduling beats FIFO intake by **1.8×** at p99 (2.1 ms → 1.15 ms) | `kxctl scenario flood` |
| **Hot-standby failover** | Primary killed mid-stream: **3000/3000 orders acknowledged exactly once**, 123 ms failover window | `kxctl scenario failover` |
| **Audit** | Hash chain intact; every checkpoint's state hash re-derived by replay (55.7k records in 234 ms) | `kxctl verify` |
| **Real-day fidelity (Binance)** | The exchange's own BTCUSDT 1h and ETHUSDT 4h candles match Binance's official OHLC exactly; 87,840 klines replayed in 12 s | `scripts/run.ps1 -Mode replay` |
| **Order-level fidelity (ITCH 5.0)** | After 200k ITCH messages replayed order by order, the top-5 book is **identical** to an independent reference book | `kx-replay itch` |
| ITCH decode | **6.1 M msg/s** from a read-only memory mapping | `kx-replay itch-stats` |
| Shared-memory ring | **24.9 M msg/s** (3.19 GB/s), 128-byte slots | `kxctl bench ipc` |
| Matching core | 0.79 M msg/s single thread; apply p50 **700 ns**, p99 2.3 µs | `kxctl bench core` |
| Candle store | A replayed day (7 resolutions) is 5.8 GiB logical but **14.4 MiB on disk** (NTFS sparse files) | `kxctl candles BTCUSDT` |

Raw outputs are in [docs/results/](docs/results). The flood experiment, in full:

```
intake             samples       ack p50       ack p99     ack p99.9       ack max   engine msg/s
baseline              3582       48.4 us      188.4 us      396.1 us      906.7 us           1479
fifo  no-window       4952    24818.3 us    31366.0 us    33167.2 us    34303.1 us         639875
stride no-window      4921    24935.7 us    31331.6 us    33041.8 us    34149.2 us         651342
fifo                  4373      938.7 us     2122.4 us     3676.6 us     5702.6 us         610340
drr                   3931      617.4 us     1142.2 us     1642.2 us     4940.5 us         617298
stride                3877      617.0 us     1150.9 us     1634.6 us     2145.1 us         627327
```

**What the flood experiment found.** The first run showed *no* difference between FIFO and
stride intake: every trader waited about 25 ms. The journal thread was the bottleneck, and the
sequencer kept admitting work into a 65k-record queue *behind* the scheduler. That is
bufferbloat: the queue formed where no policy could reach it. The fix is an admission window: the
sequencer may run at most N records ahead of the journal. The backlog then stays in each
trader's own queue, where the scheduler decides who gets the journal's capacity.

### Operating-system ideas, mapped to the exchange

| OS concept | Windows mechanism | In Exchange |
|---|---|---|
| CPU scheduling | stride / DRR / FIFO over per-process rings | fair-share order intake (price-time priority inside the book untouched) |
| Bufferbloat / admission control | bounded in-flight window | sequencer may run ≤ 256 records ahead of the journal |
| Virtual memory, demand paging | `VirtualAlloc` reserve/commit | price ladder: reserve 2^20 levels, commit pages on first touch |
| Capabilities, handle tables | index + generation handles | orders a session can share or revoke; stale handles can't hit reused slots |
| Commit charge | reserve at admission | pre-trade risk reserves cash or inventory when the order is accepted |
| Write-ahead log, fsync | group commit, `FILE_FLAG_WRITE_THROUGH` | hash-chained journal; acks released only once durable |
| State-machine replication | journal ring in shared memory | hot standby replays the same records, promotes itself on primary death |
| Process groups, rlimits | Job Objects (memory, CPU-rate caps), job IOCP | `kx-supervisor`: one job per group, restart with backoff |
| IPC | named sections, SPSC rings, `WaitOnAddress`, events | client rings with doorbells, seqlocked market-data pages, trade broadcast |
| Async I/O | I/O completion ports, `AcceptEx`, `TransmitFile` | single-threaded HTTP + WebSocket gateway |
| Memory-mapped and sparse files | `FSCTL_SET_SPARSE`, file views | candle store; zero-copy ITCH decoding |
| Timers | high-resolution waitable timers | batch-auction clearing, order expiry, replay pacing |
| Crash handling | minidumps, named-event graceful stop | every process writes a dump on crash; `kxctl stop-pid` stops anything cleanly |

## Quick start

Requirements: Windows 10/11 x64, [llvm-mingw](https://github.com/mstorsjo/llvm-mingw) clang on
`PATH`, CMake ≥ 3.25, `mingw32-make`, Node ≥ 18.

```powershell
cmake --preset release
cmake --build --preset release
ctest --preset release                     # 9 suites, 115 test cases
cd web; npm ci; npm run build; cd ..       # the console, served by the gateway
```

Run the exchange. Each mode starts `kx-supervisor`; Ctrl+C stops it in order.

```powershell
./scripts/run.ps1                 # demo: 2 engines, candles, gateway, 6 agents  -> http://127.0.0.1:8080
./scripts/run.ps1 -Mode live      # + live Binance/Coinbase feed for BTCUSDT, ETHUSDT
./scripts/run.ps1 -Mode replay    # a recorded Binance day at 30x + an ITCH session -> http://127.0.0.1:8081
```

Things to try:

```powershell
build\release\bin\kxctl.exe ps                     # processes, Job Objects, accounting
build\release\bin\kxctl.exe status                 # sequencer, latency, journal, replica, rings
build\release\bin\kxctl.exe kill engine            # watch the standby take over
build\release\bin\kxctl.exe verify                 # hash chain + replay every checkpoint
build\release\bin\kxctl.exe replay --to 20000      # the whole exchange as it was at seq 20000
build\release\bin\kxctl.exe scenario flood         # the fairness / bufferbloat experiment
build\release\bin\kxctl.exe scenario failover      # exactly-once acks across a primary kill
```

## The console

- **Trade:** candles from the exchange's own trades with the real market's candles overlaid,
  depth ladder (with batch-auction countdown and indicative price), tape, ticket, orders, fills.
- **Kernel:** supervised processes with live CPU, memory, handles and IO; Job Object limits;
  the engine's latency histogram, journal group commit, replica lag and client rings. Kill a
  process, a whole job, or the primary engine and watch the failover.
- **Time travel:** the journal as a timeline with checkpoints. Rebuild the exchange at any
  sequence number and compare it with the live book.
- **Agents:** the shared-memory scoreboard (positions, P&L, edge).

Keys `1`–`4` switch views. For development, run `npm run dev` in `web/` (it proxies to `:8080`).

## Repository layout

| Path | What |
|---|---|
| `schema/messages.def` | every wire and journal message; generates C++ structs and TypeScript types |
| `core/` | the deterministic exchange: paged ladder, matching, auctions, breakers, risk, ledger (no Win32) |
| `platform/` | RAII Win32: sections, events, `WaitOnAddress`, IOCP, Job Objects, processes, timers, crash dumps |
| `ipc/` | SPSC rings, seqlock, broadcast ring, client registry, market-data view |
| `journal/` | segment writer, group commit, hash chain, checkpoints |
| `engine/` | sequencer, intake schedulers, admission window, output gate, replica and failover |
| `market/` | sparse candle store, journal replayer, Binance klines, ITCH 5.0 codec and reference book |
| `gateway/` | IOCP HTTP/WebSocket server, REST + streaming API |
| `tools/` | `kx-supervisor`, `kx-agent`, `kx-candles`, `kx-replay`, `kx-feed`, `kxctl` |
| `web/` | React + TypeScript + Vite + lightweight-charts console |
| `deploy/` | supervisor manifests (live, replay) |
| `tests/` | in-house test harness with multi-process tests: core fuzzing, IPC, journal, failover, market data, gateway |

Design notes: [PLAN.md](PLAN.md). Architecture: [docs/architecture.md](docs/architecture.md).

## Data sources

- `scripts/fetch-binance.ps1` downloads small public kline archives from data.binance.vision and
  checks Binance's SHA-256 checksums (one day of 1-second BTCUSDT klines is about 3 MB).
- Real Nasdaq ITCH days are 5–10 GB, so they are not downloaded automatically.
  `kx-replay itch-synth` writes protocol-exact files from a simulated book, and the same decoder
  reads real files (`kx-replay itch --file <day>.itch`).
- `kx-feed` connects only to public market-data streams. It never places orders anywhere except
  on this exchange.

Market data belongs to its providers and is used here for research and education. Nothing in
this repository is financial advice or a real trading venue.
