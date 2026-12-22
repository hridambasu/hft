#pragma once

#include <array>
#include <cmath>
#include <concepts>
#include <cstdint>
#include <vector>

#include "hft/md/book_builder.hpp"
#include "hft/trading/order_manager.hpp"
#include "hft/trading/position.hpp"
#include "hft/trading/risk.hpp"

namespace hft {

struct EngineConfig {
  std::size_t symbols{3};
  OwnerId owner{1};
  BookConfig book{};
  RiskLimits risk{};
  FeeSchedule fees{};
};

// Carries orders to an exchange: a TCP session when live, a latency-modelled
// queue in simulation.
template <class G>
concept OrderGateway = requires(G g, const OrderRequest& r, SymbolId s, OrderId id) {
  g.send_new(r);
  g.send_cancel(s, id);
};

// One strategy plus everything around it: books, orders, positions and risk.
//
// The engine runs on one thread and does no I/O. Backtest and live trading push
// the same bytes through the same object, which is what makes a backtest say
// anything about live behaviour.
//
// The strategy is a template parameter and calls back into the engine through
// the `ctx` argument, so the path from tick to order has no virtual calls. It
// must provide:
//   void on_book(Ctx&, SymbolId)            a book changed (once per packet)
//   void on_trade(Ctx&, const TradePrint&)  a public trade
//   void on_fill(Ctx&, const ExecReport&)   one of our orders traded
//   void on_timer(Ctx&)                     periodic
template <class Strategy, class Gateway>
class TradingEngine {
 public:
  struct Stats {
    std::uint64_t orders_sent{0};
    std::uint64_t cancels_sent{0};
    std::uint64_t exchange_rejects{0};
    std::uint64_t late_cancels{0};   // the order was already gone when a cancel arrived
    std::uint64_t unknown_execs{0};  // anything else we cannot match: a bug somewhere
    std::array<std::uint64_t, 9> risk{};  // indexed by RiskResult
  };

  TradingEngine(const EngineConfig& cfg, Strategy& strategy, Gateway& gateway)
      : cfg_(cfg),
        strategy_(&strategy),
        gateway_(&gateway),
        builder_(cfg.symbols, cfg.book, *this),
        orders_(cfg.symbols, cfg.risk.max_open_orders + 1),
        risk_(cfg.risk),
        positions_(cfg.symbols),
        marks_(cfg.symbols, 0.0) {
    // Checked here, not on the template parameter: a gateway may own the engine
    // and so still be an incomplete type when the class is named.
    static_assert(OrderGateway<Gateway>);
  }

  TradingEngine(const TradingEngine&) = delete;
  TradingEngine& operator=(const TradingEngine&) = delete;

  // ---- Inputs ------------------------------------------------------------

  void set_now(Nanos now) noexcept { now_ = now; }

  // Handler interface of mold::SequencedFeed. Messages update books; the
  // strategy runs once at packet end, when they are consistent again.
  void on_message(Bytes msg) { builder_.on_message(msg); }
  void on_packet_end() {
    if (builder_.errors() > 0 && !risk_.killed()) [[unlikely]] {
      kill();  // a book that disagrees with the feed must not be traded on
    }
    builder_.drain_dirty([this](SymbolId s) {
      const OrderBook& b = builder_.book(s);
      if (b.two_sided()) marks_[s] = b.mid();
      if (active()) strategy_->on_book(*this, s);
    });
  }

  void on_exec(const ExecReport& r) {
    const bool late_cancel = r.type == ExecType::Rejected && r.reason == Reason::UnknownOrder;
    const bool known = orders_.on_exec(r);
    if (late_cancel) ++stats_.late_cancels;
    else if (!known) ++stats_.unknown_execs;
    else if (r.type == ExecType::Rejected) ++stats_.exchange_rejects;
    if (r.type != ExecType::Filled) return;
    positions_[r.symbol].on_fill(r.side, r.price, r.qty, r.liquidity, cfg_.fees);
    if (risk_.on_pnl(pnl())) {
      cancel_everything();
      return;
    }
    if (!risk_.killed()) strategy_->on_fill(*this, r);
  }

