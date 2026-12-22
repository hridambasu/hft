#pragma once

#include <algorithm>
#include <cstdint>
#include <vector>

#include "hft/book/order_book.hpp"
#include "hft/core/types.hpp"

namespace hft {

// Price-time priority matching for one symbol.
//
// Supports limit and market orders, Day / IOC / FOK, post-only, cancel, replace
// and self-trade prevention (the resting order is cancelled, the incoming one
// carries on).
//
// Output goes to a Listener resolved at compile time, so callbacks inline:
//   void on_exec(const ExecReport&);                                   private
//   void on_book_add(SymbolId, uint64_t ref, Side, Qty, Price, Nanos);  public
//   void on_book_execute(SymbolId, uint64_t ref, Qty, uint64_t match, Nanos);
//   void on_book_reduce(SymbolId, uint64_t ref, Qty, Nanos);
//   void on_book_delete(SymbolId, uint64_t ref, Nanos);
//   void on_book_replace(SymbolId, uint64_t old_ref, uint64_t new_ref, Qty, Price, Nanos);
//
// Public events identify orders by an anonymous reference number. The private
// order id contains the owner and never appears on the feed.
template <class Listener>
class MatchingEngine {
 public:
  MatchingEngine(SymbolId symbol, const BookConfig& cfg, Listener& out)
      : symbol_(symbol), book_(cfg), out_(&out) {}

  void submit(const OrderRequest& r, Nanos now) {
    if (const Reason why = validate(r); why != Reason::None) {
      reject(r.id, r.side, r.price, r.qty, why, now);
      return;
    }
    const Price limit = r.type == OrderType::Market ? unbounded(r.side) : r.price;
    if (r.post_only && crosses(r.side, limit)) {
      reject(r.id, r.side, r.price, r.qty, Reason::WouldCross, now);
      return;
    }
    if (r.tif == TimeInForce::FOK && fillable(r.side, limit, r.qty, owner_of(r.id)) < r.qty) {
      reject(r.id, r.side, r.price, r.qty, Reason::FokUnfillable, now);
      return;
    }
    out_->on_exec({.type = ExecType::Accepted, .side = r.side, .symbol = symbol_, .qty = r.qty,
                   .leaves = r.qty, .id = r.id, .price = limit, .ts = now});
    const bool may_rest = r.type == OrderType::Limit && r.tif == TimeInForce::Day;
    execute_and_rest(r.id, r.side, limit, r.qty, may_rest, now);
  }

  void cancel(OrderId id, Nanos now, Reason why = Reason::UserCancel) {
    const OrderBook::Order* o = book_.find(id);
    if (o == nullptr) {
      reject(id, Side::Buy, 0, 0, Reason::UnknownOrder, now);
      return;
    }
    cancel_resting(*o, why, now);
  }

  // Shrinking an order at an unchanged price keeps its place in the queue. Any
  // other change is a cancel plus a new order at the back.
  void replace(OrderId old_id, OrderId new_id, Price price, Qty qty, Nanos now) {
    const OrderBook::Order* o = book_.find(old_id);
    const Reason why = o == nullptr                                      ? Reason::UnknownOrder
                       : owner_of(old_id) != owner_of(new_id)            ? Reason::NotOwner
                       : new_id == old_id || book_.find(new_id) != nullptr ? Reason::DuplicateId
                       : qty == 0                                        ? Reason::BadQty
                       : !book_.in_range(price)                          ? Reason::BadPrice
                                                                         : Reason::None;
    if (why != Reason::None) {
      reject(new_id, o ? o->side : Side::Buy, price, qty, why, now);
      return;
    }
    const Side side = o->side;
    const std::uint64_t old_ref = o->tag;
    out_->on_exec({.type = ExecType::Replaced, .side = side, .symbol = symbol_, .qty = qty,
                   .leaves = qty, .id = new_id, .orig_id = old_id, .price = price, .ts = now});

    if (price == book_.price_of(*o) && qty <= o->qty) {
      const Qty delta = o->qty - qty;
      if (delta > 0) {
        book_.reduce(old_id, delta);
        out_->on_book_reduce(symbol_, old_ref, delta, now);
      }
      book_.rekey(old_id, new_id);
      return;
    }
    book_.remove(old_id);
    if (!crosses(side, price)) {
      const std::uint64_t ref = next_ref_++;
      book_.add(new_id, side, price, qty, owner_of(new_id), ref);
      out_->on_book_replace(symbol_, old_ref, ref, qty, price, now);
      return;
    }
    out_->on_book_delete(symbol_, old_ref, now);
    execute_and_rest(new_id, side, price, qty, true, now);
  }

