#pragma once

#include <array>
#include <charconv>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <optional>
#include <string>
#include <string_view>
#include <type_traits>

#include "hft/core/types.hpp"

namespace hft::fix {

// FIX tag=value parsing and building. The parser is zero-copy: fields are
// string_views into the caller's buffer, held in a fixed-size array.

inline constexpr char kSoh = '\x01';

enum class Error : std::uint8_t {
  None,
  Incomplete,    // valid so far, needs more bytes
  BadHeader,     // does not start with 8=...|9=...|
  BadLength,     // BodyLength disagrees with the message
  BadChecksum,
  BadField,      // not tag=value
  TooManyFields,
};

struct Field {
  int tag;
  std::string_view value;
};

[[nodiscard]] inline std::uint8_t checksum(std::string_view s) noexcept {
  unsigned sum = 0;
  for (const char c : s) sum += static_cast<unsigned char>(c);
  return static_cast<std::uint8_t>(sum);
}

class Message {
 public:
  static constexpr std::size_t kMaxFields = 64;

  // Parses one message from the front of `in`. On success size() is the number
  // of bytes consumed, so several messages can be read from one buffer.
  [[nodiscard]] Error parse(std::string_view in) noexcept {
    count_ = 0;
    size_ = 0;

    // The header gives the total length, so checksum and framing are verified
    // before any field is trusted.
    constexpr std::string_view kBegin = "8=FIX";
    if (in.substr(0, kBegin.size()) != kBegin.substr(0, in.size())) return Error::BadHeader;
    const std::size_t p1 = in.find(kSoh);
    if (p1 == std::string_view::npos) return in.size() > 16 ? Error::BadHeader : Error::Incomplete;
    if (in.size() < p1 + 3) return Error::Incomplete;
    if (in.substr(p1 + 1, 2) != "9=") return Error::BadHeader;
    const std::size_t p2 = in.find(kSoh, p1 + 1);
    if (p2 == std::string_view::npos) return in.size() > p1 + 16 ? Error::BadHeader : Error::Incomplete;
    const auto body_len = to_uint(in.substr(p1 + 3, p2 - p1 - 3));
    if (!body_len || *body_len > 1U << 20) return Error::BadHeader;

    const std::size_t body_end = p2 + 1 + static_cast<std::size_t>(*body_len);
    if (in.size() < body_end + kTrailer) return Error::Incomplete;
    const std::string_view trailer = in.substr(body_end, kTrailer);
    if (in[body_end - 1] != kSoh || trailer.substr(0, 3) != "10=" || trailer[6] != kSoh) {
      return Error::BadLength;
    }
    const auto want = to_uint(trailer.substr(3, 3));
    if (!want || *want != checksum(in.substr(0, body_end))) return Error::BadChecksum;

    std::size_t pos = 0;
    while (pos < body_end) {
      int tag = 0;
      std::size_t i = pos;
      while (i < body_end && in[i] >= '0' && in[i] <= '9' && tag < 100'000'000) {
        tag = tag * 10 + (in[i++] - '0');
      }
      if (i == pos || i >= body_end || in[i] != '=') return Error::BadField;
      const auto* start = in.data() + i + 1;
      const auto* end =
          static_cast<const char*>(std::memchr(start, kSoh, body_end - static_cast<std::size_t>(i) - 1));
      if (end == nullptr || end == start) return Error::BadField;
      if (count_ == kMaxFields) return Error::TooManyFields;
      fields_[count_++] = {tag, {start, static_cast<std::size_t>(end - start)}};
      pos = static_cast<std::size_t>(end - in.data()) + 1;
    }
    size_ = body_end + kTrailer;
    return Error::None;
  }

  // The fields point into the input, so parsing a temporary string would leave
  // them dangling. This makes that a compile error.
  template <class S>
    requires std::is_same_v<S, std::string>
  Error parse(S&& temporary) = delete;

