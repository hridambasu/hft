#pragma once

#include <algorithm>
#include <cstdint>
#include <iterator>
#include <list>
#include <map>
#include <unordered_map>
#include <vector>

#include "hft/book/order_book.hpp"
#include "hft/core/types.hpp"

namespace hft::ref {

// A deliberately plain matching engine built from standard containers. It
// shares no code with the real one, so when both are fed the same random orders
// any disagreement is a bug in one of them. The benchmarks also use it as the
// textbook baseline.
class ReferenceEngine {
 public:
  explicit ReferenceEngine(const BookConfig& cfg)
      : min_(cfg.min_price), max_(cfg.min_price + static_cast<Price>(cfg.levels) - 1) {}

  std::vector<ExecReport> reports;

  void submit(const OrderRequest& r) {
    const auto reject = [&](Reason why) {
      reports.push_back({.type = ExecType::Rejected, .reason = why, .side = r.side, .qty = r.qty,
                         .id = r.id, .price = r.price});
    };
    if (r.qty == 0) return reject(Reason::BadQty);
    if (r.type == OrderType::Limit && (r.price < min_ || r.price > max_)) {
      return reject(Reason::BadPrice);
    }
    if (r.id == 0 || where_.contains(r.id)) return reject(Reason::DuplicateId);
    const Price limit = r.type == OrderType::Market ? (r.side == Side::Buy ? max_ : min_) : r.price;
    if (r.post_only && crosses(r.side, limit)) return reject(Reason::WouldCross);
    if (r.tif == TimeInForce::FOK && available(r.side, limit, owner_of(r.id)) < r.qty) {
      return reject(Reason::FokUnfillable);
    }
    reports.push_back({.type = ExecType::Accepted, .side = r.side, .qty = r.qty, .leaves = r.qty,
                       .id = r.id, .price = limit});
    match(r.id, r.side, limit, r.qty, r.type == OrderType::Limit && r.tif == TimeInForce::Day);
  }

  void cancel(OrderId id) {
    const auto it = where_.find(id);
    if (it == where_.end()) {
      reports.push_back({.type = ExecType::Rejected, .reason = Reason::UnknownOrder, .id = id});
      return;
    }
    const auto [side, price, pos] = it->second;
    const Qty qty = pos->qty;
    erase(id);
    reports.push_back({.type = ExecType::Canceled, .reason = Reason::UserCancel, .side = side,
                       .qty = qty, .id = id, .price = price});
  }

  void replace(OrderId old_id, OrderId new_id, Price price, Qty qty) {
    const auto it = where_.find(old_id);
    const bool found = it != where_.end();
    Reason why = Reason::None;
    if (!found) why = Reason::UnknownOrder;
    else if (owner_of(old_id) != owner_of(new_id)) why = Reason::NotOwner;
    else if (where_.contains(new_id)) why = Reason::DuplicateId;
    else if (qty == 0) why = Reason::BadQty;
    else if (price < min_ || price > max_) why = Reason::BadPrice;
    if (why != Reason::None) {
      reports.push_back({.type = ExecType::Rejected, .reason = why,
                         .side = found ? it->second.side : Side::Buy, .qty = qty, .id = new_id,
                         .price = price});
      return;
    }
    const Where w = it->second;
    reports.push_back({.type = ExecType::Replaced, .side = w.side, .qty = qty, .leaves = qty,
                       .id = new_id, .orig_id = old_id, .price = price});
    if (price == w.price && qty <= w.pos->qty) {
      w.pos->qty = qty;
      w.pos->id = new_id;
      where_.erase(old_id);
      where_[new_id] = w;
      return;
    }
    erase(old_id);
    match(new_id, w.side, price, qty, true);
  }

  using Levels = std::vector<std::pair<Price, std::uint64_t>>;
  [[nodiscard]] Levels levels(Side s) const {
    Levels out;
    const auto add = [&](const auto& level) {
      std::uint64_t q = 0;
      for (const Order& o : level.second) q += o.qty;
      out.emplace_back(level.first, q);
    };
    const auto& book = s == Side::Buy ? bids_ : asks_;
    if (s == Side::Buy) std::for_each(book.rbegin(), book.rend(), add);
    else std::for_each(book.begin(), book.end(), add);
    return out;
  }
  [[nodiscard]] std::size_t size() const { return where_.size(); }

 private:
  struct Order {
    OrderId id;
    Qty qty;
  };
  using Queue = std::list<Order>;
  using Book = std::map<Price, Queue>;
  struct Where {
    Side side;
    Price price;
    Queue::iterator pos;
  };

  Book& book(Side s) { return s == Side::Buy ? bids_ : asks_; }
  Book::iterator best(Side s) {
    return s == Side::Buy ? std::prev(bids_.end()) : asks_.begin();
  }
  static bool within(Side taker, Price limit, Price p) {
    return taker == Side::Buy ? p <= limit : p >= limit;
  }
  bool crosses(Side s, Price limit) {
    return !book(opposite(s)).empty() && within(s, limit, best(opposite(s))->first);
  }
  std::uint64_t available(Side s, Price limit, OwnerId owner) {
    std::uint64_t q = 0;
    for (const auto& [price, queue] : book(opposite(s))) {
      if (!within(s, limit, price)) continue;
      for (const Order& o : queue) q += owner_of(o.id) != owner ? o.qty : 0;
    }
    return q;
  }
  void erase(OrderId id) {
    const Where w = where_.at(id);
    const auto level = book(w.side).find(w.price);
    level->second.erase(w.pos);
    if (level->second.empty()) book(w.side).erase(level);
    where_.erase(id);
  }

  void match(OrderId id, Side side, Price limit, Qty qty, bool may_rest) {
    while (qty > 0 && crosses(side, limit)) {
      const auto level = best(opposite(side));
      const Price px = level->first;
      Order& maker = level->second.front();
      const OrderId maker_id = maker.id;
      if (owner_of(maker_id) == owner_of(id)) {
        const Qty left = maker.qty;
        erase(maker_id);
        reports.push_back({.type = ExecType::Canceled, .reason = Reason::SelfTrade,
                           .side = opposite(side), .qty = left, .id = maker_id, .price = px});
        continue;
      }
      const Qty traded = std::min(qty, maker.qty);
      maker.qty -= traded;
      qty -= traded;
      const Qty left = maker.qty;
      const std::uint64_t match_id = next_match_++;
      if (left == 0) erase(maker_id);
      reports.push_back({.type = ExecType::Filled, .liquidity = Liquidity::Maker,
                         .side = opposite(side), .qty = traded, .leaves = left, .id = maker_id,
                         .price = px, .match_id = match_id});
      reports.push_back({.type = ExecType::Filled, .liquidity = Liquidity::Taker, .side = side,
                         .qty = traded, .leaves = qty, .id = id, .price = px,
                         .match_id = match_id});
    }
    if (qty == 0) return;
    if (!may_rest) {
      reports.push_back({.type = ExecType::Canceled, .reason = Reason::IocRemainder, .side = side,
                         .qty = qty, .id = id, .price = limit});
      return;
    }
    Queue& q = book(side)[limit];
    q.push_back({id, qty});
    where_[id] = {side, limit, std::prev(q.end())};
  }

  Price min_;
  Price max_;
  Book bids_;
  Book asks_;
  std::unordered_map<OrderId, Where> where_;
  std::uint64_t next_match_{1};
};

}  // namespace hft::ref
