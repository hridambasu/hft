#pragma once

#include <algorithm>
#include <cstdint>
#include <cstdlib>

#include "hft/strategy/execution.hpp"
#include "hft/trading/engine.hpp"

namespace hft {

// TWAP execution of a parent order.
//
// The schedule is a straight line from zero to `quantity` over `duration`. Child
// orders rest at the touch to earn the spread, and the algorithm crosses only
// when it has fallen more than `tolerance` shares behind schedule.
//
// Two quality measures: implementation shortfall against the arrival price,
// which includes whatever the market did meanwhile, and slippage against the
// time-weighted mid, which isolates what the algorithm itself cost.
class Twap {
 public:
  struct Params {
    SymbolId symbol{0};
    Side side{Side::Buy};
    std::int64_t quantity{20'000};
    Nanos start_after{10 * kSecond};
    Nanos duration{1'800 * kSecond};
    Qty child{100};
    std::int64_t tolerance{300};
  };

  Twap() : Twap(Params{}) {}
  explicit Twap(const Params& p) : p_(p) {}

  template <class Ctx>
  void on_book(Ctx& ctx, SymbolId sym) {
    if (sym == p_.symbol) work(ctx);
  }
  template <class Ctx>
  void on_trade(Ctx&, const TradePrint&) {}
  template <class Ctx>
  void on_fill(Ctx& ctx, const ExecReport& r) {
    done_ += r.qty;
    paid_ticks_ += static_cast<std::int64_t>(r.qty) * r.price;
    work(ctx);
  }
  template <class Ctx>
  void on_timer(Ctx& ctx) {
    work(ctx);
    if (arrival_ > 0 && done_ < p_.quantity) {
      mid_sum_ += ctx.mark(p_.symbol);
      ++mid_count_;
    }
  }

  [[nodiscard]] std::int64_t executed() const noexcept { return done_; }
  [[nodiscard]] std::int64_t quantity() const noexcept { return p_.quantity; }
  [[nodiscard]] double arrival_price() const noexcept { return arrival_ * kTickDollars; }
  [[nodiscard]] double average_price() const noexcept {
    return done_ ? static_cast<double>(paid_ticks_) / static_cast<double>(done_) * kTickDollars : 0;
  }
  // Both in basis points before fees; positive means worse than the benchmark.
  [[nodiscard]] double shortfall_bps() const noexcept { return cost_bps(arrival_); }
  [[nodiscard]] double twap_slippage_bps() const noexcept {
    return cost_bps(mid_count_ ? mid_sum_ / static_cast<double>(mid_count_) : 0);
  }

 private:
  [[nodiscard]] double cost_bps(double benchmark) const noexcept {
    if (done_ == 0 || benchmark <= 0) return 0;
    const double avg = static_cast<double>(paid_ticks_) / static_cast<double>(done_);
    return sign(p_.side) * (avg - benchmark) / benchmark * 1e4;
  }

  template <class Ctx>
  void work(Ctx& ctx) {
    const OrderBook& b = ctx.book(p_.symbol);
    if (!b.two_sided()) return;
    if (first_seen_ == 0) first_seen_ = ctx.now();
    const Nanos elapsed = ctx.now() - first_seen_ - p_.start_after;
    if (elapsed < 0) return;
    if (arrival_ == 0) arrival_ = b.mid();

    const std::int64_t remaining = p_.quantity - done_;
    const double fraction =
        std::min(1.0, static_cast<double>(elapsed) / static_cast<double>(p_.duration));
    const auto scheduled =
        static_cast<std::int64_t>(fraction * static_cast<double>(p_.quantity));
    const std::int64_t behind = scheduled - done_;
    const bool must_cross = remaining > 0 && (behind > p_.tolerance || fraction >= 1.0);

    if (must_cross) {
      child_.update(ctx, p_.symbol, p_.side, 0, 0);
      const std::int64_t needed = fraction >= 1.0 ? remaining : behind;
      const std::int64_t qty = std::min<std::int64_t>(needed, 5 * p_.child);
      take_towards(ctx, p_.symbol, ctx.position(p_.symbol) + sign(p_.side) * qty,
                   static_cast<Qty>(qty));
      return;
    }
    // At most one child ahead of the line, otherwise a fast fill streak would
    // front-load the order.
    const bool due = behind > -static_cast<std::int64_t>(p_.child);
    const std::int64_t qty = due ? std::min<std::int64_t>(remaining, p_.child) : 0;
    child_.update(ctx, p_.symbol, p_.side, b.best(p_.side), static_cast<Qty>(qty));
  }

  Params p_;
  PassiveOrder child_;
  std::int64_t done_{0};
  std::int64_t paid_ticks_{0};
  double arrival_{0};
  double mid_sum_{0};
  std::uint64_t mid_count_{0};
  Nanos first_seen_{0};
};

}  // namespace hft