  // A linear scan beats a map for a few dozen fields. Empty view if absent.
  [[nodiscard]] std::string_view get(int tag) const noexcept {
    for (std::size_t i = 0; i < count_; ++i) {
      if (fields_[i].tag == tag) return fields_[i].value;
    }
    return {};
  }
  [[nodiscard]] std::optional<std::uint64_t> get_uint(int tag) const noexcept {
    return to_uint(get(tag));
  }
  // Decimal price to ticks without floating point: "100.25" -> 10025. Fails if
  // the value is finer than one tick.
  [[nodiscard]] std::optional<Price> get_price(int tag) const noexcept {
    return to_ticks(get(tag));
  }

  [[nodiscard]] std::size_t field_count() const noexcept { return count_; }
  [[nodiscard]] const Field& field(std::size_t i) const noexcept { return fields_[i]; }
  [[nodiscard]] std::size_t size() const noexcept { return size_; }

  [[nodiscard]] static std::optional<std::uint64_t> to_uint(std::string_view s) noexcept {
    std::uint64_t v = 0;
    const auto [end, ec] = std::from_chars(s.data(), s.data() + s.size(), v);
    if (s.empty() || ec != std::errc{} || end != s.data() + s.size()) return std::nullopt;
    return v;
  }

  [[nodiscard]] static std::optional<Price> to_ticks(std::string_view s) noexcept {
    const bool negative = !s.empty() && s[0] == '-';
    if (negative) s.remove_prefix(1);
    const std::size_t dot = s.find('.');
    const auto whole = to_uint(s.substr(0, dot));
    if (!whole || *whole > 1'000'000'000'000ULL) return std::nullopt;
    auto ticks = static_cast<Price>(*whole) * 100;
    if (dot != std::string_view::npos) {
      const std::string_view frac = s.substr(dot + 1);
      for (std::size_t i = 0; i < frac.size(); ++i) {
        const int d = frac[i] - '0';
        if (d < 0 || d > 9 || (i >= 2 && d != 0)) return std::nullopt;
        if (i == 0) ticks += d * 10;
        if (i == 1) ticks += d;
      }
    }
    return negative ? -ticks : ticks;
  }

 private:
  static constexpr std::size_t kTrailer = 7;  // 10=nnn|

  std::array<Field, kMaxFields> fields_;
  std::size_t count_{0};
  std::size_t size_{0};
};

// Appends fields, then wraps them with BeginString, BodyLength and CheckSum.
class Builder {
 public:
  Builder& add(int tag, std::string_view value) {
    body_ += std::to_string(tag);
    body_ += '=';
    body_ += value;
    body_ += kSoh;
    return *this;
  }
  Builder& add(int tag, std::uint64_t value) { return add(tag, std::to_string(value)); }
  Builder& add_price(int tag, Price ticks) {
    char buf[32];
    const Price a = ticks < 0 ? -ticks : ticks;
    std::snprintf(buf, sizeof buf, "%s%lld.%02lld", ticks < 0 ? "-" : "",
                  static_cast<long long>(a / 100), static_cast<long long>(a % 100));
    return add(tag, std::string_view(buf));
  }
  [[nodiscard]] std::string finish(std::string_view begin_string = "FIX.4.4") const {
    std::string out = "8=" + std::string(begin_string) + kSoh + "9=" +
                      std::to_string(body_.size()) + kSoh + body_;
    char trailer[16];
    std::snprintf(trailer, sizeof trailer, "10=%03u%c", static_cast<unsigned>(checksum(out)), kSoh);
    return out + trailer;
  }

 private:
  std::string body_;
};

// ExecutionReport (35=8) for a fill: the drop copy sent to risk and back office.
[[nodiscard]] inline std::string drop_copy(const ExecReport& r, std::string_view symbol,
                                           std::string_view sender, std::uint64_t seq) {
  return Builder()
      .add(35, "8").add(49, sender).add(56, "DROPCOPY").add(34, seq)
      .add(37, r.id).add(11, r.id).add(17, r.match_id)
      .add(150, "F").add(39, r.leaves == 0 ? "2" : "1")
      .add(55, symbol).add(54, r.side == Side::Buy ? "1" : "2")
      .add(32, r.qty).add_price(31, r.price).add(151, r.leaves)
      .add(851, r.liquidity == Liquidity::Maker ? "1" : "2")
      .finish();
}

}  // namespace hft::fix
