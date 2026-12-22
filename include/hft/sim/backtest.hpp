#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <functional>
#include <queue>
#include <variant>
#include <vector>

#include "hft/exchange/exchange.hpp"
#include "hft/sim/market_model.hpp"
#include "hft/trading/engine.hpp"

namespace hft {

struct LatencyModel {
  Nanos market_data{10 * kMicro};  // exchange to strategy
  Nanos order_entry{10 * kMicro};  // strategy to exchange, and reports back
  Nanos jitter{2 * kMicro};        // mean of an exponential added to each hop
};

struct BacktestConfig {
  std::uint64_t seed{1};
  Nanos duration{3'600 * kSecond};
  Nanos timer{100 * kMilli};
  Nanos sample{kSecond};
  LatencyModel latency{};
  ExchangeConfig exchange{};
  EngineConfig engine{};
  MarketModel market{};
  // Optional tap on every market data packet, e.g. to record a session.
  std::function<void(Bytes)> on_packet{};
};

struct EquityPoint {
  double seconds;
  double pnl;
  double mid;
  std::int64_t position;
};

inline constexpr std::array<Nanos, 4> kMarkoutHorizons{10 * kMilli, 100 * kMilli, kSecond,
                                                       10 * kSecond};

struct BacktestResult {
  double pnl{0};
  double fees{0};
  double max_drawdown{0};
  // Mean over standard deviation of one-minute P&L changes. Not annualised:
  // scaling a synthetic hour up to a year would only make the number look big.
  double minute_sharpe{0};
  std::uint64_t fills{0};
  std::uint64_t volume{0};
  double maker_share{0};
  std::int64_t max_abs_position{0};
  // Average ticks per share the mid moved in our favour after a fill. Negative
  // short-horizon markouts on passive fills are adverse selection.
  std::array<double, kMarkoutHorizons.size()> markout{};
  std::uint64_t orders{0};
  std::uint64_t cancels{0};
  std::uint64_t risk_rejects{0};
  std::uint64_t market_messages{0};
  std::uint64_t market_trades{0};
  std::uint64_t book_errors{0};
  bool killed{false};
  std::vector<EquityPoint> curve;
};

// Discrete-event backtest against the real matching engine.
//
// Strategy orders join the same queues as everyone else's, so fills depend on
// queue position and competing flow, not on an assumed fill rule. Each message
// takes a random time to cross the wire but never overtakes an earlier one on
// the same channel. One seed gives one result, bit for bit.
template <class Strategy>
class Backtest {
 public:
  Backtest(const BacktestConfig& cfg, Strategy& strategy)
      : cfg_(cfg),
        rng_(cfg.seed ^ 0xA5A5'5A5A'1234'5678ULL),
        exchange_(cfg.exchange, *this),
        market_(cfg.market, cfg.seed, 0),
        engine_(cfg.engine, strategy, *this),
        feed_(engine_) {}

  BacktestResult run() {
    exchange_.open(0);
    market_.seed_book(exchange_, 0);
    schedule(cfg_.timer, Timer{});
    schedule(cfg_.sample, Sample{});

    for (;;) {
      const Nanos flow = market_.next_time();
      const Nanos next = queue_.empty() ? flow : std::min(flow, queue_.top().at);
      if (next > cfg_.duration) break;
      now_ = next;
      if (flow == next) {
        market_.run_until(exchange_, now_);
        continue;
      }
      const Entry e = queue_.top();
      queue_.pop();
      const Event ev = std::move(events_[e.slot]);
      free_.push_back(e.slot);
      std::visit([this](const auto& x) { this->handle(x); }, ev);
    }
    return finish();
  }

  // Exchange output.
  void on_packet(Bytes pkt) {
    if (cfg_.on_packet) cfg_.on_packet(pkt);
    schedule(arrive(md_channel_, cfg_.latency.market_data),
             Packet{std::vector<std::byte>(pkt.begin(), pkt.end())});
  }
  void on_exec(const ExecReport& r) {
    if (owner_of(r.id) != cfg_.engine.owner) return;
    schedule(arrive(report_channel_, cfg_.latency.order_entry), r);
    if (r.type == ExecType::Filled) {
      for (std::size_t h = 0; h < kMarkoutHorizons.size(); ++h) {
        schedule(now_ + kMarkoutHorizons[h], Markout{r.symbol, r.side, r.qty, r.price, h});
      }
    }
  }

  // Strategy gateway.
  void send_new(const OrderRequest& r) {
    schedule(arrive(order_channel_, cfg_.latency.order_entry), r);
  }
  void send_cancel(SymbolId s, OrderId id) {
    schedule(arrive(order_channel_, cfg_.latency.order_entry), CancelRequest{s, id});
  }

  using Engine = TradingEngine<Strategy, Backtest>;
  [[nodiscard]] const Engine& engine() const noexcept { return engine_; }
  [[nodiscard]] const Exchange<Backtest>& exchange() const noexcept { return exchange_; }

 private:
  struct Packet { std::vector<std::byte> bytes; };
  struct CancelRequest { SymbolId symbol; OrderId id; };
  struct Timer {};
  struct Sample {};
  struct Markout { SymbolId symbol; Side side; Qty qty; Price price; std::size_t horizon; };
  using Event = std::variant<Timer, Sample, Packet, ExecReport, OrderRequest, CancelRequest, Markout>;

  struct Entry {
    Nanos at;
    std::uint64_t seq;  // equal timestamps run in scheduling order
    std::uint32_t slot;
    bool operator>(const Entry& o) const noexcept { return at != o.at ? at > o.at : seq > o.seq; }
  };

  void schedule(Nanos at, Event ev) {
    std::uint32_t slot;
    if (free_.empty()) {
      slot = static_cast<std::uint32_t>(events_.size());
      events_.push_back(std::move(ev));
    } else {
      slot = free_.back();
      free_.pop_back();
      events_[slot] = std::move(ev);
    }
    queue_.push({at, next_seq_++, slot});
  }

  Nanos arrive(Nanos& channel, Nanos base) {
    Nanos t = now_ + base;
    if (cfg_.latency.jitter > 0) {
      t += static_cast<Nanos>(rng_.exponential(1.0 / static_cast<double>(cfg_.latency.jitter)));
    }
    return channel = std::max(channel, t);
  }

  void handle(const Packet& p) {
    engine_.set_now(now_);
    feed_.on_packet(p.bytes);
  }
  void handle(const ExecReport& r) {
    engine_.set_now(now_);
    engine_.on_exec(r);
    max_position_ = std::max<std::int64_t>(max_position_, std::llabs(engine_.position(r.symbol)));
  }
  void handle(const OrderRequest& r) {
    exchange_.submit(r, now_);
    exchange_.flush();
  }
  void handle(const CancelRequest& c) {
    exchange_.cancel(c.symbol, c.id, now_);
    exchange_.flush();
  }
  void handle(const Timer&) {
    engine_.set_now(now_);
    engine_.on_timer();
    schedule(now_ + cfg_.timer, Timer{});
  }
  void handle(const Sample&) {
    curve_.push_back({static_cast<double>(now_) * 1e-9, engine_.pnl(), engine_.mark(0),
                      engine_.position(0)});
    schedule(now_ + cfg_.sample, Sample{});
  }
  void handle(const Markout& m) {
    const OrderBook& b = exchange_.book(m.symbol);
    if (!b.two_sided()) return;
    markout_sum_[m.horizon] += sign(m.side) * (b.mid() - static_cast<double>(m.price)) * m.qty;
    markout_qty_[m.horizon] += m.qty;
  }

  BacktestResult finish() {
    BacktestResult r;
    r.pnl = engine_.pnl();
    std::uint64_t maker = 0;
    for (std::size_t s = 0; s < engine_.symbols(); ++s) {
      const Position& p = engine_.position_detail(static_cast<SymbolId>(s));
      r.fees += p.fees();
      r.fills += p.fills();
      r.volume += p.volume();
      maker += p.maker_volume();
    }
    r.maker_share = r.volume ? static_cast<double>(maker) / static_cast<double>(r.volume) : 0;
    r.max_abs_position = max_position_;
    for (std::size_t h = 0; h < kMarkoutHorizons.size(); ++h) {
      if (markout_qty_[h] > 0) r.markout[h] = markout_sum_[h] / static_cast<double>(markout_qty_[h]);
    }
    double peak = 0;
    for (const EquityPoint& p : curve_) {
      peak = std::max(peak, p.pnl);
      r.max_drawdown = std::max(r.max_drawdown, peak - p.pnl);
    }
    r.minute_sharpe = sharpe();
    r.orders = engine_.stats().orders_sent;
    r.cancels = engine_.stats().cancels_sent;
    for (std::size_t i = 1; i < engine_.stats().risk.size(); ++i) {
      r.risk_rejects += engine_.stats().risk[i];
    }
    r.market_messages = exchange_.messages();
    r.market_trades = exchange_.trades();
    r.book_errors = engine_.books().errors();
    r.killed = engine_.risk().killed();
    r.curve = std::move(curve_);
    return r;
  }

  [[nodiscard]] double sharpe() const {
    const auto stride = static_cast<std::size_t>(std::max<Nanos>(1, 60 * kSecond / cfg_.sample));
    double sum = 0, sq = 0, prev = 0;
    std::size_t n = 0;
    for (std::size_t i = stride - 1; i < curve_.size(); i += stride) {
      const double d = curve_[i].pnl - prev;
      prev = curve_[i].pnl;
      sum += d;
      sq += d * d;
      ++n;
    }
    if (n < 2) return 0;
    const auto count = static_cast<double>(n);
    const double var = (sq - sum * sum / count) / (count - 1);
    return var > 0 ? sum / count / std::sqrt(var) : 0;
  }

  BacktestConfig cfg_;
  Rng rng_;
  Nanos now_{0};
  Exchange<Backtest> exchange_;
  MarketSimulator market_;
  Engine engine_;
  mold::SequencedFeed<Engine> feed_;

  std::priority_queue<Entry, std::vector<Entry>, std::greater<>> queue_;
  std::vector<Event> events_;
  std::vector<std::uint32_t> free_;
  std::uint64_t next_seq_{0};
  Nanos md_channel_{0};
  Nanos order_channel_{0};
  Nanos report_channel_{0};

  std::vector<EquityPoint> curve_;
  std::int64_t max_position_{0};
  std::array<double, kMarkoutHorizons.size()> markout_sum_{};
  std::array<std::uint64_t, kMarkoutHorizons.size()> markout_qty_{};
};

}  // namespace hft
