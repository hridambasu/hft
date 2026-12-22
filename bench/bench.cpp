// hft_bench: latency and throughput of the hot-path components.
//
// Percentiles come from timing each operation on its own with rdtscp, less the
// smallest cost of an empty measurement. "mean" is measured over the whole loop
// with no per-operation timer, so it is the better figure for very short work.

#include <algorithm>
#include <cstdio>
#include <deque>
#include <string>
#include <thread>
#include <vector>

#include "../tests/reference_engine.hpp"
#include "hft/core/clock.hpp"
#include "hft/core/histogram.hpp"
#include "hft/core/rng.hpp"
#include "hft/core/spsc_queue.hpp"
#include "hft/core/thread.hpp"
#include "hft/exchange/matching_engine.hpp"
#include "hft/oe/fix.hpp"
#include "hft/oe/order_entry.hpp"
#include "hft/sim/backtest.hpp"
#include "hft/strategy/market_maker.hpp"

using namespace hft;

namespace {

template <class T>
void keep(const T& v) {
  __asm__ __volatile__("" : : "r,m"(v) : "memory");
}

const CycleTimer& timer() {
  static const CycleTimer t;
  return t;
}

std::uint64_t timing_overhead() {
  static const std::uint64_t overhead = [] {
    std::uint64_t best = ~0ULL;
    for (int i = 0; i < 100'000; ++i) {
      const std::uint64_t a = cycles();
      const std::uint64_t b = cycles();
      best = std::min(best, b - a);
    }
    return best;
  }();
  return overhead;
}

void record(Histogram& h, std::uint64_t start, std::uint64_t end) {
  const std::uint64_t d = end - start;
  const std::uint64_t net = d > timing_overhead() ? d - timing_overhead() : 0;
  h.record(static_cast<std::uint64_t>(timer().to_ns(net)));
}

void row(const char* name, double mean_ns, const Histogram* h = nullptr) {
  std::printf("%-40s %9.1f", name, mean_ns);
  if (h != nullptr) {
    std::printf(" %8llu %8llu %8llu", static_cast<unsigned long long>(h->quantile(0.5)),
                static_cast<unsigned long long>(h->quantile(0.99)),
                static_cast<unsigned long long>(h->quantile(0.999)));
  }
  std::printf("\n");
}

// Runs `op(i)` over [0, n) twice on fresh state: once untimed inside, once with a
// timer around every call.
template <class Make, class Op>
void measure(const char* name, std::size_t n, Make&& make, Op&& op) {
  double mean;
  {
    auto state = make();
    const Nanos t0 = steady_now();
    for (std::size_t i = 0; i < n; ++i) op(*state, i);
    mean = static_cast<double>(steady_now() - t0) / static_cast<double>(n);
  }
  auto state = make();
  Histogram h;
  for (std::size_t i = 0; i < n; ++i) {
    const std::uint64_t a = cycles();
    op(*state, i);
    record(h, a, cycles());
  }
  row(name, mean, &h);
}

// ---- Matching engine --------------------------------------------------------

struct CountingListener {
  std::uint64_t events{0};
  void on_exec(const ExecReport&) { ++events; }
  void on_book_add(SymbolId, std::uint64_t, Side, Qty, Price, Nanos) { ++events; }
  void on_book_execute(SymbolId, std::uint64_t, Qty, std::uint64_t, Nanos) { ++events; }
  void on_book_reduce(SymbolId, std::uint64_t, Qty, Nanos) { ++events; }
  void on_book_delete(SymbolId, std::uint64_t, Nanos) { ++events; }
  void on_book_replace(SymbolId, std::uint64_t, std::uint64_t, Qty, Price, Nanos) { ++events; }
};

struct Op {
  bool cancel;
  OrderRequest order;
};

// Order flow with a drifting centre: about half adds, 45% cancels, 5% takers.
std::vector<Op> make_flow(std::size_t n, std::size_t depth) {
  Rng rng(7);
  std::vector<Op> ops;
  std::vector<OrderId> live;
  double centre = 10'000;
  std::uint64_t token = 1;
  ops.reserve(n);
  while (ops.size() < n) {
    centre += 0.05 * rng.normal();
    const double u = rng.uniform();
    const Side side = rng.chance(0.5) ? Side::Buy : Side::Sell;
    if (u < 0.05) {
      ops.push_back({false, {.id = make_order_id(2, token++), .qty = 300, .side = side,
                             .type = OrderType::Market, .tif = TimeInForce::IOC}});
    } else if (live.size() > depth && u < 0.52) {
      const std::size_t k = rng.below(live.size());
      ops.push_back({true, {.id = live[k]}});
      live[k] = live.back();
      live.pop_back();
    } else {
      const double away = 1 + rng.exponential(0.15);
      const auto px = static_cast<Price>(side == Side::Buy ? centre - away : centre + away);
      const OrderId id = make_order_id(1, token++);
      ops.push_back({false, {.id = id, .price = px, .qty = 100, .side = side}});
      live.push_back(id);
    }
  }
  return ops;
}

void bench_matching() {
  constexpr std::size_t kOps = 1'000'000;
  const auto ops = make_flow(kOps, 5'000);

  struct Fast {
    CountingListener out;
    MatchingEngine<CountingListener> engine{0, BookConfig{}, out};
  };
  measure("matching engine, mixed flow", kOps, [] { return std::make_unique<Fast>(); },
          [&](Fast& f, std::size_t i) {
            if (ops[i].cancel) f.engine.cancel(ops[i].order.id, 0);
            else f.engine.submit(ops[i].order, 0);
            keep(f.out.events);
          });
  measure("  same flow, std::map + std::list", kOps,
          [] { return std::make_unique<ref::ReferenceEngine>(BookConfig{}); },
          [&](ref::ReferenceEngine& e, std::size_t i) {
            e.reports.clear();
            if (ops[i].cancel) e.cancel(ops[i].order.id);
            else e.submit(ops[i].order);
            keep(e.reports.size());
          });
}

// ---- Market data --------------------------------------------------------------

struct NullStrategy {
  template <class C> void on_book(C&, SymbolId) {}
  template <class C> void on_trade(C&, const TradePrint&) {}
  template <class C> void on_fill(C&, const ExecReport&) {}
  template <class C> void on_timer(C&) {}
};

std::vector<std::vector<std::byte>> record_session(Nanos duration) {
  std::vector<std::vector<std::byte>> packets;
  BacktestConfig cfg;
  cfg.duration = duration;
  cfg.on_packet = [&](Bytes p) { packets.emplace_back(p.begin(), p.end()); };
  NullStrategy none;
  Backtest<NullStrategy> bt(cfg, none);
  bt.run();
  return packets;
}

void bench_market_data(const std::vector<std::vector<std::byte>>& packets) {
  std::vector<std::vector<std::byte>> messages;
  for (const auto& p : packets) {
    mold::for_each_block(p, mold::read_header(p)->count, [&](std::uint16_t, Bytes m) {
      messages.emplace_back(m.begin(), m.end());
    });
  }
  struct Tape {
    std::uint64_t trades{0};
    void on_trade_print(const TradePrint&) { ++trades; }
  };
  struct State {
    Tape tape;
    BookBuilder<Tape> books{3, BookConfig{}, tape};
  };
  measure("ITCH decode + book update, per message", messages.size(),
          [] { return std::make_unique<State>(); },
          [&](State& s, std::size_t i) { s.books.on_message(messages[i]); });
}

// ---- Tick to order ------------------------------------------------------------

// Encodes orders exactly as the live gateway does, but into memory. Replies are
// handed back between packets, outside the timed section.
struct LoopbackGateway {
  std::deque<ExecReport> replies;
  oe::Frame frame;
  std::uint64_t sent{0};
  void send_new(const OrderRequest& r) {
    frame = oe::encode(r);
    keep(frame);
    ++sent;
    replies.push_back({.type = ExecType::Accepted, .side = r.side, .symbol = r.symbol, .qty = r.qty,
                       .leaves = r.qty, .id = r.id, .price = r.price});
  }
  void send_cancel(SymbolId s, OrderId id) {
    frame = oe::encode(oe::Cancel{s, id});
    keep(frame);
    ++sent;
    replies.push_back({.type = ExecType::Canceled, .symbol = s, .id = id});
  }
};

void bench_tick_to_order(const std::vector<std::vector<std::byte>>& packets) {
  using Engine = TradingEngine<MarketMaker, LoopbackGateway>;
  MarketMaker strategy;
  LoopbackGateway gateway;
  EngineConfig cfg;
  cfg.risk.max_orders_per_second = 1e9;
  Engine engine(cfg, strategy, gateway);
  mold::SequencedFeed<Engine> feed(engine);

  Histogram all, with_order;
  Nanos next_timer = 0;
  Nanos start = 0;
  std::uint64_t ns_total = 0;
  for (const auto& p : packets) {
    const auto now = static_cast<Nanos>(load_be48(p.data() + mold::kHeader + 2 + 5));
    if (start == 0) start = now;
    engine.set_now(now);
    if (now >= next_timer) {
      engine.on_timer();
      next_timer = now + 100 * kMilli;
    }
    while (!gateway.replies.empty()) {
      const ExecReport r = gateway.replies.front();
      gateway.replies.pop_front();
      engine.on_exec(r);
    }
    const std::uint64_t before = gateway.sent;
    const std::uint64_t a = cycles();
    feed.on_packet(p);
    const std::uint64_t b = cycles();
    record(all, a, b);
    ns_total += static_cast<std::uint64_t>(timer().to_ns(b - a));
    if (gateway.sent != before) record(with_order, a, b);
  }
  row("packet to decision, every packet",
      static_cast<double>(ns_total) / static_cast<double>(packets.size()), &all);
  row("packet to encoded order", with_order.mean(), &with_order);
}

// ---- Small pieces -------------------------------------------------------------

void bench_risk() {
  struct State {
    RiskManager risk{RiskLimits{.max_orders_per_second = 1e12, .burst = 1e12}};
  };
  measure("pre-trade risk check", 5'000'000, [] { return std::make_unique<State>(); },
          [](State& s, std::size_t i) {
            const OrderRequest r{.id = i + 1, .price = 10'000 + static_cast<Price>(i & 7), .qty = 100};
            keep(s.risk.check(r, {100, 200, 200, 10'000}, 3, static_cast<Nanos>(i)));
          });
}

void bench_fix() {
  const std::string msg = fix::Builder()
                              .add(35, "D").add(49, "CLIENT").add(56, "EXCH").add(34, 1234)
                              .add(11, "ORD-000123").add(55, "ACME").add(54, "1").add(38, 100)
                              .add(40, "2").add_price(44, 10'025).add(59, "0")
                              .finish();
  struct State {
    fix::Message m;
  };
  measure("FIX 4.4 new order parse", 2'000'000, [] { return std::make_unique<State>(); },
          [&](State& s, std::size_t) {
            keep(s.m.parse(msg));
            keep(s.m.get_price(44));
          });
}

void bench_spsc() {
  constexpr std::uint64_t kCount = 20'000'000;
  {
    SpscQueue<std::uint64_t> q(1U << 14);
    std::thread consumer([&] {
      std::uint64_t v = 0, sum = 0;
      Backoff backoff;
      for (std::uint64_t i = 0; i < kCount;) {
        if (q.try_pop(v)) {
          sum += v;
          ++i;
          backoff.reset();
        } else {
          backoff.idle();
        }
      }
      keep(sum);
    });
    const Nanos t0 = steady_now();
    Backoff backoff;
    for (std::uint64_t i = 0; i < kCount;) {
      if (q.try_push(i)) {
        ++i;
        backoff.reset();
      } else {
        backoff.idle();
      }
    }
    consumer.join();
    row("SPSC queue, two threads, per item",
        static_cast<double>(steady_now() - t0) / static_cast<double>(kCount));
  }
  {
    constexpr int kTrips = 500'000;
    SpscQueue<std::uint64_t> ping(64), pong(64);
    std::thread echo([&] {
      std::uint64_t v = 0;
      for (int i = 0; i < kTrips; ++i) {
        while (!ping.try_pop(v)) cpu_relax();
        while (!pong.try_push(v)) cpu_relax();
      }
    });
    Histogram h;
    const Nanos t0 = steady_now();
    for (int i = 0; i < kTrips; ++i) {
      std::uint64_t v = static_cast<std::uint64_t>(i);
      const std::uint64_t a = cycles();
      while (!ping.try_push(v)) cpu_relax();
      while (!pong.try_pop(v)) cpu_relax();
      h.record(static_cast<std::uint64_t>(timer().to_ns(cycles() - a)));
    }
    const double mean = static_cast<double>(steady_now() - t0) / kTrips;
    echo.join();
    row("SPSC round trip between two threads", mean, &h);
  }
}

}  // namespace

int main() {
  std::printf("%-40s %9s %8s %8s %8s   (ns)\n", "", "mean", "p50", "p99", "p99.9");
  bench_matching();
  const auto packets = record_session(600 * kSecond);
  bench_market_data(packets);
  bench_tick_to_order(packets);
  bench_risk();
  bench_fix();
  if (std::thread::hardware_concurrency() > 1) bench_spsc();
  std::printf("\ntimer overhead removed: %.0f ns per sample\n",
              timer().to_ns(timing_overhead()));
}
