// hft_trader: runs one strategy against a live hft_exchange.
//
//   md thread        both feed lines -> arbitration, gap recovery -> SPSC queue
//   strategy thread  queue -> books, strategy, risk -> TCP order entry
//   main thread      monitoring and the FIX drop copy
//
// The two hot threads share nothing except lock-free structures.

#include <algorithm>
#include <atomic>
#include <csignal>
#include <cstdio>
#include <memory>
#include <string>
#include <thread>

#include "cli.hpp"
#include "hft/core/async_logger.hpp"
#include "hft/core/clock.hpp"
#include "hft/core/histogram.hpp"
#include "hft/core/seqlock.hpp"
#include "hft/core/spsc_queue.hpp"
#include "hft/core/thread.hpp"
#include "hft/md/capture.hpp"
#include "hft/net/socket.hpp"
#include "hft/oe/fix.hpp"
#include "hft/oe/order_entry.hpp"
#include "hft/strategy/registry.hpp"
#include "hft/trading/engine.hpp"

using namespace hft;

namespace {

constexpr std::string_view kUsage =
    "usage: hft_trader [options]\n"
    "  --strategy NAME      market_maker | order_flow | pairs | latency_arb | twap\n"
    "                       (default market_maker)\n"
    "  --feed-a ADDR:PORT   market data line A (default 239.255.42.1:30001)\n"
    "  --feed-b ADDR:PORT   market data line B (default 239.255.42.2:30002)\n"
    "  --interface ADDR     multicast interface (default 127.0.0.1)\n"
    "  --orders ADDR:PORT   exchange order entry (default 127.0.0.1:9001)\n"
    "  --rewind ADDR:PORT   exchange retransmission service (default 127.0.0.1:9002)\n"
    "  --seconds N          stop after N seconds (default 0: run until interrupted)\n"
    "  --max-position N     per-symbol position limit in shares (default 2000)\n"
    "  --max-loss N         kill switch threshold in dollars (default 5000)\n"
    "  --drop-copy FILE     write fills as FIX 4.4 execution reports\n"
    "  --pin-md CORE        pin the market data thread (default: not pinned)\n"
    "  --pin-strategy CORE  pin the strategy thread (default: not pinned)\n";

std::atomic<bool> g_stop{false};

struct Options {
  std::string strategy, feed_a, feed_b, interface, orders, rewind, drop_copy;
  double seconds;
  RiskLimits risk;
  int pin_md, pin_strategy;
};

// One cache line per message, so consecutive slots never share one.
struct alignas(kCacheLine) MdMessage {
  std::uint64_t rx_cycles;  // taken when recv() returned the packet
  std::uint8_t size;        // 0 marks unrecoverable loss
  bool last;                // final message of its packet
  std::array<std::byte, 48> data;
};
static_assert(sizeof(MdMessage) == kCacheLine && itch::kMaxSize <= 48);

struct FeedStatus {
  mold::SequencedFeed<int>::Stats stats;  // counters only; the handler type is irrelevant
  std::uint64_t requests;
};

struct Snapshot {
  double pnl;
  std::int64_t position[3];
  std::uint64_t orders, cancels, fills;
  std::uint32_t open_orders;
  bool killed;
  bool paused;
};

// ---- Market data thread ---------------------------------------------------

class MarketDataReceiver {
 public:
  MarketDataReceiver(const Options& o, SpscQueue<MdMessage>& out, AsyncLogger& log)
      : line_a_(net::udp_receiver(o.feed_a, o.interface)),
        line_b_(net::udp_receiver(o.feed_b, o.interface)),
        rewind_(::socket(AF_INET, SOCK_DGRAM, 0)),
        rewinder_(net::parse_endpoint(o.rewind)),
        out_(out),
        log_(log),
        feed_(*this) {
    if (!rewind_) net::fail("socket(udp)");
    net::set_nonblocking(rewind_.get());
    const int buffer = 8 << 20;
    (void)::setsockopt(rewind_.get(), SOL_SOCKET, SO_RCVBUF, &buffer, sizeof buffer);
  }

