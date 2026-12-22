#pragma once

#include <algorithm>
#include <cstdint>
#include <cstdlib>

#include "hft/core/types.hpp"
#include "hft/trading/order_manager.hpp"

namespace hft {

// Keeps one passive order at a wanted price. Does nothing when the working order
// is already there, because cancelling it would give up queue position. A quantity
// of zero means "no order".
class PassiveOrder {
 public:
  template <class Ctx>
  void update(Ctx& ctx, SymbolId sym, Side side, Price want, Qty qty) {
    const WorkingOrder* o = id_ != 0 ? ctx.order(id_) : nullptr;
    if (o == nullptr) {
      id_ = qty > 0 ? ctx.send(sym, side, want, qty, TimeInForce::Day, true) : 0;
      return;
    }
    // While a cancel is in flight the old order can still fill, so wait for the
    // confirmation before sending its replacement.
    if (o->state == OrderState::PendingCancel) return;
    if (qty == 0 || o->price != want) ctx.cancel(id_);
  }

  // Price of the live order, or 0 if there is none that can be kept.
  template <class Ctx>
  [[nodiscard]] Price working(const Ctx& ctx) const {
    const WorkingOrder* o = id_ != 0 ? ctx.order(id_) : nullptr;
    return o != nullptr && o->state != OrderState::PendingCancel ? o->price : 0;
  }

 private:
  OrderId id_{0};
};

// Moves a position to a target with immediate-or-cancel orders at the touch, one
// at a time. Calling it again is always safe: it acts on what actually filled,
// so a missed leg is retried instead of being assumed done.
template <class Ctx>
void take_towards(Ctx& ctx, SymbolId sym, std::int64_t target, Qty clip) {
  if (!ctx.idle(sym) || !ctx.book(sym).two_sided()) return;
  const std::int64_t diff = target - ctx.position(sym);
  if (diff == 0) return;
  const Side side = diff > 0 ? Side::Buy : Side::Sell;
  const auto& book = ctx.book(sym);
  const auto qty = std::min({static_cast<std::uint64_t>(std::llabs(diff)),
                             book.best_qty(opposite(side)), static_cast<std::uint64_t>(clip)});
  ctx.send(sym, side, book.best(opposite(side)), static_cast<Qty>(qty), TimeInForce::IOC);
}

}  // namespace hft
