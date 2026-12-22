// hft_exchange: the matching engine as a live server.
//
//   market data   ITCH over MoldUDP64, published twice (lines A and B)
//   order entry   length-prefixed binary messages over TCP
//   rewinder      UDP requests for messages a client missed

#include <atomic>
#include <csignal>
#include <cstdio>
#include <memory>
#include <string>
#include <vector>

#include "cli.hpp"
#include "hft/core/clock.hpp"
#include "hft/core/rng.hpp"
#include "hft/core/thread.hpp"
#include "hft/exchange/exchange.hpp"
#include "hft/md/capture.hpp"
#include "hft/net/socket.hpp"
#include "hft/oe/order_entry.hpp"
#include "hft/sim/market_model.hpp"

using namespace hft;

namespace {

constexpr std::string_view kUsage =
    "usage: hft_exchange [options]\n"
    "  --feed-a ADDR:PORT   market data line A (default 239.255.42.1:30001)\n"
    "  --feed-b ADDR:PORT   market data line B (default 239.255.42.2:30002)\n"
    "  --interface ADDR     multicast interface (default 127.0.0.1)\n"
    "  --orders ADDR:PORT   order entry listener (default 127.0.0.1:9001)\n"
    "  --rewind ADDR:PORT   retransmission listener (default 127.0.0.1:9002)\n"
    "  --drop P             drop each packet on each line with probability P (default 0)\n"
    "  --seed N             seed for the simulated order flow (default 1)\n"
    "  --seconds N          stop after N seconds (default 0: run until interrupted)\n"
    "  --record FILE        write an ITCH capture\n";

std::atomic<bool> g_stop{false};
static_assert(std::atomic<bool>::is_always_lock_free);

class Server {
 public:
  struct Options {
    std::string feed_a, feed_b, interface, orders, rewind, record;
    double drop;
    std::uint64_t seed;
  };

  explicit Server(const Options& o)
      : line_a_(o.feed_a, o.interface),
        line_b_(o.feed_b, o.interface),
        listener_(net::tcp_listen(o.orders)),
        rewinder_(net::udp_receiver(o.rewind, o.interface)),
        drop_(o.drop),
        drop_rng_(o.seed + 1),
        now_(nanos_since_midnight()),
        exchange_(ExchangeConfig{}, *this),
        market_(MarketModel{}, o.seed, now_) {
    if (!o.record.empty()) {
      record_ = std::make_unique<CaptureWriter>(o.record);
      if (!record_->ok()) throw std::runtime_error("cannot write " + o.record);
    }
    exchange_.open(now_);
    market_.seed_book(exchange_, now_);
  }

  void poll() {
    now_ = nanos_since_midnight();
    market_.run_until(exchange_, now_);
    accept_clients();
    for (auto& s : sessions_) service(*s);
    std::erase_if(sessions_, [](const auto& s) { return !s->fd; });
    serve_rewinds();
    if (now_ - last_packet_ > 100 * kMilli) exchange_.heartbeat();
  }

  void report() const {
    std::printf("messages %llu  trades %llu  volume %llu  clients %zu  rewound packets %llu\n",
                static_cast<unsigned long long>(exchange_.messages()),
                static_cast<unsigned long long>(exchange_.trades()),
                static_cast<unsigned long long>(exchange_.volume()), sessions_.size(),
                static_cast<unsigned long long>(rewound_));
    std::fflush(stdout);
  }

  // Exchange output.
  void on_packet(Bytes pkt) {
    last_packet_ = now_;
    if (!drop_rng_.chance(drop_)) line_a_.send(pkt);
    if (!drop_rng_.chance(drop_)) line_b_.send(pkt);
    if (record_) record_->write_packet(pkt);
    remember(pkt);
  }
  void on_exec(const ExecReport& r) {
    const OwnerId owner = owner_of(r.id);
    for (auto& s : sessions_) {
      if (s->owner == owner) {
        push(*s, oe::encode(r));
        return;
      }
    }
  }

