#pragma once

#include <cmath>
#include <cstdint>

#include "hft/strategy/execution.hpp"
#include "hft/strategy/signals.hpp"
#include "hft/trading/engine.hpp"

namespace hft {

// Statistical arbitrage on a cointegrated pair.
//
// A Kalman filter tracks y = alpha + beta * x. When y is unusually rich against
// the fitted line, sell y and buy beta shares of x, and unwind when the gap
// closes. An entry needs two things: a deviation that is large in standard
// deviations, and one that is large in ticks compared with crossing four
// spreads and paying four fees.
class PairsTrader {
 public:
  struct Params {
    SymbolId x{0};
    SymbolId y{1};
    std::int64_t size{500};  // shares of y
    Qty clip{500};
    double enter_z{2.0};
    double exit_z{0.0};
    double min_edge{1.5};    // ticks beyond the estimated round-trip cost
    std::uint64_t warmup{600};
  };

  PairsTrader() : PairsTrader(Params{}) {}
  explicit PairsTrader(const Params& p) : p_(p), filter_(KalmanHedge::Params{}) {}

  template <class Ctx>
  void on_book(Ctx& ctx, SymbolId sym) {
    if (sym == p_.x || sym == p_.y) rebalance(ctx);
  }
  template <class Ctx>
  void on_trade(Ctx&, const TradePrint&) {}
  template <class Ctx>
  void on_fill(Ctx&, const ExecReport&) {}

  template <class Ctx>
  void on_timer(Ctx& ctx) {
    const OrderBook& bx = ctx.book(p_.x);
    const OrderBook& by = ctx.book(p_.y);
    if (!bx.two_sided() || !by.two_sided()) return;
    if (origin_x_ == 0) {  // centring removes the near-collinearity of [1, x]
      origin_x_ = bx.mid();
      origin_y_ = by.mid();
    }
    const double dev = filter_.update(bx.mid() - origin_x_, by.mid() - origin_y_);
    const double sd = spread_.stdev();
    spread_.add(dev);
    if (spread_.count() < p_.warmup || sd <= 0) return;

    const double z = dev / sd;
    const double beta = filter_.beta();
    const double fee = ctx.fees().taker;
    const double round_trip = static_cast<double>(by.ask() - by.bid()) + 2 * fee +
                              std::abs(beta) * (static_cast<double>(bx.ask() - bx.bid()) + 2 * fee);
    if (direction_ == 0) {
      if (std::abs(z) > p_.enter_z && std::abs(dev) > round_trip + p_.min_edge) {
        direction_ = z > 0 ? -1 : 1;
        entry_beta_ = beta;  // hold the hedge fixed so the position is not churned
      }
    } else if (z * direction_ > -p_.exit_z) {
      direction_ = 0;
    }
    rebalance(ctx);
  }

  [[nodiscard]] double beta() const noexcept { return filter_.beta(); }

 private:
  template <class Ctx>
  void rebalance(Ctx& ctx) {
    const std::int64_t want_y = direction_ * p_.size;
    const auto want_x = static_cast<std::int64_t>(
        std::llround(-entry_beta_ * static_cast<double>(direction_ * p_.size)));
    take_towards(ctx, p_.y, want_y, p_.clip);
    take_towards(ctx, p_.x, want_x, p_.clip);
  }

  Params p_;
  KalmanHedge filter_;
  EwmaStats spread_{1200.0};
  double origin_x_{0};
  double origin_y_{0};
  double entry_beta_{1};
  int direction_{0};  // +1 long y / short x, -1 the reverse, 0 flat
};

}  // namespace hft