  // Cancel-on-disconnect. A cold path, so a full scan is fine.
  void cancel_all(OwnerId owner, Nanos now, Reason why = Reason::Disconnect) {
    std::vector<OrderId> ids;
    for (const Side s : {Side::Buy, Side::Sell}) {
      book_.for_each_order(s, [&](const OrderBook::Order& o) {
        if (o.owner == owner) ids.push_back(o.id);
        return true;
      });
    }
    for (const OrderId id : ids) cancel(id, now, why);
  }

  [[nodiscard]] const OrderBook& book() const noexcept { return book_; }
  [[nodiscard]] SymbolId symbol() const noexcept { return symbol_; }

 private:
  [[nodiscard]] Reason validate(const OrderRequest& r) const noexcept {
    if (r.qty == 0) return Reason::BadQty;
    if (r.type == OrderType::Limit && !book_.in_range(r.price)) return Reason::BadPrice;
    if (r.id == 0 || book_.find(r.id) != nullptr) return Reason::DuplicateId;
    if (book_.full()) return Reason::BookFull;
    return Reason::None;
  }

  [[nodiscard]] Price unbounded(Side s) const noexcept {
    return s == Side::Buy ? book_.max_price() : book_.min_price();
  }

  [[nodiscard]] bool crosses(Side s, Price limit) const noexcept {
    const Side opp = opposite(s);
    if (!book_.has(opp)) return false;
    return s == Side::Buy ? limit >= book_.best(opp) : limit <= book_.best(opp);
  }

  // Quantity available to `owner` within `limit`, counting no further than `want`.
  // Own orders are skipped: self-trade prevention would remove them, not fill them.
  [[nodiscard]] std::uint64_t fillable(Side s, Price limit, Qty want, OwnerId owner) const {
    std::uint64_t have = 0;
    book_.for_each_order(opposite(s), [&](const OrderBook::Order& o) {
      const Price p = book_.price_of(o);
      if (s == Side::Buy ? p > limit : p < limit) return false;
      if (o.owner != owner) have += o.qty;
      return have < want;
    });
    return have;
  }

  void execute_and_rest(OrderId id, Side side, Price limit, Qty qty, bool may_rest, Nanos now) {
    const OwnerId owner = owner_of(id);
    while (qty > 0 && crosses(side, limit)) {
      const OrderBook::Order maker = *book_.front(opposite(side));
      if (maker.owner == owner) [[unlikely]] {
        cancel_resting(maker, Reason::SelfTrade, now);
        continue;
      }
      const Price px = book_.price_of(maker);
      const Qty traded = std::min(qty, maker.qty);
      const std::uint64_t match = next_match_++;
      qty -= traded;
      book_.reduce(maker.id, traded);
      out_->on_book_execute(symbol_, maker.tag, traded, match, now);
      out_->on_exec({.type = ExecType::Filled, .liquidity = Liquidity::Maker, .side = maker.side,
                     .symbol = symbol_, .qty = traded, .leaves = maker.qty - traded,
                     .id = maker.id, .price = px, .match_id = match, .ts = now});
      out_->on_exec({.type = ExecType::Filled, .liquidity = Liquidity::Taker, .side = side,
                     .symbol = symbol_, .qty = traded, .leaves = qty, .id = id, .price = px,
                     .match_id = match, .ts = now});
    }
    if (qty == 0) return;
    if (!may_rest) {
      out_->on_exec({.type = ExecType::Canceled, .reason = Reason::IocRemainder, .side = side,
                     .symbol = symbol_, .qty = qty, .id = id, .price = limit, .ts = now});
      return;
    }
    const std::uint64_t ref = next_ref_++;
    book_.add(id, side, limit, qty, owner, ref);
    out_->on_book_add(symbol_, ref, side, qty, limit, now);
  }

  // By value: the order's slot is recycled part-way through.
  void cancel_resting(const OrderBook::Order o, Reason why, Nanos now) {
    const Price px = book_.price_of(o);
    book_.remove(o.id);
    out_->on_book_delete(symbol_, o.tag, now);
    out_->on_exec({.type = ExecType::Canceled, .reason = why, .side = o.side, .symbol = symbol_,
                   .qty = o.qty, .id = o.id, .price = px, .ts = now});
  }

  void reject(OrderId id, Side side, Price price, Qty qty, Reason why, Nanos now) {
    out_->on_exec({.type = ExecType::Rejected, .reason = why, .side = side, .symbol = symbol_,
                   .qty = qty, .id = id, .price = price, .ts = now});
  }

  SymbolId symbol_;
  OrderBook book_;
  Listener* out_;
  std::uint64_t next_ref_{1};
  std::uint64_t next_match_{1};
};

}  // namespace hft