 private:
  struct Session {
    net::Fd fd;
    OwnerId owner{0};  // 0 until logged in
    oe::FrameReader in;
    std::vector<std::byte> out;
    std::size_t sent{0};
  };
  static constexpr std::size_t kMaxBacklog = 1 << 20;  // unread report bytes

  // Adapter between decoded client messages and the exchange.
  struct Dispatcher {
    Server& server;
    Session& session;
    bool ok{true};

    void on(const oe::Login&) {
      if (session.owner != 0) {
        ok = false;
        return;
      }
      session.owner = server.next_owner_++;
      server.push(session, oe::encode(oe::Welcome{
                               session.owner, static_cast<std::uint16_t>(server.exchange_.symbols())}));
    }
    // Clients may only name ids that carry their own owner number.
    bool owns(OrderId id, SymbolId sym) {
      if (session.owner != 0 && owner_of(id) == session.owner) return true;
      server.push(session, oe::encode(ExecReport{.type = ExecType::Rejected,
                                                 .reason = Reason::NotOwner, .symbol = sym,
                                                 .id = id, .ts = server.now_}));
      return false;
    }
    void on(const OrderRequest& r) {
      if (owns(r.id, r.symbol)) server.exchange_.submit(r, server.now_);
    }
    void on(const oe::Cancel& m) {
      if (owns(m.id, m.symbol)) server.exchange_.cancel(m.symbol, m.id, server.now_);
    }
    void on(const oe::Replace& m) {
      if (owns(m.old_id, m.symbol) && owns(m.new_id, m.symbol)) {
        server.exchange_.replace(m.symbol, m.old_id, m.new_id, m.price, m.qty, server.now_);
      }
    }
    void on(const oe::Welcome&) { ok = false; }  // server-to-client only
    void on(const ExecReport&) { ok = false; }
  };

  void accept_clients() {
    for (;;) {
      net::Fd fd(::accept(listener_.get(), nullptr, nullptr));
      if (!fd) return;
      net::prepare_session(fd.get());
      auto s = std::make_unique<Session>();
      s->fd = std::move(fd);
      sessions_.push_back(std::move(s));
    }
  }

  void service(Session& s) {
    const net::IoResult r = net::read_stream(s.fd.get(), s.in.writable());
    if (r.status == net::IoStatus::Closed) return disconnect(s);
    if (r.status == net::IoStatus::Ok) {
      s.in.commit(r.bytes);
      Dispatcher d{*this, s};
      while (const auto body = s.in.next()) {
        if (!oe::decode(*body, d) || !d.ok) return disconnect(s);
        exchange_.flush();
      }
      if (s.in.corrupt()) return disconnect(s);
    }
    drain(s);
    // A client that stops reading must not make the exchange buffer forever.
    // Checked here and not in push(), which can run in the middle of a match.
    if (s.out.size() - s.sent > kMaxBacklog) disconnect(s);
  }

  void push(Session& s, const oe::Frame& f) {
    s.out.insert(s.out.end(), f.data.begin(), f.data.begin() + static_cast<std::ptrdiff_t>(f.size));
    drain(s);
  }

  void drain(Session& s) {
    while (s.fd && s.sent < s.out.size()) {
      const net::IoResult r =
          net::write_stream(s.fd.get(), Bytes(s.out).subspan(s.sent));
      if (r.status != net::IoStatus::Ok) break;  // a dead peer is noticed on the next read
      s.sent += r.bytes;
    }
    if (s.sent == s.out.size()) {
      s.out.clear();
      s.sent = 0;
    }
  }

  // Cancel on disconnect: nobody is left to manage these orders.
  void disconnect(Session& s) {
    const OwnerId owner = s.owner;
    s.owner = 0;
    s.fd.reset();
    if (owner != 0) {
      exchange_.cancel_all(owner, now_);
      exchange_.flush();
    }
  }

