#pragma once

#include <array>
#include <cstdint>
#include <cstring>
#include <string_view>

#include "hft/core/types.hpp"
#include "hft/md/wire.hpp"

namespace hft::itch {

// Market data messages using the Nasdaq TotalView-ITCH 5.0 field layouts for the
// types a book builder needs. Every message starts with an 11-byte header:
//   type(1) stock_locate(2) tracking(2) timestamp(6)
// Prices on the wire have four implied decimals, so one $0.01 tick is 100.

inline constexpr std::uint32_t kWirePerTick = 100;
inline constexpr std::size_t kHeader = 11;

enum class Type : char {
  System = 'S',
  Directory = 'R',
  Add = 'A',
  AddMpid = 'F',
  Execute = 'E',
  ExecutePrice = 'C',
  Reduce = 'X',
  Delete = 'D',
  Replace = 'U',
  Trade = 'P',
};

// Wire size of a message type, or 0 if this decoder does not handle it.
[[nodiscard]] constexpr std::size_t size_of(char type) noexcept {
  switch (static_cast<Type>(type)) {
    case Type::System: return 12;
    case Type::Directory: return 39;
    case Type::Add: return 36;
    case Type::AddMpid: return 40;
    case Type::Execute: return 31;
    case Type::ExecutePrice: return 36;
    case Type::Reduce: return 23;
    case Type::Delete: return 19;
    case Type::Replace: return 35;
    case Type::Trade: return 44;
  }
  return 0;
}
inline constexpr std::size_t kMaxSize = 44;

using Stock = std::array<char, 8>;  // left-aligned, space padded
[[nodiscard]] inline Stock make_stock(std::string_view name) noexcept {
  Stock s;
  s.fill(' ');
  std::memcpy(s.data(), name.data(), name.size() < 8 ? name.size() : 8);
  return s;
}
[[nodiscard]] inline std::string_view trim(const Stock& s) noexcept {
  const std::string_view v(s.data(), s.size());
  const auto end = v.find_last_not_of(' ');
  return end == std::string_view::npos ? std::string_view{} : v.substr(0, end + 1);
}

struct SystemEvent { Nanos ts; char event; };
struct Directory { SymbolId symbol; Nanos ts; Stock stock; };
struct Add { SymbolId symbol; Nanos ts; std::uint64_t ref; Side side; Qty qty; std::uint32_t wire_price; };
struct Execute { SymbolId symbol; Nanos ts; std::uint64_t ref; Qty qty; std::uint64_t match; };
struct ExecutePrice {
  SymbolId symbol; Nanos ts; std::uint64_t ref; Qty qty; std::uint64_t match; bool printable;
  std::uint32_t wire_price;
};
struct Reduce { SymbolId symbol; Nanos ts; std::uint64_t ref; Qty qty; };
struct Delete { SymbolId symbol; Nanos ts; std::uint64_t ref; };
struct Replace {
  SymbolId symbol; Nanos ts; std::uint64_t old_ref; std::uint64_t new_ref; Qty qty;
  std::uint32_t wire_price;
};
struct Trade {  // execution against non-displayed liquidity
  SymbolId symbol; Nanos ts; std::uint64_t ref; Side side; Qty qty; std::uint32_t wire_price;
  std::uint64_t match;
};

// ---- Encoding ------------------------------------------------------------

namespace detail {
inline Writer header(std::byte* out, Type t, SymbolId symbol, Nanos ts) noexcept {
  Writer w(out);
  w.put_char(static_cast<char>(t)).put(symbol).put(std::uint16_t{0});
  w.put48(static_cast<std::uint64_t>(ts));
  return w;
}
inline void put_stock(Writer& w, const Stock& s) noexcept {
  for (const char c : s) w.put_char(c);
}
[[nodiscard]] constexpr std::uint32_t to_wire(Price ticks) noexcept {
  return static_cast<std::uint32_t>(ticks) * kWirePerTick;
}
}  // namespace detail

inline std::size_t encode_system(std::byte* out, char event, Nanos ts) noexcept {
  detail::header(out, Type::System, 0, ts).put_char(event);
  return 12;
}

inline std::size_t encode_directory(std::byte* out, SymbolId sym, const Stock& stock,
                                    Nanos ts) noexcept {
  Writer w = detail::header(out, Type::Directory, sym, ts);
  detail::put_stock(w, stock);
  w.put_char('Q').put_char('N').put(std::uint32_t{100}).put_char('N').put_char('C');
  w.put_char('Z').put_char(' ').put_char('T').put_char('N').put_char('N').put_char('1');
  w.put_char('N').put(std::uint32_t{0}).put_char('N');
  return 39;
}

inline std::size_t encode_add(std::byte* out, SymbolId sym, std::uint64_t ref, Side side, Qty qty,
                              const Stock& stock, Price price, Nanos ts) noexcept {
  Writer w = detail::header(out, Type::Add, sym, ts);
  w.put(ref).put_char(side == Side::Buy ? 'B' : 'S').put(qty);
  detail::put_stock(w, stock);
  w.put(detail::to_wire(price));
  return 36;
}

inline std::size_t encode_execute(std::byte* out, SymbolId sym, std::uint64_t ref, Qty qty,
                                  std::uint64_t match, Nanos ts) noexcept {
  detail::header(out, Type::Execute, sym, ts).put(ref).put(qty).put(match);
  return 31;
}

inline std::size_t encode_reduce(std::byte* out, SymbolId sym, std::uint64_t ref, Qty qty,
                                 Nanos ts) noexcept {
  detail::header(out, Type::Reduce, sym, ts).put(ref).put(qty);
  return 23;
}

inline std::size_t encode_delete(std::byte* out, SymbolId sym, std::uint64_t ref,
                                 Nanos ts) noexcept {
  detail::header(out, Type::Delete, sym, ts).put(ref);
  return 19;
}

inline std::size_t encode_replace(std::byte* out, SymbolId sym, std::uint64_t old_ref,
                                  std::uint64_t new_ref, Qty qty, Price price, Nanos ts) noexcept {
  detail::header(out, Type::Replace, sym, ts)
      .put(old_ref).put(new_ref).put(qty).put(detail::to_wire(price));
  return 35;
}

// ---- Decoding ------------------------------------------------------------

// Decodes one message and calls the matching handler.on(...) overload. Returns
// false if the message is empty or shorter than its type requires. Unknown
// types return true and are skipped, as the ITCH specification asks.
template <class Handler>
bool decode(Bytes msg, Handler& handler) {
  if (msg.empty()) [[unlikely]] return false;
  const char type = static_cast<char>(msg[0]);
  const std::size_t need = size_of(type);
  if (need == 0) return true;
  if (msg.size() < need) [[unlikely]] return false;

  Reader r(msg.data() + 1);
  const auto sym = r.get<std::uint16_t>();
  const auto ts = static_cast<Nanos>(r.skip(2).get48());

  switch (static_cast<Type>(type)) {
    case Type::Add:
    case Type::AddMpid: {
      const auto ref = r.get<std::uint64_t>();
      const Side side = r.get_char() == 'B' ? Side::Buy : Side::Sell;
      const auto qty = r.get<std::uint32_t>();
      handler.on(Add{sym, ts, ref, side, qty, r.skip(8).get<std::uint32_t>()});
      break;
    }
    case Type::Delete:
      handler.on(Delete{sym, ts, r.get<std::uint64_t>()});
      break;
    case Type::Execute: {
      const auto ref = r.get<std::uint64_t>();
      const auto qty = r.get<std::uint32_t>();
      handler.on(Execute{sym, ts, ref, qty, r.get<std::uint64_t>()});
      break;
    }
    case Type::ExecutePrice: {
      const auto ref = r.get<std::uint64_t>();
      const auto qty = r.get<std::uint32_t>();
      const auto match = r.get<std::uint64_t>();
      const bool printable = r.get_char() == 'Y';
      handler.on(ExecutePrice{sym, ts, ref, qty, match, printable, r.get<std::uint32_t>()});
      break;
    }
    case Type::Reduce: {
      const auto ref = r.get<std::uint64_t>();
      handler.on(Reduce{sym, ts, ref, r.get<std::uint32_t>()});
      break;
    }
    case Type::Replace: {
      const auto old_ref = r.get<std::uint64_t>();
      const auto new_ref = r.get<std::uint64_t>();
      const auto qty = r.get<std::uint32_t>();
      handler.on(Replace{sym, ts, old_ref, new_ref, qty, r.get<std::uint32_t>()});
      break;
    }
    case Type::Trade: {
      const auto ref = r.get<std::uint64_t>();
      const Side side = r.get_char() == 'B' ? Side::Buy : Side::Sell;
      const auto qty = r.get<std::uint32_t>();
      const auto px = r.skip(8).get<std::uint32_t>();
      handler.on(Trade{sym, ts, ref, side, qty, px, r.get<std::uint64_t>()});
      break;
    }
    case Type::Directory: {
      Stock stock;
      for (char& c : stock) c = r.get_char();
      handler.on(Directory{sym, ts, stock});
      break;
    }
    case Type::System:
      handler.on(SystemEvent{ts, r.get_char()});
      break;
  }
  return true;
}

// Inherit (and `using HandlerBase::on;`) to ignore message types you don't need.
struct HandlerBase {
  void on(const SystemEvent&) {}
  void on(const Directory&) {}
  void on(const Add&) {}
  void on(const Execute&) {}
  void on(const ExecutePrice&) {}
  void on(const Reduce&) {}
  void on(const Delete&) {}
  void on(const Replace&) {}
  void on(const Trade&) {}
};

}  // namespace hft::itch
