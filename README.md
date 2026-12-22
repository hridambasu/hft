# hft

[![CI](https://github.com/hridambasu/hft/actions/workflows/ci.yml/badge.svg)](https://github.com/hridambasu/hft/actions/workflows/ci.yml)
[![License: MIT](https://img.shields.io/badge/license-MIT-blue.svg)](LICENSE)

A complete high-frequency trading system in C++20: a matching engine, an ITCH
market data feed with loss recovery, binary order entry, pre-trade risk, five
strategies, a deterministic backtester, and live exchange and trader processes
that talk over UDP multicast and TCP.

Backtest and live trading run the same engine on the same bytes. The only
runtime dependency is a C++20 compiler's standard library on Linux.

If you are preparing for low-latency C++ interviews, start with the
[interview guide](docs/INTERVIEW_GUIDE.md). It maps the usual questions to the
code that answers them.

## What is in it

| Area | Contents |
|---|---|
| **Core** | SPSC and MPMC lock-free queues, seqlock, object pool, open-addressing hash map, hierarchical bitmap, latency histogram, deferred-formatting logger |
| **Book and matching** | Full-depth order book with O(1) add and cancel; limit, market, IOC, FOK and post-only orders; replace; self-trade prevention |
| **Market data** | ITCH 5.0 message layouts, MoldUDP64 framing, A/B line arbitration, gap detection, retransmission, capture and replay |
| **Order entry** | Length-prefixed binary protocol over TCP, zero-copy FIX 4.4 parser, FIX drop copy, cancel on disconnect |
| **Risk** | Size, notional, position, price collar, open order and rate limits; loss-triggered kill switch; stale-data pause |
| **Strategies** | Avellaneda-Stoikov market making, order-flow prediction, Kalman-filter pairs, cross-venue latency arbitrage, TWAP execution |
| **Simulation** | Event-driven backtester with latency and queue position, Hawkes order flow, metaorders, markouts |

```mermaid
flowchart LR
  subgraph Exchange
    ME[Matching engine] --> PUB[ITCH / MoldUDP64 publisher]
    FLOW[Simulated order flow] --> ME
    OE[Order entry server] --> ME
  end
  subgraph Trader
    ARB[A/B arbitration<br/>gap recovery] -->|SPSC queue| BB[Book builder]
    BB --> ST[Strategy]
    ST --> RISK[Risk checks]
    RISK --> GW[Order gateway]
  end
  PUB -->|UDP line A| ARB
  PUB -->|UDP line B| ARB
  ARB -.->|retransmit request| PUB
  GW -->|TCP| OE
  OE -->|execution reports| BB
```

## Build and run

Needs Linux, CMake 3.20+ and GCC 13+ or Clang 18+ (the versions it is tested
with). GoogleTest is downloaded if it is not installed.

```bash
cmake -S . -B build
cmake --build build -j
ctest --test-dir build
```

**Backtest** all five strategies, or one in detail:

```bash
./build/hft_backtest --seeds 20
./build/hft_backtest --strategy market_maker --minutes 60 --csv equity.csv
```

**Trade live** against a local exchange that drops 2% of packets on each line:

```bash
./build/hft_exchange --drop 0.02 --record session.itch      # terminal 1
./build/hft_trader --strategy market_maker --seconds 30     # terminal 2
./build/hft_replay --file session.itch                      # afterwards
```

If multicast is unavailable, pass unicast addresses to both sides, e.g.
`--feed-a 127.0.0.1:30001 --feed-b 127.0.0.1:30002`. Every program has `--help`.

**Benchmark** the hot path with `./build/hft_bench`.

## Performance

Nanoseconds, median of five runs of `hft_bench` on a shared 2-vCPU cloud VM (Intel
Xeon, 2.3 GHz, GCC 13, no core isolation). Tuned bare metal should have much
shorter tails.

| Operation | mean | p50 | p99 | p99.9 |
|---|---:|---:|---:|---:|
| Matching engine, mixed add/cancel/take | 38 | 44 | 227 | 471 |
| Same flow on `std::map` + `std::list` | 86 | 83 | 335 | 719 |
| ITCH decode + book update, per message | 59 | 93 | 399 | 503 |
| Market data packet to strategy decision | 159 | 113 | 479 | 1,311 |
| Market data packet to encoded order | 357 | 243 | 1,919 | 2,431 |
| Pre-trade risk check | 4 | 7 | 11 | 13 |
| FIX 4.4 new order, parse and validate | 155 | 151 | 183 | 263 |
| SPSC queue, per item across two threads | 7 | | | |

Percentiles time each call on its own, while the mean comes from an untimed loop
for all but the two packet rows. That is why a mean can sit below its p50.

These figures are in-process. Over real loopback sockets on the same VM, with the
exchange and the trader's threads competing for two cores, a 40-second session measured
a median of 29 µs from packet receipt to order on the socket. With only 51 orders in
that sample the tail is not meaningful, though the slowest took about 400 µs.
Kernel networking and scheduling account for nearly all of it.

## Strategy results

Twenty one-hour simulations per strategy at 10 µs one-way latency, after fees.
Parameters were chosen on seeds 1 to 8. These are seeds 101 to 120.

| Strategy | Mean P&L | s.e. | Winning runs | Fills | Maker | 1 s markout (ticks) |
|---|---:|---:|---:|---:|---:|---:|
| Market maker | $2,252 | 22 | 20/20 | 7,459 | 100% | +0.14 |
| Order flow | $730 | 79 | 20/20 | 1,207 | 0% | -0.83 |
| Pairs | $303 | 19 | 20/20 | 278 | 0% | -0.89 |
| Latency arbitrage | $243 | 12 | 20/20 | 375 | 0% | +0.71 |

TWAP is an execution algorithm, so it is judged on cost: it bought 20,000 shares
at 0.22 basis points better than the time-weighted mid.

![Equity curves](docs/img/equity.svg)

> **These numbers are not evidence of a real edge.** The market is synthetic and
> contains the very effects the strategies look for: a mean-reverting pair,
> autocorrelated order flow and a slow venue. The results show that the system
> works end to end and that each strategy finds the structure it was built for.
> Real markets are far less generous.

The simulator is useful for studying mechanics. Latency arbitrage is the clearest
case: in this market it breaks even at a one-way latency between 50 and 100 µs,
and beyond that it only reaches quotes nobody else wanted.

![Latency sweep](docs/img/latency.svg)

## How it is tested

- **Differential fuzzing.** 240,000 random operations go through the engine and
  an independent `std::map` implementation. Every execution report must match,
  and the book rebuilt from the public feed must equal the exchange's own.
- **Protocol tests.** Lossy and reordered feeds, truncated and random packets,
  arbitrary TCP segmentation, and single-bit corruption of FIX messages.
- **End-to-end session.** A real exchange and trader over sockets with 5% loss on
  each line, a late join, a clean shutdown, and a replay of the capture.
- **Sanitizers.** AddressSanitizer, UndefinedBehaviorSanitizer and ThreadSanitizer.
- **Determinism.** One seed gives one result, bit for bit.

## Documentation

- [Interview guide](docs/INTERVIEW_GUIDE.md): questions, answers and where to look
- [Architecture](docs/ARCHITECTURE.md): data flow, threading, protocols, failure handling
- [Strategies](docs/STRATEGIES.md): the maths, the parameters and the market model

## Limitations

- For learning and research. It does not connect to any real venue.
- The ITCH decoder follows the published 5.0 layouts but has only been run on
  this project's own feed, not on a Nasdaq capture.
- Prices are whole cents, in a fixed band of 32,768 ticks.
- Late joiners rebuild state from sequence 1. A real venue would offer snapshots.
- Networking uses the kernel stack. There is no kernel bypass or hardware timestamping.
- The FIX code covers parsing, building and drop copies, not a session layer.
- The exchange supports replace, but the bundled strategies use cancel and new.

## License

[MIT](LICENSE)