  void run(const std::atomic<bool>& stop, SeqLock<FeedStatus>& status) {
    Backoff backoff;
    Nanos next_status = 0;
    while (!stop.load(std::memory_order_relaxed)) {
      bool any = receive(line_a_);
      any = receive(line_b_) || any;  // always poll every socket
      any = receive(rewind_) || any;
      if (feed_.gap()) recover();
      else gap_since_ = 0;
      if (any) backoff.reset();
      else backoff.idle();
      if (const Nanos now = steady_now(); now >= next_status) {
        FeedStatus s{};
        const auto& f = feed_.stats();
        s.stats = {f.packets, f.messages, f.duplicates, f.parked, f.gaps, f.lost, f.malformed};
        s.requests = requests_;
        status.store(s);
        next_status = now + 50 * kMilli;
      }
    }
  }

  // SequencedFeed handler. Each message is held until the next one shows up or
  // the packet ends, so the last one can be marked.
  void on_message(Bytes msg) {
    if (holding_) push();
    holding_ = msg.size() <= held_.data.size() && !msg.empty();
    if (!holding_) return;  // a type larger than any we decode
    held_.size = static_cast<std::uint8_t>(msg.size());
    std::memcpy(held_.data.data(), msg.data(), msg.size());
    held_.last = false;
  }
  void on_packet_end() {
    if (!holding_) return;
    held_.last = true;
    push();
    holding_ = false;
  }

 private:
  bool receive(const net::Fd& fd) {
    const net::IoResult r = net::read_datagram(fd.get(), buf_);
    if (r.status != net::IoStatus::Ok) return false;
    held_.rx_cycles = cycles();
    feed_.on_packet(Bytes(buf_.data(), r.bytes));
    return true;
  }

  void push() {
    // Blocking here is deliberate. Dropping would corrupt the book, while the
    // kernel can buffer, and what it loses can be requested again.
    while (!out_.try_push(held_)) {
      if (g_stop.load(std::memory_order_relaxed)) return;
      std::this_thread::yield();
    }
  }

