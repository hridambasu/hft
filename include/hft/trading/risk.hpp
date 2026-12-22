#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <string_view>

#include "hft/core/types.hpp"

namespace hft {

struct RiskLimits {
  Qty max_order_qty{1'000};
  double max_order_notional{250'000.0};  // dollars
  std::int64_t max_position{2'000};      // shares per symbol, counting working orders
  Price price_collar{100};               // max ticks through the reference price
  std::uint32_t max_open_orders{64};
  double max_orders_per_second{2'000.0};
  double burst{200.0};
  double max_loss{5'000.0};              // dollars; breaching it trips the kill switch
};

enum class RiskResult : std::uint8_t {
  Ok,
  Killed,
  OrderQty,
  Notional,
  Position,
  PriceCollar,
  NoReference,
  OpenOrders,
  RateLimit,
};

[[nodiscard]] constexpr std::string_view to_string(RiskResult r) noexcept {
  switch (r) {
    case RiskResult::Ok: return "ok";
    case RiskResult::Killed: return "killed";
    case RiskResult::OrderQty: return "order-qty";
    case RiskResult::Notional: return "notional";
    case RiskResult::Position: return "position";
    case RiskResult::PriceCollar: return "price-collar";
    case RiskResult::NoReference: return "no-reference";
    case RiskResult::OpenOrders: return "open-orders";
    case RiskResult::RateLimit: return "rate-limit";
  }
  return "?";
}

// Allows `rate` actions per second on average and `burst` at once. Refills
// lazily from the timestamp, so no timer is needed.
class TokenBucket {
 public:
  TokenBucket(double rate, double burst) noexcept
      : per_ns_(rate * 1e-9), burst_(burst), tokens_(burst) {}

  [[nodiscard]] bool try_take(Nanos now) noexcept {
    if (now > last_) {
      tokens_ = std::min(burst_, tokens_ + static_cast<double>(now - last_) * per_ns_);
      last_ = now;
    }
    if (tokens_ < 1.0) return false;
    tokens_ -= 1.0;
    return true;
  }

 private:
  double per_ns_;
  double burst_;
  double tokens_;
  Nanos last_{0};
};

// Exposure in one symbol at the moment an order is checked.
struct Exposure {
  std::int64_t position{0};
  std::int64_t open_buy{0};
  std::int64_t open_sell{0};
  Price reference{0};  // last good mid in ticks, 0 if there is none
};

// Pre-trade checks. They run inline on every order and are all arithmetic on
// values already in cache. Cancels are never checked: reducing risk must always
// be possible.
class RiskManager {
 public:
  explicit RiskManager(const RiskLimits& limits) noexcept
      : limits_(limits), bucket_(limits.max_orders_per_second, limits.burst) {}

  [[nodiscard]] RiskResult check(const OrderRequest& r, const Exposure& e,
                                 std::uint32_t open_orders, Nanos now) noexcept {
    if (killed_) [[unlikely]] return RiskResult::Killed;
    if (r.qty == 0 || r.qty > limits_.max_order_qty) return RiskResult::OrderQty;
    if (e.reference <= 0) return RiskResult::NoReference;

    const Price px = r.type == OrderType::Market ? e.reference : r.price;
    if (static_cast<double>(px) * kTickDollars * r.qty > limits_.max_order_notional) {
      return RiskResult::Notional;
    }
    // Only the aggressive direction is dangerous: paying far above the market or
    // selling far below it. Passive orders away from the touch are harmless.
    if ((px - e.reference) * sign(r.side) > limits_.price_collar) return RiskResult::PriceCollar;

    // Worst case: every working order on this side fills, and none on the other.
    const std::int64_t worst = r.side == Side::Buy ? e.position + e.open_buy + r.qty
                                                   : -(e.position - e.open_sell - r.qty);
    if (worst > limits_.max_position) return RiskResult::Position;
    if (open_orders >= limits_.max_open_orders) return RiskResult::OpenOrders;
    if (!bucket_.try_take(now)) return RiskResult::RateLimit;
    return RiskResult::Ok;
  }

  // Trips the kill switch when total P&L falls through the loss limit. Returns
  // true only on the transition, so the caller cancels everything exactly once.
  [[nodiscard]] bool on_pnl(double dollars) noexcept {
    if (killed_ || dollars > -limits_.max_loss) return false;
    killed_ = true;
    return true;
  }

  // Latches: only a human restart clears it.
  void kill() noexcept { killed_ = true; }
  [[nodiscard]] bool killed() const noexcept { return killed_; }
  [[nodiscard]] const RiskLimits& limits() const noexcept { return limits_; }

 private:
  RiskLimits limits_;
  TokenBucket bucket_;
  bool killed_{false};
};

}  // namespace hft