  // Keeps the whole session in memory, so a client can join late and rebuild the
  // books from sequence 1. A production venue would offer snapshots instead.
  void remember(Bytes pkt) {
    const auto h = mold::read_header(pkt);
    if (!h || h->count == 0) return;
    history_index_.push_back({h->seq, history_.size(), pkt.size()});
    history_.insert(history_.end(), pkt.begin(), pkt.end());
  }

  void serve_rewinds() {
    std::array<std::byte, 64> buf;
    sockaddr_in from{};
    for (int i = 0; i < 16; ++i) {
      const net::IoResult r = net::read_datagram(rewinder_.get(), buf, &from);
      if (r.status != net::IoStatus::Ok) return;
      const auto h = mold::read_header(Bytes(buf.data(), r.bytes));
      if (!h || h->count == 0) continue;
      auto it = std::upper_bound(history_index_.begin(), history_index_.end(), h->seq,
                                 [](std::uint64_t seq, const Stored& s) { return seq < s.seq; });
      if (it != history_index_.begin()) --it;
      const std::uint64_t end = h->seq + h->count;
      for (int n = 0; n < 256 && it != history_index_.end() && it->seq < end; ++n, ++it) {
        (void)::sendto(rewinder_.get(), history_.data() + it->offset, it->size, MSG_DONTWAIT,
                       reinterpret_cast<const sockaddr*>(&from), sizeof from);
        ++rewound_;
      }
    }
  }

  struct Stored {
    std::uint64_t seq;
    std::size_t offset;
    std::size_t size;
  };

  net::UdpSender line_a_;
  net::UdpSender line_b_;
  net::Fd listener_;
  net::Fd rewinder_;
  double drop_;
  Rng drop_rng_;
  Nanos now_;
  Nanos last_packet_{0};
  std::unique_ptr<CaptureWriter> record_;
  std::vector<std::byte> history_;
  std::vector<Stored> history_index_;
  std::uint64_t rewound_{0};
  std::vector<std::unique_ptr<Session>> sessions_;
  OwnerId next_owner_{1};
  Exchange<Server> exchange_;
  MarketSimulator market_;
};

}  // namespace

int main(int argc, char** argv) try {
  cli::Args args(argc, argv, kUsage);
  Server::Options o;
  o.feed_a = args.str("feed-a", "239.255.42.1:30001");
  o.feed_b = args.str("feed-b", "239.255.42.2:30002");
  o.interface = args.str("interface", "127.0.0.1");
  o.orders = args.str("orders", "127.0.0.1:9001");
  o.rewind = args.str("rewind", "127.0.0.1:9002");
  o.record = args.str("record", "");
  o.drop = args.num("drop", 0);
  o.seed = static_cast<std::uint64_t>(args.num("seed", 1));
  const double seconds = args.num("seconds", 0);
  args.done();
  if (o.drop < 0 || o.drop >= 1) args.fail("out of range", "--drop must be in [0, 1)");

  std::signal(SIGINT, [](int) { g_stop = true; });
  std::signal(SIGTERM, [](int) { g_stop = true; });

  Server server(o);
  std::printf("exchange up: orders on %s, feeds on %s and %s\n", o.orders.c_str(), o.feed_a.c_str(),
              o.feed_b.c_str());
  std::fflush(stdout);

  const Nanos start = steady_now();
  Nanos next_report = start + 5 * kSecond;
  while (!g_stop) {
    server.poll();
    const Nanos now = steady_now();
    if (seconds > 0 && static_cast<double>(now - start) * 1e-9 >= seconds) break;
    if (now >= next_report) {
      server.report();
      next_report += 5 * kSecond;
    }
    std::this_thread::yield();
  }
  server.report();
  return 0;
} catch (const std::exception& e) {
  std::fprintf(stderr, "error: %s\n", e.what());
  return 1;
}