  void recover() {
    const Nanos now = steady_now();
    const auto gap = *feed_.gap();
    if (gap_since_ == 0 || gap.first != gap_first_) {
      gap_since_ = now;
      gap_first_ = gap.first;
      last_request_ = 0;
    }
    if (now - gap_since_ < kLineSkew) return;  // the other line may still deliver it
    if (now - gap_since_ > kGiveUp) {
      log_.log("feed: giving up on {} messages from {}", gap.count, gap.first);
      feed_.declare_loss();
      MdMessage lost{};
      std::swap(held_, lost);
      held_.size = 0;
      held_.last = true;
      push();
      std::swap(held_, lost);
      return;
    }
    if (now - last_request_ < kRetry) return;
    std::array<std::byte, mold::kHeader> req;
    const auto count = static_cast<std::uint16_t>(std::min<std::uint64_t>(gap.count, 5'000));
    mold::write_header(req.data(), mold::Session{}, gap.first, count);
    (void)::sendto(rewind_.get(), req.data(), req.size(), MSG_DONTWAIT,
                   reinterpret_cast<const sockaddr*>(&rewinder_), sizeof rewinder_);
    last_request_ = now;
    ++requests_;
  }

  static constexpr Nanos kLineSkew = 200 * kMicro;
  static constexpr Nanos kRetry = 5 * kMilli;
  static constexpr Nanos kGiveUp = 2 * kSecond;

  net::Fd line_a_;
  net::Fd line_b_;
  net::Fd rewind_;
  sockaddr_in rewinder_;
  SpscQueue<MdMessage>& out_;
  AsyncLogger& log_;
  mold::SequencedFeed<MarketDataReceiver> feed_;
  std::array<std::byte, 2048> buf_;
  MdMessage held_{};
  bool holding_{false};
  Nanos gap_since_{0};
  std::uint64_t gap_first_{0};
  Nanos last_request_{0};
  std::uint64_t requests_{0};
};

// ---- Order entry session --------------------------------------------------

class OrderSession {
 public:
  explicit OrderSession(const std::string& endpoint) : fd_(net::tcp_connect(endpoint)) {
    write(oe::encode(oe::Login{}));
    const Nanos deadline = steady_now() + 2 * kSecond;
    while (welcome_.owner == 0) {
      if (!poll([](const ExecReport&) {}) || steady_now() > deadline) {
        throw std::runtime_error("no login response from " + endpoint);
      }
      std::this_thread::yield();
    }
  }

  [[nodiscard]] const oe::Welcome& welcome() const noexcept { return welcome_; }

  // OrderGateway.
  void send_new(const OrderRequest& r) noexcept { write(oe::encode(r)); }
  void send_cancel(SymbolId s, OrderId id) noexcept { write(oe::encode(oe::Cancel{s, id})); }

  // Delivers pending reports. Returns false once the session is unusable.
  template <class Fn>
  bool poll(Fn&& on_exec) {
    const net::IoResult r = net::read_stream(fd_.get(), in_.writable());
    if (r.status == net::IoStatus::Closed) up_ = false;
    if (r.status == net::IoStatus::Ok) {
      in_.commit(r.bytes);
      Handler<Fn> h{*this, on_exec};
      while (const auto body = in_.next()) {
        if (!oe::decode(*body, h)) up_ = false;
      }
      if (in_.corrupt()) up_ = false;
    }
    return up_;
  }

  // Cycle count right after the most recent write, 0 if there was none since the
  // last call.
  [[nodiscard]] std::uint64_t take_last_write() noexcept { return std::exchange(last_write_, 0); }

 private:
  template <class Fn>
  struct Handler {
    OrderSession& self;
    Fn& fn;
    void on(const oe::Welcome& w) { self.welcome_ = w; }
    void on(const ExecReport& r) { fn(r); }
    void on(const oe::Login&) {}
    void on(const OrderRequest&) {}
    void on(const oe::Cancel&) {}
    void on(const oe::Replace&) {}
  };

  void write(const oe::Frame& f) noexcept {
    const net::IoResult r = net::write_stream(fd_.get(), f.bytes());
    // A partial or refused write of a 40-byte frame means the exchange has
    // stopped reading. The session is over; it will cancel our orders.
    if (r.status != net::IoStatus::Ok || r.bytes != f.size) up_ = false;
    last_write_ = cycles();
  }

  net::Fd fd_;
  oe::FrameReader in_;
  oe::Welcome welcome_{};
  bool up_{true};
  std::uint64_t last_write_{0};
};

// ---- Strategy thread ------------------------------------------------------

struct LatencyReport {
  Histogram queue;          // packet received -> strategy thread picks it up
  Histogram tick_to_order;  // packet received -> order handed to the kernel
};

template <class Strategy>
void run_strategy(Strategy& strategy, const EngineConfig& cfg, OrderSession& session,
                  SpscQueue<MdMessage>& in, SpscQueue<ExecReport>& fills, AsyncLogger& log,
                  SeqLock<Snapshot>& snapshot, LatencyReport& latency) {
  static constexpr Nanos kStale = 5 * kMilli;
  static constexpr Nanos kTimer = 100 * kMilli;

  TradingEngine<Strategy, OrderSession> engine(cfg, strategy, session);
  const CycleTimer timer;
  Backoff backoff;
  std::uint64_t fill_count = 0;
  bool paused = true;
  bool reported_kill = false;
  Nanos next_timer = nanos_since_midnight() + kTimer;
  engine.set_paused(true);

  const auto on_exec = [&](const ExecReport& r) {
    engine.on_exec(r);
    if (r.type == ExecType::Filled) {
      ++fill_count;
      (void)fills.try_push(r);
    } else if (r.type == ExecType::Rejected && r.reason != Reason::WouldCross &&
               r.reason != Reason::UnknownOrder) {
      log.log("order {} rejected: {}", r.id, to_string(r.reason).data());
    }
  };
  const auto publish = [&] {
    Snapshot s{};
    s.pnl = engine.pnl();
    for (std::size_t i = 0; i < std::min<std::size_t>(3, engine.symbols()); ++i) {
      s.position[i] = engine.position(static_cast<SymbolId>(i));
    }
    s.orders = engine.stats().orders_sent;
    s.cancels = engine.stats().cancels_sent;
    s.fills = fill_count;
    s.open_orders = engine.orders().open_orders();
    s.killed = engine.risk().killed();
    s.paused = paused;
    snapshot.store(s);
  };

  while (!g_stop.load(std::memory_order_relaxed)) {
    bool any = false;
    // Bounded, so that a data burst cannot starve execution reports.
    for (int n = 0; n < 64; ++n) {
      const MdMessage* m = in.front();
      if (m == nullptr) break;
      any = true;
      const Nanos now = nanos_since_midnight();
      engine.set_now(now);
      if (m->size == 0) {
        log.log("market data lost: stopping");
        engine.kill();
        in.pop();
        continue;
      }
      // Never act on old prices: pause while catching up, resume when current.
      const auto sent = static_cast<Nanos>(load_be48(m->data.data() + 5));
      if (const bool stale = now - sent > kStale; stale != paused) {
        paused = stale;
        engine.set_paused(stale);
      }
      engine.on_message(Bytes(m->data.data(), m->size));
      if (m->last) {
        const std::uint64_t rx = m->rx_cycles;
        const std::uint64_t start = cycles();
        (void)session.take_last_write();
        engine.on_packet_end();
        if (!paused && start > rx) {
          latency.queue.record(static_cast<std::uint64_t>(timer.to_ns(start - rx)));
          if (const std::uint64_t wrote = session.take_last_write(); wrote > rx) {
            latency.tick_to_order.record(static_cast<std::uint64_t>(timer.to_ns(wrote - rx)));
          }
        }
      }
      in.pop();
    }

    const Nanos now = nanos_since_midnight();
    engine.set_now(now);
    if (!session.poll(on_exec)) {
      log.log("order entry session lost: stopping");
      g_stop = true;
    }
    if (now >= next_timer) {
      engine.on_timer();
      publish();
      next_timer = now + kTimer;
    }
    if (engine.risk().killed() && !reported_kill) {
      reported_kill = true;
      log.log("KILL SWITCH: P&L {}, all orders cancelled", engine.pnl());
    }
    if (any) backoff.reset();
    else backoff.idle();
  }

  // Leave nothing working behind: cancel, then wait for the confirmations.
  engine.kill();
  const Nanos deadline = steady_now() + 500 * kMilli;
  while (engine.orders().open_orders() > 0 && steady_now() < deadline && session.poll(on_exec)) {
  }
  if (engine.orders().open_orders() > 0) {
    log.log("{} orders unconfirmed at exit", engine.orders().open_orders());
  }
  if (engine.books().errors() > 0) log.log("{} book errors", engine.books().errors());
  publish();
}

void print_histogram(const char* name, const Histogram& h) {
  std::printf("  %-28s n=%-8llu p50 %6.1f  p90 %6.1f  p99 %6.1f  p99.9 %7.1f  max %8.1f us\n", name,
              static_cast<unsigned long long>(h.count()), static_cast<double>(h.quantile(0.5)) / 1e3,
              static_cast<double>(h.quantile(0.9)) / 1e3, static_cast<double>(h.quantile(0.99)) / 1e3,
              static_cast<double>(h.quantile(0.999)) / 1e3, static_cast<double>(h.max()) / 1e3);
}

int run(const Options& o) {
  FilePtr drop_copy;
  if (!o.drop_copy.empty()) {
    drop_copy.reset(std::fopen(o.drop_copy.c_str(), "wb"));
    if (!drop_copy) throw std::runtime_error("cannot write " + o.drop_copy);
  }

  AsyncLogger log(stderr);
  OrderSession session(o.orders);
  EngineConfig cfg;
  cfg.owner = session.welcome().owner;
  cfg.symbols = session.welcome().symbols;
  cfg.risk = o.risk;
  if (cfg.symbols < 3) throw std::runtime_error("the strategies expect three symbols");

  SpscQueue<MdMessage> md_queue(1U << 14);
  SpscQueue<ExecReport> fill_queue(1U << 12);
  SeqLock<FeedStatus> feed_status;
  SeqLock<Snapshot> snapshot;
  auto latency = std::make_unique<LatencyReport>();
  MarketDataReceiver receiver(o, md_queue, log);

  std::printf("logged in as owner %u, running %s\n", cfg.owner, o.strategy.c_str());
  std::printf("%8s %11s %8s %8s %8s %8s %8s %8s  %s\n", "seconds", "P&L $", "ACME", "ZETA", "ACME.B",
              "orders", "fills", "gaps", "state");
  std::fflush(stdout);

  std::thread md([&] {
    if (o.pin_md >= 0 && !pin_to_core(o.pin_md)) log.log("could not pin to core {}", o.pin_md);
    receiver.run(g_stop, feed_status);
  });
  std::thread strat([&] {
    if (o.pin_strategy >= 0 && !pin_to_core(o.pin_strategy)) {
      log.log("could not pin to core {}", o.pin_strategy);
    }
    with_strategy(o.strategy, [&](auto& s) {
      run_strategy(s, cfg, session, md_queue, fill_queue, log, snapshot, *latency);
    });
  });

  constexpr const char* kNames[] = {"ACME", "ZETA", "ACME.B"};
  std::uint64_t fix_seq = 1;
  const auto write_drop_copy = [&] {
    ExecReport r;
    while (fill_queue.try_pop(r)) {
      if (!drop_copy) continue;
      const std::string m =
          fix::drop_copy(r, r.symbol < 3 ? kNames[r.symbol] : "?", "HFT", fix_seq++);
      std::fwrite(m.data(), 1, m.size(), drop_copy.get());
    }
  };
  const auto print_status = [&](double secs) {
    const Snapshot s = snapshot.load();
    const FeedStatus f = feed_status.load();
    std::printf("%8.1f %11.2f %8lld %8lld %8lld %8llu %8llu %8llu  %s\n", secs, s.pnl,
                static_cast<long long>(s.position[0]), static_cast<long long>(s.position[1]),
                static_cast<long long>(s.position[2]), static_cast<unsigned long long>(s.orders),
                static_cast<unsigned long long>(s.fills),
                static_cast<unsigned long long>(f.stats.gaps),
                s.killed ? "stopped" : s.paused ? "catching up" : "trading");
    std::fflush(stdout);
  };

  const Nanos start = steady_now();
  Nanos next_print = start + kSecond;
  while (!g_stop) {
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    write_drop_copy();
    const Nanos now = steady_now();
    const double secs = static_cast<double>(now - start) * 1e-9;
    if (now >= next_print) {
      print_status(secs);
      next_print += kSecond;
    }
    if (o.seconds > 0 && secs >= o.seconds) g_stop = true;
  }
  md.join();
  strat.join();
  write_drop_copy();

  print_status(static_cast<double>(steady_now() - start) * 1e-9);
  const FeedStatus f = feed_status.load();
  std::printf("\nfeed: %llu packets, %llu messages, %llu duplicates, %llu gaps, %llu requests, "
              "%llu lost\n",
              static_cast<unsigned long long>(f.stats.packets),
              static_cast<unsigned long long>(f.stats.messages),
              static_cast<unsigned long long>(f.stats.duplicates),
              static_cast<unsigned long long>(f.stats.gaps),
              static_cast<unsigned long long>(f.requests),
              static_cast<unsigned long long>(f.stats.lost));
  std::printf("latency:\n");
  print_histogram("packet to strategy", latency->queue);
  print_histogram("packet to order on socket", latency->tick_to_order);
  return 0;
}

}  // namespace

int main(int argc, char** argv) try {
  cli::Args args(argc, argv, kUsage);
  Options o;
  o.strategy = args.str("strategy", "market_maker");
  o.feed_a = args.str("feed-a", "239.255.42.1:30001");
  o.feed_b = args.str("feed-b", "239.255.42.2:30002");
  o.interface = args.str("interface", "127.0.0.1");
  o.orders = args.str("orders", "127.0.0.1:9001");
  o.rewind = args.str("rewind", "127.0.0.1:9002");
  o.drop_copy = args.str("drop-copy", "");
  o.seconds = args.num("seconds", 0);
  o.risk.max_position = static_cast<std::int64_t>(
      args.num("max-position", static_cast<double>(o.risk.max_position)));
  o.risk.max_loss = args.num("max-loss", o.risk.max_loss);
  o.pin_md = static_cast<int>(args.num("pin-md", -1));
  o.pin_strategy = static_cast<int>(args.num("pin-strategy", -1));
  args.done();
  if (!with_strategy(o.strategy, [](auto&) {})) args.fail("unknown strategy", o.strategy);

  std::signal(SIGINT, [](int) { g_stop = true; });
  std::signal(SIGTERM, [](int) { g_stop = true; });
  return run(o);
} catch (const std::exception& e) {
  std::fprintf(stderr, "error: %s\n", e.what());
  return 1;
}
