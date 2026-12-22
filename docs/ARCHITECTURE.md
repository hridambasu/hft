# Architecture

## Layout

```
include/hft/
  core/       queues, seqlock, pool, hash map, bitmap, clock, histogram, logger, RNG
  book/       full-depth order book
  exchange/   matching engine, multi-symbol exchange and feed publisher
  md/         byte order, ITCH, MoldUDP64, book builder, capture files
  oe/         binary order entry, FIX
  trading/    risk, positions, order manager, trading engine
  strategy/   signals, execution helpers, the five strategies
  sim/        market model, backtester
  net/        sockets
apps/         hft_exchange, hft_trader, hft_backtest, hft_replay
```

The library is header-only. Nothing below `net/` does I/O or reads a clock: time
and bytes come in as arguments. That is what lets the same objects run in a test,
a backtest and a live process.

## One engine, two environments

`TradingEngine<Strategy, Gateway>` owns the books, orders, positions and risk.

| | Market data | Orders | Time |
|---|---|---|---|
| Live | MoldUDP64 over UDP | `OrderSession` over TCP | wall clock |
| Backtest | the same packets, from an event queue | a delayed event | simulated |

Both type parameters are resolved at compile time, so the path from packet to order
contains no virtual calls. A strategy name becomes a type once, at start-up, in
`with_strategy`.

## Live threading

```
md thread ── SPSC<MdMessage> ──> strategy thread ── SPSC<ExecReport> ──> main thread
                                       └────────── SeqLock<Snapshot> ───────┘
```

- **md thread** polls both feed lines and the retransmission socket, puts packets
  in order and forwards messages. Each queue slot is one cache line.
- **strategy thread** updates books, runs the strategy and risk, and owns the TCP
  session. Execution reports arrive on this thread too, so the engine needs no locks.
- **main thread** prints status from a seqlock and writes the FIX drop copy. It can
  stall without delaying the other two.

If the queue to the strategy fills up, the md thread waits. Dropping a message
would corrupt the book, whereas the kernel can buffer and anything it loses can
be requested again. The fill queue and the logger make the opposite choice: they
drop, because a trading thread must not wait for a disk.

The strategy runs once per packet, not once per message. One aggressive order can
produce several messages, and the book is only consistent after the last of them.

## Order book

```
price ──> level[price - min] ──> head ⇄ order ⇄ order ⇄ tail     (intrusive FIFO)
id ─────> FlatMap ─────────────────────^
best ───> cached index, refreshed from a 3-level bitmap
```

A dense array works because the price band is known and bounded. The price is
memory: 32,768 levels at 24 bytes on each side, about 1.5 MB per symbol, though only
the few cache lines near the touch are hot.

The awkward case for an array is finding the next best price after a level
empties. A linear scan is fast in a dense book and terrible after a gap. The
bitmap bounds it at a few count-zero instructions.

## Matching rules

- Price, then time. Trades happen at the resting order's price.
- A replace that only shrinks an order at the same price keeps its queue position.
  Any other replace goes to the back.
- Self-trade prevention cancels the resting order and lets the incoming one continue.
- Fill-or-kill checks available quantity first, excluding the sender's own orders,
  so a rejection leaves the book untouched.
- When a client disconnects, its orders are cancelled.

Order ids are `owner << 40 | token`. They are unique without a lookup, and a
client can cancel an order before its acknowledgement arrives. Ids never appear
on the public feed, which uses anonymous reference numbers.

## Feed recovery

Each packet carries the sequence number of its first message.

1. The first copy to arrive on either line is delivered. The other is discarded.
2. A packet from the future is parked, and a gap opens.
3. After 200 µs without the missing packet, a retransmission is requested, then
   again every 5 ms.
4. After 2 seconds the messages are declared lost and the kill switch trips. A
   book with a hole in it cannot be trusted.

Heartbeats carry the next sequence number, so losing the final packet before a
quiet period is noticed as well.

While catching up, messages are old by definition. The trader compares each
message's timestamp with the clock and pauses the strategy when data is more than
5 ms stale. Books and positions keep updating.

## Order state and risk

```
PendingNew ──accepted──> Live ──cancel sent──> PendingCancel ──canceled──> gone
     └── fills can arrive in any of these states ──┘
```

An order counts as exposure from the moment it is sent until the exchange confirms
it is gone. The position limit assumes every working order on one side fills.
Cancels are never checked or rate-limited, because reducing risk must always work.

The kill switch latches. It trips when P&L falls through the loss limit, when a
book disagrees with the feed, or when messages are lost for good.

## Backtester

A discrete-event simulation around the real matching engine. Strategy orders wait
in the same queues as simulated ones, so there is no assumed fill model. Each hop
has a base latency plus an exponential jitter, and messages on one channel never
overtake each other.

Events with equal timestamps run in the order they were scheduled, and the random
distributions are implemented here instead of taken from `<random>`, whose output
differs between standard libraries. Together these make a seeded run reproducible.
