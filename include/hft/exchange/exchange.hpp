#pragma once

#include <array>
#include <memory>
#include <string>
#include <vector>

#include "hft/exchange/matching_engine.hpp"
#include "hft/md/itch.hpp"
#include "hft/md/mold.hpp"

namespace hft {

struct ExchangeConfig {
  std::vector<std::string> symbols{"ACME", "ZETA", "ACME.B"};
  BookConfig book{};
  mold::Session session{'S', 'I', 'M', '0', '0', '0', '0', '0', '0', '1'};
};

// A multi-symbol exchange: matching engines plus an ITCH/MoldUDP64 publisher.
// It does no I/O. Output goes to `Out`, which the live server connects to
// sockets and the simulator to its event queue:
//   void on_packet(Bytes);            public market data
//   void on_exec(const ExecReport&);  private reports
// Call flush() after each batch of input to publish the resulting packet.
template <class Out>
class Exchange {
 public:
  Exchange(const ExchangeConfig& cfg, Out& out) : out_(&out), packets_(cfg.session) {
    for (std::size_t i = 0; i < cfg.symbols.size(); ++i) {
      stocks_.push_back(itch::make_stock(cfg.symbols[i]));
      engines_.push_back(
          std::make_unique<MatchingEngine<Exchange>>(static_cast<SymbolId>(i), cfg.book, *this));
    }
  }
  Exchange(const Exchange&) = delete;
  Exchange& operator=(const Exchange&) = delete;

  void open(Nanos now) {
    publish([&](std::byte* b) { return itch::encode_system(b, 'O', now); });
    for (std::size_t i = 0; i < stocks_.size(); ++i) {
      publish([&](std::byte* b) {
        return itch::encode_directory(b, static_cast<SymbolId>(i), stocks_[i], now);
      });
    }
    flush();
  }

  void submit(const OrderRequest& r, Nanos now) {
    if (auto* e = engine(r.symbol, r.id, now)) e->submit(r, now);
  }
  void cancel(SymbolId sym, OrderId id, Nanos now) {
    if (auto* e = engine(sym, id, now)) e->cancel(id, now);
  }
  void replace(SymbolId sym, OrderId old_id, OrderId new_id, Price px, Qty qty, Nanos now) {
    if (auto* e = engine(sym, new_id, now)) e->replace(old_id, new_id, px, qty, now);
  }
  void cancel_all(OwnerId owner, Nanos now) {
    for (auto& e : engines_) e->cancel_all(owner, now);
  }

  void flush() {
    if (!packets_.empty()) out_->on_packet(packets_.finish());
  }
  void heartbeat() { out_->on_packet(packets_.heartbeat()); }

  [[nodiscard]] const OrderBook& book(SymbolId s) const noexcept { return engines_[s]->book(); }
  [[nodiscard]] std::size_t symbols() const noexcept { return engines_.size(); }
  [[nodiscard]] std::uint64_t trades() const noexcept { return trades_; }
  [[nodiscard]] std::uint64_t volume() const noexcept { return volume_; }
  [[nodiscard]] std::uint64_t messages() const noexcept { return packets_.next_seq() - 1; }

  // MatchingEngine listener.
  void on_exec(const ExecReport& r) { out_->on_exec(r); }
  void on_book_add(SymbolId s, std::uint64_t ref, Side side, Qty q, Price px, Nanos ts) {
    publish([&](std::byte* b) { return itch::encode_add(b, s, ref, side, q, stocks_[s], px, ts); });
  }
  void on_book_execute(SymbolId s, std::uint64_t ref, Qty q, std::uint64_t match, Nanos ts) {
    ++trades_;
    volume_ += q;
    publish([&](std::byte* b) { return itch::encode_execute(b, s, ref, q, match, ts); });
  }
  void on_book_reduce(SymbolId s, std::uint64_t ref, Qty q, Nanos ts) {
    publish([&](std::byte* b) { return itch::encode_reduce(b, s, ref, q, ts); });
  }
  void on_book_delete(SymbolId s, std::uint64_t ref, Nanos ts) {
    publish([&](std::byte* b) { return itch::encode_delete(b, s, ref, ts); });
  }
  void on_book_replace(SymbolId s, std::uint64_t old_ref, std::uint64_t new_ref, Qty q, Price px,
                       Nanos ts) {
    publish([&](std::byte* b) { return itch::encode_replace(b, s, old_ref, new_ref, q, px, ts); });
  }

 private:
  template <class Encode>
  void publish(Encode&& encode) {
    std::array<std::byte, itch::kMaxSize> msg;
    const std::size_t n = encode(msg.data());
    if (!packets_.fits(n)) flush();
    packets_.append(Bytes(msg.data(), n));
  }

  MatchingEngine<Exchange>* engine(SymbolId s, OrderId id, Nanos now) {
    if (s < engines_.size()) return engines_[s].get();
    out_->on_exec({.type = ExecType::Rejected, .reason = Reason::UnknownSymbol, .symbol = s,
                   .id = id, .ts = now});
    return nullptr;
  }

  Out* out_;
  mold::PacketBuilder packets_;
  std::vector<itch::Stock> stocks_;
  std::vector<std::unique_ptr<MatchingEngine<Exchange>>> engines_;
  std::uint64_t trades_{0};
  std::uint64_t volume_{0};
};

}  // namespace hft
