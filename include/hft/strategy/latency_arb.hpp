#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdlib>

#include "hft/strategy/execution.hpp"
#include "hft/trading/engine.hpp"

namespace hft {

// Cross-venue arbitrage: one stock listed on a fast and a slow venue.
//
// When the fast venue's bid is above the slow venue's ask by more than two
// taker fees, buy on the slow venue and sell on the fast one (and the reverse).
// The profit is locked in only if both legs fill, and the slow leg is a race
// against everyone else who saw the same tick.
class LatencyArb {
 public:
  struct Params {
    SymbolId fast{0};
    SymbolId slow{2};
    Qty clip{200};
    std::int64_t max_position{1'000};  // gross per venue
    double min_edge{0.30};             // ticks per share after fees
    Nanos leg_timeout{2 * kMilli};     // longest an unhedged leg may stay open
  };

  LatencyArb() : LatencyArb(Params{}) {}
  explicit LatencyArb(const Params& p) : p_(p) {}

  template <class Ctx>
  void on_book(Ctx& ctx, SymbolId sym) {
    if (sym != p_.fast && sym != p_.slow) return;
    if (!ctx.idle(p_.fast) || !ctx.idle(p_.slow)) return;
    const OrderBook& f = ctx.book(p_.fast);
    const OrderBook& s = ctx.book(p_.slow);
    if (!f.two_sided() || !s.two_sided()) return;

    if (ctx.position(p_.fast) + ctx.position(p_.slow) != 0) {
      hedge(ctx);
      return;
    }
    unhedged_since_ = 0;
    const double cost = 2 * ctx.fees().taker + p_.min_edge;
    if (static_cast<double>(f.bid() - s.ask()) > cost) {
      fire(ctx, Side::Buy);
    } else if (static_cast<double>(s.bid() - f.ask()) > cost) {
      fire(ctx, Side::Sell);
    }
  }
  template <class Ctx>
  void on_trade(Ctx&, const TradePrint&) {}
  template <class Ctx>
  void on_fill(Ctx&, const ExecReport&) {}
  template <class Ctx>
  void on_timer(Ctx& ctx) {
    on_book(ctx, p_.slow);
  }

 private:
  template <class Ctx>
  void fire(Ctx& ctx, Side slow_side) {
    const OrderBook& f = ctx.book(p_.fast);
    const OrderBook& s = ctx.book(p_.slow);
    const Side fast_side = opposite(slow_side);
    const std::int64_t room = p_.max_position - ctx.position(p_.slow) * sign(slow_side);
    const auto qty = std::min({s.best_qty(fast_side), f.best_qty(slow_side),
                               static_cast<std::uint64_t>(p_.clip),
                               static_cast<std::uint64_t>(std::max<std::int64_t>(room, 0))});
    if (qty == 0) return;
    // The slow leg goes first: it is the one that will be gone.
    const OrderId first = ctx.send(p_.slow, slow_side, s.best(fast_side), static_cast<Qty>(qty),
                                   TimeInForce::IOC);
    if (first != 0) {
      ctx.send(p_.fast, fast_side, f.best(slow_side), static_cast<Qty>(qty), TimeInForce::IOC);
    }
  }

  // One leg filled and the other missed. Give prices a moment to come back in
  // line, then flatten on the fast venue whatever the price.
  template <class Ctx>
  void hedge(Ctx& ctx) {
    if (unhedged_since_ == 0) unhedged_since_ = ctx.now();
    if (ctx.now() - unhedged_since_ < p_.leg_timeout) return;
    take_towards(ctx, p_.fast, -ctx.position(p_.slow), static_cast<Qty>(p_.max_position));
  }

  Params p_;
  Nanos unhedged_since_{0};
};

}  // namespace hft
