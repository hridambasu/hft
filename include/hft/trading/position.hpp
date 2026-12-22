#pragma once

#include <cstdint>
#include <cstdlib>

#include "hft/core/types.hpp"

namespace hft {

// Exchange fees in ticks per share. A maker rebate is a negative fee.
struct FeeSchedule {
  double maker{-0.20};
  double taker{0.30};
};

// Cash-based P&L. Cash and shares are exact integers, so P&L cannot drift from
// rounding however many fills arrive; only fees and the final mark are doubles.
class Position {
 public:
  void on_fill(Side side, Price price, Qty qty, Liquidity liq, const FeeSchedule& fees) noexcept {
    const std::int64_t signed_qty = static_cast<std::int64_t>(qty) * sign(side);
    shares_ += signed_qty;
    cash_ticks_ -= signed_qty * price;
    fees_ticks_ += (liq == Liquidity::Maker ? fees.maker : fees.taker) * qty;
    volume_ += qty;
    ++fills_;
    if (liq == Liquidity::Maker) maker_volume_ += qty;
  }

  [[nodiscard]] std::int64_t shares() const noexcept { return shares_; }
  [[nodiscard]] std::uint64_t volume() const noexcept { return volume_; }
  [[nodiscard]] std::uint64_t maker_volume() const noexcept { return maker_volume_; }
  [[nodiscard]] std::uint64_t fills() const noexcept { return fills_; }
  [[nodiscard]] double fees() const noexcept { return fees_ticks_ * kTickDollars; }

  // Dollars, after fees, with open shares marked at `mark` ticks.
  [[nodiscard]] double pnl(double mark) const noexcept {
    return (static_cast<double>(cash_ticks_) + static_cast<double>(shares_) * mark - fees_ticks_) *
           kTickDollars;
  }

 private:
  std::int64_t shares_{0};
  std::int64_t cash_ticks_{0};
  double fees_ticks_{0};
  std::uint64_t volume_{0};
  std::uint64_t maker_volume_{0};
  std::uint64_t fills_{0};
};

}  // namespace hft
