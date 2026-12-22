#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "hft/book/order_book.hpp"
#include "hft/md/itch.hpp"

namespace hft {

// A trade print recovered from the feed. ITCH reports the resting order that was
// hit, so the aggressor is on the opposite side.
struct TradePrint {
  SymbolId symbol;
  Side aggressor;
  Price price;
  Qty qty;
  Nanos ts;
};

// Rebuilds one full-depth book per symbol from a gap-free ITCH stream.
//
// Observer: void on_trade_print(const TradePrint&);
template <class Observer>
class BookBuilder {
 public:
  BookBuilder(std::size_t symbols, const BookConfig& cfg, Observer& obs) : obs_(&obs) {
    books_.reserve(symbols);
    for (std::size_t i = 0; i < symbols; ++i) books_.emplace_back(cfg);
    names_.resize(symbols);
    dirty_.resize(symbols);
    touched_.reserve(symbols);
  }

  void on_message(Bytes msg) {
    if (!itch::decode(msg, *this)) ++errors_;
  }

  // Calls fn(symbol) once for each book touched since the previous call.
  template <class Fn>
  void drain_dirty(Fn&& fn) {
    for (const SymbolId s : touched_) {
      dirty_[s] = 0;
      fn(s);
    }
    touched_.clear();
  }

  [[nodiscard]] const OrderBook& book(SymbolId s) const noexcept { return books_[s]; }
  [[nodiscard]] std::size_t symbols() const noexcept { return books_.size(); }
  [[nodiscard]] const std::string& name(SymbolId s) const noexcept { return names_[s]; }
  // Messages that were malformed or did not match the book. Non-zero means the
  // book cannot be trusted.
  [[nodiscard]] std::uint64_t errors() const noexcept { return errors_; }

  // itch::decode callbacks.
  void on(const itch::SystemEvent&) {}
  void on(const itch::Trade&) {}  // hidden liquidity: no effect on the visible book
  void on(const itch::Directory& m) {
    if (known(m.symbol)) names_[m.symbol] = std::string(itch::trim(m.stock));
  }
  void on(const itch::Add& m) {
    if (!known(m.symbol)) return;
    check(books_[m.symbol].add(m.ref, m.side, m.wire_price / itch::kWirePerTick, m.qty));
    touch(m.symbol);
  }
  void on(const itch::Execute& m) { execute(m.symbol, m.ref, m.qty, 0, m.ts); }
  void on(const itch::ExecutePrice& m) {
    execute(m.symbol, m.ref, m.qty, m.wire_price / itch::kWirePerTick, m.ts);
  }
  void on(const itch::Reduce& m) {
    if (!known(m.symbol)) return;
    check(books_[m.symbol].reduce(m.ref, m.qty));
    touch(m.symbol);
  }
  void on(const itch::Delete& m) {
    if (!known(m.symbol)) return;
    check(books_[m.symbol].remove(m.ref));
    touch(m.symbol);
  }
  void on(const itch::Replace& m) {
    if (!known(m.symbol)) return;
    OrderBook& b = books_[m.symbol];
    const OrderBook::Order* o = b.find(m.old_ref);
    if (o == nullptr) {
      ++errors_;
      return;
    }
    const Side side = o->side;
    b.remove(m.old_ref);
    check(b.add(m.new_ref, side, m.wire_price / itch::kWirePerTick, m.qty));
    touch(m.symbol);
  }

 private:
  void execute(SymbolId sym, std::uint64_t ref, Qty qty, Price px, Nanos ts) {
    if (!known(sym)) return;
    OrderBook& b = books_[sym];
    const OrderBook::Order* o = b.find(ref);
    if (o == nullptr) {
      ++errors_;
      return;
    }
    const TradePrint print{sym, opposite(o->side), px ? px : b.price_of(*o), qty, ts};
    b.reduce(ref, qty);
    touch(sym);
    obs_->on_trade_print(print);
  }
  [[nodiscard]] bool known(SymbolId s) const noexcept { return s < books_.size(); }
  void check(bool ok) noexcept { errors_ += ok ? 0 : 1; }
  void touch(SymbolId s) {
    if (dirty_[s] == 0) {
      dirty_[s] = 1;
      touched_.push_back(s);
    }
  }

  std::vector<OrderBook> books_;
  std::vector<std::string> names_;
  std::vector<std::uint8_t> dirty_;
  std::vector<SymbolId> touched_;
  Observer* obs_;
  std::uint64_t errors_{0};
};

}  // namespace hft
