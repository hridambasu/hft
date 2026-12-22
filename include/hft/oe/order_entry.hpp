#pragma once

#include <array>
#include <cstdint>
#include <cstring>
#include <optional>
#include <vector>

#include "hft/core/types.hpp"
#include "hft/md/wire.hpp"

namespace hft::oe {

// Binary order entry protocol in the spirit of OUCH over SoupBinTCP: fixed-size
// big-endian messages, each prefixed with a two-byte length because TCP is a
// byte stream and does not preserve message boundaries.
//
//   client -> exchange   L login | O new | X cancel | U replace
//   exchange -> client   W welcome (assigns the owner id) | R execution report

inline constexpr std::size_t kMaxFrame = 64;

struct Frame {
  std::array<std::byte, kMaxFrame> data;
  std::size_t size{0};
  [[nodiscard]] Bytes bytes() const noexcept { return {data.data(), size}; }
};

struct Login {};
struct Welcome { OwnerId owner; std::uint16_t symbols; };
struct Cancel { SymbolId symbol; OrderId id; };
struct Replace { SymbolId symbol; OrderId old_id; OrderId new_id; Price price; Qty qty; };

namespace detail {
inline Writer begin(Frame& f, char type, std::size_t body) noexcept {
  f.size = 2 + 1 + body;
  Writer w(f.data.data());
  w.put(static_cast<std::uint16_t>(1 + body)).put_char(type);
  return w;
}
}  // namespace detail

[[nodiscard]] inline Frame encode(const Login&) noexcept {
  Frame f;
  detail::begin(f, 'L', 0);
  return f;
}
[[nodiscard]] inline Frame encode(const Welcome& m) noexcept {
  Frame f;
  detail::begin(f, 'W', 6).put(m.owner).put(m.symbols);
  return f;
}
[[nodiscard]] inline Frame encode(const OrderRequest& r) noexcept {
  Frame f;
  detail::begin(f, 'O', 26)
      .put(r.id).put(static_cast<std::uint64_t>(r.price)).put(r.qty).put(r.symbol)
      .put(r.side).put(r.type).put(r.tif).put(static_cast<std::uint8_t>(r.post_only));
  return f;
}
[[nodiscard]] inline Frame encode(const Cancel& m) noexcept {
  Frame f;
  detail::begin(f, 'X', 10).put(m.symbol).put(m.id);
  return f;
}
[[nodiscard]] inline Frame encode(const Replace& m) noexcept {
  Frame f;
  detail::begin(f, 'U', 30)
      .put(m.symbol).put(m.old_id).put(m.new_id).put(static_cast<std::uint64_t>(m.price)).put(m.qty);
  return f;
}
[[nodiscard]] inline Frame encode(const ExecReport& r) noexcept {
  Frame f;
  detail::begin(f, 'R', 54)
      .put(r.type).put(r.reason).put(r.liquidity).put(r.side).put(r.symbol).put(r.qty)
      .put(r.leaves).put(r.id).put(r.orig_id).put(static_cast<std::uint64_t>(r.price))
      .put(r.match_id).put(static_cast<std::uint64_t>(r.ts));
  return f;
}

namespace detail {
// Enumerators arrive from the network, so out-of-range values are refused
// instead of being cast into an enum that cannot hold them.
template <class E>
bool read_enum(Reader& r, E last, E& out) noexcept {
  const auto v = r.get<std::uint8_t>();
  if (v > static_cast<std::uint8_t>(last)) return false;
  out = static_cast<E>(v);
  return true;
}
}  // namespace detail

// Decodes one frame body (without the length prefix) and calls handler.on(...).
// Returns false on anything malformed; the caller should drop the connection.
template <class Handler>
bool decode(Bytes body, Handler& h) {
  if (body.empty()) return false;
  Reader r(body.data() + 1);
  const std::size_t n = body.size() - 1;
  switch (static_cast<char>(body[0])) {
    case 'L':
      if (n != 0) return false;
      h.on(Login{});
      return true;
    case 'W': {
      if (n != 6) return false;
      Welcome m;
      m.owner = r.get<std::uint32_t>();
      m.symbols = r.get<std::uint16_t>();
      h.on(m);
      return true;
    }
    case 'O': {
      if (n != 26) return false;
      OrderRequest m;
      m.id = r.get<std::uint64_t>();
      m.price = static_cast<Price>(r.get<std::uint64_t>());
      m.qty = r.get<std::uint32_t>();
      m.symbol = r.get<std::uint16_t>();
      if (!detail::read_enum(r, Side::Sell, m.side) ||
          !detail::read_enum(r, OrderType::Market, m.type) ||
          !detail::read_enum(r, TimeInForce::FOK, m.tif)) {
        return false;
      }
      m.post_only = r.get<std::uint8_t>() != 0;
      h.on(m);
      return true;
    }
    case 'X': {
      if (n != 10) return false;
      Cancel m;
      m.symbol = r.get<std::uint16_t>();
      m.id = r.get<std::uint64_t>();
      h.on(m);
      return true;
    }
    case 'U': {
      if (n != 30) return false;
      Replace m;
      m.symbol = r.get<std::uint16_t>();
      m.old_id = r.get<std::uint64_t>();
      m.new_id = r.get<std::uint64_t>();
      m.price = static_cast<Price>(r.get<std::uint64_t>());
      m.qty = r.get<std::uint32_t>();
      h.on(m);
      return true;
    }
    case 'R': {
      if (n != 54) return false;
      ExecReport m;
      if (!detail::read_enum(r, ExecType::Replaced, m.type) ||
          !detail::read_enum(r, Reason::Disconnect, m.reason) ||
          !detail::read_enum(r, Liquidity::Taker, m.liquidity) ||
          !detail::read_enum(r, Side::Sell, m.side)) {
        return false;
      }
      m.symbol = r.get<std::uint16_t>();
      m.qty = r.get<std::uint32_t>();
      m.leaves = r.get<std::uint32_t>();
      m.id = r.get<std::uint64_t>();
      m.orig_id = r.get<std::uint64_t>();
      m.price = static_cast<Price>(r.get<std::uint64_t>());
      m.match_id = r.get<std::uint64_t>();
      m.ts = static_cast<Nanos>(r.get<std::uint64_t>());
      h.on(m);
      return true;
    }
    default:
      return false;
  }
}

// Reassembles length-prefixed frames from arbitrary TCP read boundaries.
class FrameReader {
 public:
  explicit FrameReader(std::size_t capacity = 1U << 16) : buf_(capacity) {}

  // Where the next recv() should write.
  [[nodiscard]] std::span<std::byte> writable() noexcept {
    if (begin_ > 0) {
      std::memmove(buf_.data(), buf_.data() + begin_, end_ - begin_);
      end_ -= begin_;
      begin_ = 0;
    }
    return {buf_.data() + end_, buf_.size() - end_};
  }
  void commit(std::size_t n) noexcept { end_ += n; }

  // Next complete frame body, or nullopt if more bytes are needed.
  [[nodiscard]] std::optional<Bytes> next() noexcept {
    if (end_ - begin_ < 2) return std::nullopt;
    const std::size_t len = load_be<std::uint16_t>(buf_.data() + begin_);
    if (end_ - begin_ < 2 + len) return std::nullopt;
    const Bytes body(buf_.data() + begin_ + 2, len);
    begin_ += 2 + len;
    return body;
  }

  // True when the peer announced a frame larger than the protocol allows.
  [[nodiscard]] bool corrupt() const noexcept {
    return end_ - begin_ >= 2 && load_be<std::uint16_t>(buf_.data() + begin_) > kMaxFrame;
  }

 private:
  std::vector<std::byte> buf_;
  std::size_t begin_{0};
  std::size_t end_{0};
};

}  // namespace hft::oe
