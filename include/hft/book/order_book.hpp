#pragma once

#include <cassert>
#include <cstdint>
#include <vector>

#include "hft/core/flat_map.hpp"
#include "hft/core/level_bitmap.hpp"
#include "hft/core/object_pool.hpp"
#include "hft/core/types.hpp"

namespace hft {

struct BookConfig {
  Price min_price{1};
  std::uint32_t levels{1U << 15};      // ticks covered: [min_price, min_price + levels)
  std::uint32_t max_orders{1U << 16};
};

// Full-depth (L3) limit order book with price-time priority.
//
// Layout: a dense array of price levels indexed by (price - min_price). Each
// level heads an intrusive FIFO of orders held in a preallocated pool, and an
// id -> order hash map gives direct access for cancels.
//
//   add      O(1)
//   cancel   O(1), plus a bitmap scan if it empties the best level
//   execute  O(1), same caveat
//   best     O(1), cached
//
// The same class backs the exchange's matching engine and the client-side book
// rebuilt from market data. Nothing allocates after construction.
class OrderBook {
 public:
  struct Order {
    OrderId id;
    std::uint64_t tag;  // caller-defined; the exchange keeps its public reference here
    std::uint32_t level;
    Qty qty;
    std::uint32_t next;
    std::uint32_t prev;
    OwnerId owner;
    Side side;
  };

  struct Level {
    std::uint64_t qty{0};
    std::uint32_t head{kNull};
    std::uint32_t tail{kNull};
    std::uint32_t count{0};
  };

  static constexpr std::uint32_t kNull = ObjectPool<Order>::kNull;

  explicit OrderBook(const BookConfig& cfg)
      : min_price_(cfg.min_price),
        num_levels_(cfg.levels),
        pool_(cfg.max_orders),
        index_(cfg.max_orders),
        sides_{SideBook(cfg.levels), SideBook(cfg.levels)} {}

  // ---- Queries -----------------------------------------------------------

  [[nodiscard]] bool in_range(Price p) const noexcept {
    return p >= min_price_ && p < min_price_ + static_cast<Price>(num_levels_);
  }
  [[nodiscard]] Price min_price() const noexcept { return min_price_; }
  [[nodiscard]] Price max_price() const noexcept {
    return min_price_ + static_cast<Price>(num_levels_) - 1;
  }

  [[nodiscard]] bool has(Side s) const noexcept { return side(s).best != kNull; }
  [[nodiscard]] bool two_sided() const noexcept { return has(Side::Buy) && has(Side::Sell); }

  // Precondition: has(s).
  [[nodiscard]] Price best(Side s) const noexcept {
    assert(has(s));
    return to_price(side(s).best);
  }
  [[nodiscard]] Price bid() const noexcept { return best(Side::Buy); }
  [[nodiscard]] Price ask() const noexcept { return best(Side::Sell); }
  [[nodiscard]] std::uint64_t best_qty(Side s) const noexcept {
    return has(s) ? side(s).levels[side(s).best].qty : 0;
  }
  [[nodiscard]] double mid() const noexcept {
    return 0.5 * static_cast<double>(bid() + ask());
  }
  // Size-weighted mid: leans towards the side about to be exhausted.
  [[nodiscard]] double microprice() const noexcept {
    const auto qb = static_cast<double>(best_qty(Side::Buy));
    const auto qa = static_cast<double>(best_qty(Side::Sell));
    return (static_cast<double>(bid()) * qa + static_cast<double>(ask()) * qb) / (qa + qb);
  }

  [[nodiscard]] std::uint64_t qty_at(Side s, Price p) const noexcept {
    return in_range(p) ? side(s).levels[to_level(p)].qty : 0;
  }
  [[nodiscard]] std::uint32_t count_at(Side s, Price p) const noexcept {
    return in_range(p) ? side(s).levels[to_level(p)].count : 0;
  }

  // Calls fn(price, qty, order_count) from the best level outwards.
  template <class Fn>
  void for_each_level(Side s, std::uint32_t max_depth, Fn&& fn) const {
    std::uint32_t lvl = side(s).best;
    for (std::uint32_t d = 0; d < max_depth && lvl != kNull; ++d) {
      const Level& l = side(s).levels[lvl];
      fn(to_price(lvl), l.qty, l.count);
      lvl = worse(s, lvl);
    }
  }

  // Calls fn(order) in priority order; stops early when fn returns false.
  template <class Fn>
  void for_each_order(Side s, Fn&& fn) const {
    for (std::uint32_t lvl = side(s).best; lvl != kNull; lvl = worse(s, lvl)) {
      for (std::uint32_t h = side(s).levels[lvl].head; h != kNull; h = pool_[h].next) {
        if (!fn(pool_[h])) return;
      }
    }
  }

  [[nodiscard]] const Order* find(OrderId id) const noexcept {
    const std::uint32_t h = index_.find(id);
    return h == FlatMap::kNotFound ? nullptr : &pool_[h];
  }
  // First order in the queue at the best level, or nullptr.
  [[nodiscard]] const Order* front(Side s) const noexcept {
    const std::uint32_t b = side(s).best;
    return b == kNull ? nullptr : &pool_[side(s).levels[b].head];
  }
  [[nodiscard]] Price price_of(const Order& o) const noexcept { return to_price(o.level); }

  [[nodiscard]] std::uint32_t size() const noexcept { return pool_.in_use(); }
  [[nodiscard]] bool full() const noexcept { return pool_.exhausted(); }

  // ---- Mutations ---------------------------------------------------------

