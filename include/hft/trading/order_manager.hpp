#pragma once

#include <cassert>
#include <cstdint>
#include <vector>

#include "hft/core/flat_map.hpp"
#include "hft/core/object_pool.hpp"
#include "hft/core/types.hpp"

namespace hft {

enum class OrderState : std::uint8_t { PendingNew, Live, PendingCancel };

struct WorkingOrder {
  OrderId id{};
  Price price{};
  Nanos sent_at{};
  Qty qty{};
  Qty leaves{};
  SymbolId symbol{};
  Side side{Side::Buy};
  OrderState state{OrderState::PendingNew};
};

// Client-side view of our own orders. An order counts towards exposure from the
// moment it is sent until the exchange confirms it is gone. In between, a cancel
// is only a request: the order can still fill, and fills are always believed.
class OrderManager {
 public:
  OrderManager(std::size_t symbols, std::uint32_t capacity)
      : pool_(capacity), index_(capacity), open_(symbols) {}

  bool add(const OrderRequest& r, Nanos now) {
    const std::uint32_t h = pool_.acquire();
    if (h == ObjectPool<WorkingOrder>::kNull) return false;
    index_.insert(r.id, h);
    pool_[h] = {r.id, r.price, now, r.qty, r.qty, r.symbol, r.side, OrderState::PendingNew};
    exposure(r.symbol, r.side) += r.qty;
    return true;
  }

  // Marks an order as being cancelled. False if it is unknown or a cancel is
  // already in flight.
  bool begin_cancel(OrderId id) noexcept {
    WorkingOrder* o = find_mutable(id);
    if (o == nullptr || o->state == OrderState::PendingCancel) return false;
    o->state = OrderState::PendingCancel;
    return true;
  }

  // Applies an execution report. False if it refers to an order we don't know.
  bool on_exec(const ExecReport& r) noexcept {
    WorkingOrder* o = find_mutable(r.id);
    if (o == nullptr) return false;
    switch (r.type) {
      case ExecType::Accepted:
        if (o->state == OrderState::PendingNew) o->state = OrderState::Live;
        break;
      case ExecType::Filled:
        exposure(o->symbol, o->side) -= r.qty;
        o->leaves -= r.qty;
        if (o->leaves == 0) erase(r.id);
        break;
      case ExecType::Rejected:
        // "Unknown order" answers a cancel that lost the race to a fill or an
        // earlier cancel. Either way the order is dead at the exchange.
      case ExecType::Canceled:
        exposure(o->symbol, o->side) -= o->leaves;
        erase(r.id);
        break;
      case ExecType::Replaced:
        break;  // this client uses cancel + new
    }
    return true;
  }

  [[nodiscard]] const WorkingOrder* find(OrderId id) const noexcept {
    const std::uint32_t h = index_.find(id);
    return h == FlatMap::kNotFound ? nullptr : &pool_[h];
  }

  [[nodiscard]] std::int64_t open_qty(SymbolId sym, Side side) const noexcept {
    return open_[sym].qty[static_cast<std::size_t>(side)];
  }
  [[nodiscard]] bool idle(SymbolId sym) const noexcept {
    return open_qty(sym, Side::Buy) == 0 && open_qty(sym, Side::Sell) == 0;
  }
  [[nodiscard]] std::uint32_t open_orders() const noexcept { return pool_.in_use(); }

  // Ids of every working order. Allocates; used by the kill switch only.
  [[nodiscard]] std::vector<OrderId> all_ids() const {
    std::vector<OrderId> ids;
    for (std::uint32_t h = 0; h < pool_.capacity(); ++h) {
      if (pool_[h].id != 0 && index_.find(pool_[h].id) == h) ids.push_back(pool_[h].id);
    }
    return ids;
  }

 private:
  struct Open {
    std::int64_t qty[2]{0, 0};
  };

  WorkingOrder* find_mutable(OrderId id) noexcept {
    const std::uint32_t h = index_.find(id);
    return h == FlatMap::kNotFound ? nullptr : &pool_[h];
  }
  std::int64_t& exposure(SymbolId sym, Side side) noexcept {
    return open_[sym].qty[static_cast<std::size_t>(side)];
  }
  void erase(OrderId id) noexcept {
    const std::uint32_t h = index_.find(id);
    index_.erase(id);
    pool_[h].id = 0;
    pool_.release(h);
  }

  ObjectPool<WorkingOrder> pool_;
  FlatMap index_;
  std::vector<Open> open_;
};

}  // namespace hft