  void on_timer() {
    if (risk_.on_pnl(pnl())) cancel_everything();
    if (active()) strategy_->on_timer(*this);
  }

  // While paused, books and positions stay current but the strategy sees nothing.
  // Used when market data is known to be old, e.g. while replaying a gap.
  void set_paused(bool paused) noexcept { paused_ = paused; }

  // Stops trading for good and pulls every working order.
  void kill() {
    risk_.kill();
    cancel_everything();
  }

  void on_trade_print(const TradePrint& t) {
    if (active()) strategy_->on_trade(*this, t);
  }

  // ---- Strategy API ------------------------------------------------------

  [[nodiscard]] Nanos now() const noexcept { return now_; }
  [[nodiscard]] const OrderBook& book(SymbolId s) const noexcept { return builder_.book(s); }
  [[nodiscard]] std::int64_t position(SymbolId s) const noexcept { return positions_[s].shares(); }
  [[nodiscard]] const FeeSchedule& fees() const noexcept { return cfg_.fees; }
  [[nodiscard]] bool idle(SymbolId s) const noexcept { return orders_.idle(s); }
  [[nodiscard]] std::int64_t open_qty(SymbolId s, Side side) const noexcept {
    return orders_.open_qty(s, side);
  }
  [[nodiscard]] const WorkingOrder* order(OrderId id) const noexcept { return orders_.find(id); }

  // Returns the order id, or 0 if risk refused the order.
  OrderId send(SymbolId sym, Side side, Price price, Qty qty, TimeInForce tif = TimeInForce::Day,
               bool post_only = false) {
    OrderRequest r{.id = make_order_id(cfg_.owner, next_token_), .price = price, .qty = qty,
                   .symbol = sym, .side = side, .tif = tif, .post_only = post_only};
    const Exposure e{positions_[sym].shares(), orders_.open_qty(sym, Side::Buy),
                     orders_.open_qty(sym, Side::Sell),
                     static_cast<Price>(std::llround(marks_[sym]))};
    const RiskResult verdict = risk_.check(r, e, orders_.open_orders(), now_);
    ++stats_.risk[static_cast<std::size_t>(verdict)];
    if (verdict != RiskResult::Ok) return 0;
    ++next_token_;
    orders_.add(r, now_);
    gateway_->send_new(r);
    ++stats_.orders_sent;
    return r.id;
  }

  bool cancel(OrderId id) {
    if (!orders_.begin_cancel(id)) return false;
    gateway_->send_cancel(orders_.find(id)->symbol, id);
    ++stats_.cancels_sent;
    return true;
  }

  // ---- Reporting ---------------------------------------------------------

  // Total P&L in dollars after fees, marked to the last two-sided mid.
  [[nodiscard]] double pnl() const noexcept {
    double total = 0;
    for (std::size_t i = 0; i < positions_.size(); ++i) total += positions_[i].pnl(marks_[i]);
    return total;
  }
  [[nodiscard]] double mark(SymbolId s) const noexcept { return marks_[s]; }
  [[nodiscard]] const Position& position_detail(SymbolId s) const noexcept { return positions_[s]; }
  [[nodiscard]] std::size_t symbols() const noexcept { return positions_.size(); }
  [[nodiscard]] const Stats& stats() const noexcept { return stats_; }
  [[nodiscard]] const RiskManager& risk() const noexcept { return risk_; }
  [[nodiscard]] const OrderManager& orders() const noexcept { return orders_; }
  [[nodiscard]] const BookBuilder<TradingEngine>& books() const noexcept { return builder_; }
  [[nodiscard]] Strategy& strategy() noexcept { return *strategy_; }

 private:
  [[nodiscard]] bool active() const noexcept { return !paused_ && !risk_.killed(); }

  void cancel_everything() {
    for (const OrderId id : orders_.all_ids()) cancel(id);
  }

  EngineConfig cfg_;
  Strategy* strategy_;
  Gateway* gateway_;
  BookBuilder<TradingEngine> builder_;
  OrderManager orders_;
  RiskManager risk_;
  std::vector<Position> positions_;
  std::vector<double> marks_;
  Nanos now_{0};
  std::uint64_t next_token_{1};
  bool paused_{false};
  Stats stats_;
};

}  // namespace hft
