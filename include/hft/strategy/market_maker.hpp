#pragma once

#include <algorithm>
#include <cmath>

#include "hft/strategy/execution.hpp"
#include "hft/strategy/signals.hpp"
#include "hft/trading/engine.hpp"

namespace hft {

// Inventory-aware market making after Avellaneda and Stoikov (2008).
//
//   reservation price  r = s - q * gamma * sigma^2 * tau
//   half spread        h = gamma * sigma^2 * tau / 2 + ln(1 + gamma / k) / gamma
//
// s is the microprice, q the inventory in lots, sigma the realised volatility
// and k how quickly fill probability falls with distance. A long inventory
// lowers both quotes, so the next fill is more likely to be a sale. The original
// model counts down to a closing time; this one uses a constant horizon tau,
// which suits a session with no fixed end.
class MarketMaker {
 public:
  struct Params {
    SymbolId symbol{0};
    Qty lot{100};
    std::int64_t max_lots{10};
    double gamma{0.05};
    double k{2.5};
    double tau_seconds{5.0};
    Price band{1};  // ticks a quote may sit off its target before it is moved
  };

  MarketMaker() : MarketMaker(Params{}) {}
  explicit MarketMaker(const Params& p) : p_(p) {}

  template <class Ctx>
  void on_book(Ctx& ctx, SymbolId sym) {
    if (sym == p_.symbol) requote(ctx);
  }
  template <class Ctx>
  void on_trade(Ctx&, const TradePrint&) {}
  template <class Ctx>
  void on_fill(Ctx& ctx, const ExecReport&) {
    requote(ctx);  // inventory moved, so the reservation price did too
  }

  template <class Ctx>
  void on_timer(Ctx& ctx) {
    const OrderBook& b = ctx.book(p_.symbol);
    if (!b.two_sided()) return;
    const double mid = b.mid();
    if (last_time_ > 0 && ctx.now() > last_time_) {
      const double dt = static_cast<double>(ctx.now() - last_time_) * 1e-9;
      const double move = mid - last_mid_;
      variance_.add(move * move / dt);
    }
    last_mid_ = mid;
    last_time_ = ctx.now();
    requote(ctx);
  }

  struct Quote {
    double reservation;
    double half_spread;
  };
  [[nodiscard]] static Quote model(const Params& p, double fair, double lots, double sigma2) {
    const double risk = p.gamma * sigma2 * p.tau_seconds;
    return {fair - lots * risk, 0.5 * risk + std::log1p(p.gamma / p.k) / p.gamma};
  }

 private:
  template <class Ctx>
  void requote(Ctx& ctx) {
    const OrderBook& b = ctx.book(p_.symbol);
    if (!b.two_sided() || variance_.count() < kWarmup) {
      bid_.update(ctx, p_.symbol, Side::Buy, 0, 0);
      ask_.update(ctx, p_.symbol, Side::Sell, 0, 0);
      return;
    }
    const double lots = static_cast<double>(ctx.position(p_.symbol)) / p_.lot;
    const Quote q = model(p_, b.microprice(), lots, variance_.mean());

    // Round away from fair value, and never through the other side of the book.
    Price bid = std::min(static_cast<Price>(std::floor(q.reservation - q.half_spread)), b.ask() - 1);
    Price ask = std::max(static_cast<Price>(std::ceil(q.reservation + q.half_spread)), b.bid() + 1);

    // Our own quotes are part of the book that fair value is read from. Without
    // some hysteresis the strategy would chase itself, cancelling and resending
    // on every update and never getting to the front of a queue.
    if (const Price p = bid_.working(ctx); near(p, bid)) bid = p;
    if (const Price p = ask_.working(ctx); near(p, ask)) ask = p;

    const auto limit = static_cast<double>(p_.max_lots);
    bid_.update(ctx, p_.symbol, Side::Buy, bid, lots < limit ? p_.lot : 0);
    ask_.update(ctx, p_.symbol, Side::Sell, ask, lots > -limit ? p_.lot : 0);
  }

  [[nodiscard]] bool near(Price working, Price target) const noexcept {
    return working != 0 && std::llabs(working - target) <= p_.band;
  }

  static constexpr std::uint64_t kWarmup = 50;  // timer ticks

  Params p_;
  EwmaStats variance_{300.0};
  double last_mid_{0};
  Nanos last_time_{0};
  PassiveOrder bid_;
  PassiveOrder ask_;
};

}  // namespace hft
