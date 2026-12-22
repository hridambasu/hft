#pragma once

#include <array>
#include <cmath>
#include <cstdint>
#include <vector>

#include "hft/strategy/execution.hpp"
#include "hft/strategy/signals.hpp"
#include "hft/trading/engine.hpp"

namespace hft {

// Short-horizon price prediction from order flow.
//
// Three features feed an online regression whose target is the mid move over the
// next `horizon`:
//   signed trade count       large orders are worked in pieces, so recent
//                            aggression in one direction tends to continue
//   order flow imbalance     net change in size at the best bid and ask
//   microprice minus mid     which side of the touch is about to run out
//
// A sample is only learned from once its horizon has passed, so the model never
// sees the future. It takes liquidity when the predicted move pays for the
// spread and the fees with something left over, and otherwise stays out.
class OrderFlowTaker {
 public:
  struct Params {
    SymbolId symbol{0};
    Qty lot{100};
    std::int64_t max_position{500};
    Nanos horizon{10 * kSecond};
    Nanos memory{3 * kSecond};  // half-life of the flow features
    Nanos sample_every{250 * kMilli};
    double min_edge{0.75};      // ticks beyond costs
    std::uint64_t min_samples{1'200};
  };

  OrderFlowTaker() : OrderFlowTaker(Params{}) {}
  explicit OrderFlowTaker(const Params& p)
      : p_(p), trades_(p.memory), touch_(p.memory), pending_(kPending) {}

  template <class Ctx>
  void on_book(Ctx& ctx, SymbolId sym) {
    if (sym != p_.symbol) return;
    const OrderBook& b = ctx.book(sym);
    if (!b.two_sided()) return;
    touch_.add(imbalance_.update(b) / 1000.0, ctx.now());

    const Features x{trades_.at(ctx.now()), touch_.at(ctx.now()), b.microprice() - b.mid()};
    learn(ctx.now(), b.mid(), x);
    if (model_.count() < p_.min_samples || !ctx.idle(sym)) return;

    const double move = model_.predict(x);
    const std::int64_t pos = ctx.position(sym);
    const double half_spread = 0.5 * static_cast<double>(b.ask() - b.bid());
    const double cost = half_spread + ctx.fees().taker;

    if (std::abs(move) > cost + p_.min_edge) {
      const std::int64_t target = move > 0 ? p_.max_position : -p_.max_position;
      if (target != pos) {
        take_towards(ctx, sym, target, p_.lot);
        entered_ = ctx.now();
      }
    } else if (pos != 0 && ctx.now() - entered_ > p_.horizon) {
      take_towards(ctx, sym, 0, static_cast<Qty>(p_.max_position));  // prediction expired
    }
  }
  template <class Ctx>
  void on_trade(Ctx& ctx, const TradePrint& t) {
    // One aggressive order can print against many resting orders. Count it once,
    // or a single sweep would outweigh a steady stream of small trades.
    if (t.symbol != p_.symbol || t.ts == last_trade_) return;
    last_trade_ = t.ts;
    trades_.add(sign(t.aggressor), ctx.now());
  }
  template <class Ctx>
  void on_fill(Ctx&, const ExecReport&) {}
  template <class Ctx>
  void on_timer(Ctx&) {}

  // Out-of-sample R^2 of the predictions made so far.
  [[nodiscard]] double r_squared() const noexcept { return total_ > 0 ? 1.0 - residual_ / total_ : 0; }

 private:
  using Features = RecursiveLeastSquares<3>::Vec;
  struct Sample {
    Nanos at;
    double mid;
    double predicted;
    Features x;
  };
  static constexpr std::size_t kPending = 256;

  void learn(Nanos now, double mid, const Features& x) {
    while (head_ != tail_ && now - pending_[head_ % kPending].at >= p_.horizon) {
      const Sample& s = pending_[head_ % kPending];
      const double move = mid - s.mid;
      if (model_.count() >= p_.min_samples) {
        total_ += move * move;
        residual_ += (move - s.predicted) * (move - s.predicted);
      }
      model_.update(s.x, move);
      ++head_;
    }
    if (now - last_sample_ < p_.sample_every || tail_ - head_ == kPending) return;
    pending_[tail_++ % kPending] = {now, mid, model_.predict(x), x};
    last_sample_ = now;
  }

  Params p_;
  OrderFlowImbalance imbalance_;
  DecayingSum trades_;
  DecayingSum touch_;
  RecursiveLeastSquares<3> model_{0.9999};
  std::vector<Sample> pending_;
  std::size_t head_{0};
  std::size_t tail_{0};
  Nanos last_trade_{-1};
  Nanos last_sample_{0};
  Nanos entered_{0};
  double total_{0};
  double residual_{0};
};

}  // namespace hft
