# Interview guide

Common questions in low-latency C++ and trading-systems interviews, a short
answer to each, and where this repository implements it. Try each one yourself
before you read the code.

- [Data structures](#data-structures)
- [Concurrency](#concurrency)
- [Low-latency C++](#low-latency-c)
- [Networking and protocols](#networking-and-protocols)
- [Trading and risk](#trading-and-risk)
- [Quantitative](#quantitative)
- [System design](#system-design)
- [Exercises](#exercises)

## Data structures

**Design a limit order book.**
[`order_book.hpp`](../include/hft/book/order_book.hpp)
You need fast add, cancel by id, and best price. Use an array of price levels, a
doubly linked FIFO per level, and a hash map from id to order. Add and cancel are
O(1). *Follow-ups:* Why not `std::map`? Its nodes are scattered in memory and each
step down the tree can miss the cache. When is the map better? With a wide or
unbounded price range, or thousands of thinly traded symbols.

**How do you find the next best price once a level empties?**
[`level_bitmap.hpp`](../include/hft/core/level_bitmap.hpp)
Keep a bitmap of occupied levels with summary words above it. Three levels of 64-bit
words cover 262,144 prices, and a lookup needs only a few `countr_zero` or `countl_zero` calls.

**Why intrusive linked lists?**
The links live inside the order, so inserting allocates nothing, and once the hash
map has found an order it can be unlinked without a search.

**Implement a hash map for order ids.**
[`flat_map.hpp`](../include/hft/core/flat_map.hpp)
Open addressing with linear probing. The part that gets asked about is deletion:
tombstones slow every later probe, so shift entries back instead. Entry `i` may move
into the hole only if its home slot is not between the hole and `i`.

**Implement a memory pool.**
[`object_pool.hpp`](../include/hft/core/object_pool.hpp)
A preallocated array with a free list. LIFO reuse returns the most recently used
slot, which is probably still in cache. 32-bit indices halve the size of the links.

## Concurrency

**Write a lock-free single-producer single-consumer queue.**
[`spsc_queue.hpp`](../include/hft/core/spsc_queue.hpp)
The producer writes the slot, then store-releases the tail. The consumer
load-acquires the tail, then reads the slot. *Follow-ups:* Why is relaxed enough for
your own index? Only you write it. Why pad to 64 bytes? Otherwise the two indices
share a cache line and each write invalidates the other core's copy. Why cache the
other side's index? To avoid touching its line on every call.

**Extend it to many producers and consumers.**
[`mpmc_queue.hpp`](../include/hft/core/mpmc_queue.hpp)
Vyukov's bounded queue: a sequence number per slot, one CAS to claim a position.
It is lock-free in practice but not in the formal sense, because a thread that
stalls between claiming and publishing holds up the slot behind it.

**Share the latest value without blocking the writer.**
[`seqlock.hpp`](../include/hft/core/seqlock.hpp)
The writer makes a counter odd, writes, then makes it even. A reader retries if the
counter was odd or changed. *The trap:* copying a plain struct while it may be
written is a data race, and so undefined behaviour. Here the payload is stored in
atomic words.

**What do acquire and release guarantee?**
If an acquire load sees the value written by a release store, everything the writer
did before the store is visible after the load. On x86 both compile to plain moves,
so mistakes hide there and surface on ARM. Run ThreadSanitizer.

**When would you use a mutex?**
On any path that is not latency-critical. An uncontended lock costs tens of
nanoseconds. The danger is the thread that gets descheduled while holding it.

## Low-latency C++

**What do you avoid on the hot path?**
Allocation, system calls, locks, exceptions being thrown, unpredictable branches
and cold memory. In [`engine.hpp`](../include/hft/trading/engine.hpp) everything is
sized at construction.

**Virtual functions or templates?**
[`engine.hpp`](../include/hft/trading/engine.hpp),
[`registry.hpp`](../include/hft/strategy/registry.hpp)
A well-predicted virtual call is cheap. What it really costs is inlining. Templates
restore that, at the price of code size and compile time. Convert runtime
configuration into a type once, at start-up.

**How do you log from the hot path?**
[`async_logger.hpp`](../include/hft/core/async_logger.hpp)
Copy raw arguments and a pointer to the format literal into a queue, and format
them on another thread. When the queue is full, drop the record and count it.

**How do you measure latency?**
[`clock.hpp`](../include/hft/core/clock.hpp),
[`histogram.hpp`](../include/hft/core/histogram.hpp)
Use `rdtscp`, subtract the timer's own cost, and report percentiles. An average
hides the tail, and the tail is when the market is moving. *Follow-up:* What is
coordinated omission? If a stall also stops you from sending the next request, the
requests that would have waited never get recorded.

**How do you parse a packet safely?**
[`wire.hpp`](../include/hft/md/wire.hpp)
`memcpy` into an integer, then swap bytes. Casting the pointer breaks alignment and
aliasing rules, and the `memcpy` compiles to a single load anyway.

**Why not use `double` for prices?**
Most decimals have no exact binary representation, so equality fails and errors
build up. Use integer ticks.

## Networking and protocols

**UDP or TCP for market data?**
UDP multicast: one send reaches everyone, and one slow receiver cannot delay the
rest. Reliability is added with sequence numbers, a second line and retransmission.
Order entry uses TCP, where every byte matters and there is only one receiver.

**Handle two redundant feeds, with loss and reordering.**
[`mold.hpp`](../include/hft/md/mold.hpp)
Deliver the first copy of each sequence number, park packets that arrive early,
request what is missing, and drain the parked ones when the hole closes. *Edge
cases:* a packet that partly overlaps what you have, and a lost final packet with
nothing after it to reveal the gap.

**TCP gave me half a message.**
[`order_entry.hpp`](../include/hft/oe/order_entry.hpp)
TCP is a byte stream. Prefix each message with its length and buffer until a whole
one has arrived. Disable Nagle's algorithm with `TCP_NODELAY`.

**Write a FIX parser.**
[`fix.hpp`](../include/hft/oe/fix.hpp)
Read BodyLength, verify the checksum, then split on SOH into `string_view`s. The
views point into the input buffer, so its lifetime is your problem. Here, passing a
temporary string is a compile error.

## Trading and risk

**Walk through price-time priority.**
[`matching_engine.hpp`](../include/hft/exchange/matching_engine.hpp)
Best price first, then the earliest order at that price. Trades print at the
resting price. *Follow-ups:* What happens to priority on a replace? How does FOK
treat your own resting orders? What are the choices for self-trade prevention?

**You sent a cancel. Are you safe?**
[`order_manager.hpp`](../include/hft/trading/order_manager.hpp)
No. The order can still fill until the exchange confirms. Keep counting it as
exposure, always believe fills, and expect "unknown order" in reply to a cancel that
lost the race.

**Which pre-trade checks would you build?**
[`risk.hpp`](../include/hft/trading/risk.hpp)
Quantity, notional, worst-case position, price collar, open orders and message
rate, plus a kill switch that latches. Never block a cancel.

**Implement a rate limiter.**
A token bucket: store the token count and a timestamp, and refill lazily. O(1)
state, no timer.

**What is adverse selection?**
Passive orders fill most readily when the price is about to move against them.
Measure it with markouts, the mid move at fixed times after each fill.

## Quantitative

**How does a market maker handle inventory?**
[`market_maker.hpp`](../include/hft/strategy/market_maker.hpp)
Shift both quotes against the position, by an amount that grows with volatility.

**What is the microprice?**
`(bid × ask_qty + ask × bid_qty) / (bid_qty + ask_qty)`. It leans towards the side
with less size, the one likely to be exhausted first.

**Fit a regression on streaming data.**
[`signals.hpp`](../include/hft/strategy/signals.hpp)
Recursive least squares: O(n²) per update and no stored history. A Kalman filter
with random-walk coefficients is a close relative.

**Your backtest makes money. What could be wrong?**
Look-ahead, assumed fills, ignored queue position, zero latency, missing fees,
survivorship, or parameters tuned on the data you report.
[`backtest.hpp`](../include/hft/sim/backtest.hpp) addresses several of these. A
synthetic market cannot address the rest.

**Simulate a process whose rate depends on its past.**
[`market_model.hpp`](../include/hft/sim/market_model.hpp)
A Hawkes process by thinning: draw from an upper bound on the rate, then accept with
probability rate/bound. It is stable only if each event triggers fewer than one other
on average.

## System design

**Design a trading system.** Use [ARCHITECTURE.md](ARCHITECTURE.md) as a worked
answer. Points worth raising before you are asked:

- What runs on which thread, and what happens when a queue fills up?
- How is a lost packet noticed, repaired, or given up on?
- What stops a runaway strategy, and who can restart it?
- What happens to working orders if the process dies?
- How do you prove the backtest and the live system behave alike?

**Where does the time go?** In the live demo nearly all of it is the kernel and the
scheduler. The usual next steps are isolated cores, busy polling, kernel bypass
(DPDK, Onload, ef_vi), and then FPGAs.

## Exercises

Roughly in order of difficulty. The existing tests will tell you if you broke
anything.

1. Add a stop order type to the matching engine.
2. Add iceberg orders. What should the feed show when a slice refills?
3. Support pro-rata matching as an alternative to price-time.
4. Have the market maker use replace in place of cancel and new. What new races appear?
5. Publish periodic book snapshots so late joiners need not replay the session.
6. Batch the SPSC queue's index updates and measure the effect.
7. Vectorise the FIX delimiter search with AVX2. Does it help on short messages?
8. Replace the fixed price band with one that re-centres itself, without a latency spike.