  // Appends to the back of the queue at `price`. Fails if the price is out of
  // range, the quantity is zero, the id exists already or the book is full.
  bool add(OrderId id, Side s, Price price, Qty qty, OwnerId owner = 0,
           std::uint64_t tag = 0) noexcept {
    if (id == 0 || qty == 0 || !in_range(price)) [[unlikely]] return false;
    const std::uint32_t h = pool_.acquire();
    if (h == kNull) [[unlikely]] return false;
    if (!index_.insert(id, h)) [[unlikely]] {
      pool_.release(h);
      return false;
    }
    SideBook& sb = side(s);
    const std::uint32_t lvl = to_level(price);
    Level& l = sb.levels[lvl];
    pool_[h] = Order{id, tag, lvl, qty, kNull, l.tail, owner, s};
    if (l.tail != kNull) {
      pool_[l.tail].next = h;
    } else {
      l.head = h;
      sb.occupied.set(lvl);
      if (sb.best == kNull || better(s, lvl, sb.best)) sb.best = lvl;
    }
    l.tail = h;
    l.qty += qty;
    ++l.count;
    return true;
  }

  bool remove(OrderId id) noexcept {
    const std::uint32_t h = index_.find(id);
    if (h == FlatMap::kNotFound) return false;
    unlink(h);
    return true;
  }

  // Takes `qty` off an order, keeping its queue position. Removes it when
  // nothing is left. Used for both executions and partial cancels.
  bool reduce(OrderId id, Qty qty) noexcept {
    const std::uint32_t h = index_.find(id);
    if (h == FlatMap::kNotFound) return false;
    Order& o = pool_[h];
    if (qty >= o.qty) {
      unlink(h);
      return true;
    }
    o.qty -= qty;
    side(o.side).levels[o.level].qty -= qty;
    return true;
  }

  // Renames an order in place, keeping its queue position.
  bool rekey(OrderId old_id, OrderId new_id) noexcept {
    const std::uint32_t h = index_.find(old_id);
    if (h == FlatMap::kNotFound || new_id == 0 || index_.find(new_id) != FlatMap::kNotFound) {
      return false;
    }
    index_.erase(old_id);
    index_.insert(new_id, h);
    pool_[h].id = new_id;
    return true;
  }

  void prefetch(OrderId id) const noexcept { index_.prefetch(id); }

  // Walks the whole structure and checks every invariant. For tests.
  [[nodiscard]] bool validate() const {
    std::uint32_t total = 0;
    for (const Side s : {Side::Buy, Side::Sell}) {
      const SideBook& sb = side(s);
      std::uint32_t best = kNull;
      for (std::uint32_t lvl = 0; lvl < num_levels_; ++lvl) {
        const Level& l = sb.levels[lvl];
        std::uint64_t qty = 0;
        std::uint32_t count = 0;
        std::uint32_t prev = kNull;
        for (std::uint32_t h = l.head; h != kNull; h = pool_[h].next) {
          const Order& o = pool_[h];
          if (o.level != lvl || o.side != s || o.prev != prev || o.qty == 0) return false;
          if (index_.find(o.id) != h) return false;
          qty += o.qty;
          ++count;
          prev = h;
        }
        if (l.tail != prev || l.qty != qty || l.count != count) return false;
        if (sb.occupied.test(lvl) != (count > 0)) return false;
        if (count > 0 && (best == kNull || better(s, lvl, best))) best = lvl;
        total += count;
      }
      if (best != sb.best) return false;
    }
    return total == pool_.in_use() && total == index_.size();
  }

 private:
  struct SideBook {
    explicit SideBook(std::uint32_t n) : levels(n), occupied(n) {}
    std::vector<Level> levels;
    LevelBitmap occupied;
    std::uint32_t best{kNull};
  };

  [[nodiscard]] SideBook& side(Side s) noexcept { return sides_[static_cast<std::size_t>(s)]; }
  [[nodiscard]] const SideBook& side(Side s) const noexcept {
    return sides_[static_cast<std::size_t>(s)];
  }
  [[nodiscard]] std::uint32_t to_level(Price p) const noexcept {
    return static_cast<std::uint32_t>(p - min_price_);
  }
  [[nodiscard]] Price to_price(std::uint32_t lvl) const noexcept {
    return min_price_ + static_cast<Price>(lvl);
  }
  [[nodiscard]] static bool better(Side s, std::uint32_t a, std::uint32_t b) noexcept {
    return s == Side::Buy ? a > b : a < b;
  }
  [[nodiscard]] std::uint32_t worse(Side s, std::uint32_t lvl) const noexcept {
    return s == Side::Buy ? side(s).occupied.prev(lvl) : side(s).occupied.next(lvl);
  }

  void unlink(std::uint32_t h) noexcept {
    const Order& o = pool_[h];
    SideBook& sb = side(o.side);
    Level& l = sb.levels[o.level];
    if (o.prev != kNull) pool_[o.prev].next = o.next; else l.head = o.next;
    if (o.next != kNull) pool_[o.next].prev = o.prev; else l.tail = o.prev;
    l.qty -= o.qty;
    if (--l.count == 0) {
      if (sb.best == o.level) sb.best = worse(o.side, o.level);
      sb.occupied.clear(o.level);
    }
    index_.erase(o.id);
    pool_.release(h);
  }

  Price min_price_;
  std::uint32_t num_levels_;
  ObjectPool<Order> pool_;
  FlatMap index_;
  SideBook sides_[2];
};

}  // namespace hft
