#pragma once

#include <cstddef>
#include <cstdint>
#include <string_view>

namespace hft {

inline constexpr std::size_t kCacheLine = 64;

// Prices are integer ticks (one tick = $0.01). Floating point never touches a
// price that is compared, matched or sent; it only appears inside models.
using Price = std::int64_t;
using Qty = std::uint32_t;
using OrderId = std::uint64_t;
using OwnerId = std::uint32_t;
using SymbolId = std::uint16_t;
using Nanos = std::int64_t;

inline constexpr double kTickDollars = 0.01;
inline constexpr Nanos kMicro = 1'000;
inline constexpr Nanos kMilli = 1'000'000;
inline constexpr Nanos kSecond = 1'000'000'000;

enum class Side : std::uint8_t { Buy = 0, Sell = 1 };
enum class OrderType : std::uint8_t { Limit = 0, Market = 1 };
enum class TimeInForce : std::uint8_t { Day = 0, IOC = 1, FOK = 2 };
enum class Liquidity : std::uint8_t { None = 0, Maker = 1, Taker = 2 };

[[nodiscard]] constexpr Side opposite(Side s) noexcept {
  return s == Side::Buy ? Side::Sell : Side::Buy;
}
// +1 for buys, -1 for sells: lets position and P&L code avoid branching.
[[nodiscard]] constexpr int sign(Side s) noexcept { return 1 - 2 * static_cast<int>(s); }

// An order id embeds the session that owns it, so ids are globally unique and a
// client can cancel by id before it has even seen the acknowledgement.
inline constexpr unsigned kTokenBits = 40;
[[nodiscard]] constexpr OrderId make_order_id(OwnerId owner, std::uint64_t token) noexcept {
  return (static_cast<OrderId>(owner) << kTokenBits) | token;
}
[[nodiscard]] constexpr OwnerId owner_of(OrderId id) noexcept {
  return static_cast<OwnerId>(id >> kTokenBits);
}

struct OrderRequest {
  OrderId id{};
  Price price{};
  Qty qty{};
  SymbolId symbol{};
  Side side{Side::Buy};
  OrderType type{OrderType::Limit};
  TimeInForce tif{TimeInForce::Day};
  bool post_only{false};
};

enum class ExecType : std::uint8_t { Accepted, Rejected, Filled, Canceled, Replaced };

enum class Reason : std::uint8_t {
  None,
  UnknownSymbol,
  UnknownOrder,
  DuplicateId,
  BadPrice,
  BadQty,
  WouldCross,         // post-only order would have taken liquidity
  FokUnfillable,      // fill-or-kill could not be filled in full
  BookFull,
  NotOwner,
  UserCancel,
  IocRemainder,       // unfilled part of an IOC or market order
  SelfTrade,          // resting order removed by self-trade prevention
  Disconnect,
};

[[nodiscard]] constexpr std::string_view to_string(Reason r) noexcept {
  switch (r) {
    case Reason::None: return "none";
    case Reason::UnknownSymbol: return "unknown-symbol";
    case Reason::UnknownOrder: return "unknown-order";
    case Reason::DuplicateId: return "duplicate-id";
    case Reason::BadPrice: return "bad-price";
    case Reason::BadQty: return "bad-qty";
    case Reason::WouldCross: return "would-cross";
    case Reason::FokUnfillable: return "fok-unfillable";
    case Reason::BookFull: return "book-full";
    case Reason::NotOwner: return "not-owner";
    case Reason::UserCancel: return "user-cancel";
    case Reason::IocRemainder: return "ioc-remainder";
    case Reason::SelfTrade: return "self-trade";
    case Reason::Disconnect: return "disconnect";
  }
  return "?";
}

// Private execution report sent back to the session that owns the order.
struct ExecReport {
  ExecType type{ExecType::Accepted};
  Reason reason{Reason::None};
  Liquidity liquidity{Liquidity::None};
  Side side{Side::Buy};
  SymbolId symbol{};
  Qty qty{};     // filled quantity, canceled quantity or accepted quantity
  Qty leaves{};  // quantity still open after this event
  OrderId id{};
  OrderId orig_id{};  // for Replaced: the id that was replaced
  Price price{};
  std::uint64_t match_id{};
  Nanos ts{};

  friend bool operator==(const ExecReport&, const ExecReport&) = default;
};

}  // namespace hft
