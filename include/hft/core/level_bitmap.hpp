#pragma once

#include <bit>
#include <cassert>
#include <cstdint>
#include <vector>

namespace hft {

// Three-level bitmap over up to 64^3 = 262,144 price levels. One bit in a parent
// word summarises a 64-bit child word, so "next occupied level" costs at most a
// handful of count-zero instructions however sparse the book is.
class LevelBitmap {
 public:
  static constexpr std::uint32_t kNone = 0xFFFF'FFFFU;
  static constexpr std::uint32_t kMaxLevels = 64 * 64 * 64;

  explicit LevelBitmap(std::uint32_t levels) : l0_((levels + 63) / 64), l1_((l0_.size() + 63) / 64) {
    assert(levels > 0 && levels <= kMaxLevels);
  }

  void set(std::uint32_t i) noexcept {
    l0_[i >> 6] |= bit(i);
    l1_[i >> 12] |= bit(i >> 6);
    l2_ |= bit(i >> 12);
  }

  void clear(std::uint32_t i) noexcept {
    if ((l0_[i >> 6] &= ~bit(i)) != 0) return;
    if ((l1_[i >> 12] &= ~bit(i >> 6)) != 0) return;
    l2_ &= ~bit(i >> 12);
  }

  [[nodiscard]] bool test(std::uint32_t i) const noexcept { return (l0_[i >> 6] & bit(i)) != 0; }

  // Smallest set index strictly greater than i, or kNone.
  [[nodiscard]] std::uint32_t next(std::uint32_t i) const noexcept {
    if (const auto w = l0_[i >> 6] & above(i)) return (i & ~63U) + ctz(w);
    const std::uint32_t j = i >> 6;
    if (const auto w = l1_[j >> 6] & above(j)) {
      const std::uint32_t k = (j & ~63U) + ctz(w);
      return (k << 6) + ctz(l0_[k]);
    }
    const std::uint32_t m = j >> 6;
    if (const auto w = l2_ & above(m)) {
      const std::uint32_t k1 = ctz(w);
      const std::uint32_t k0 = (k1 << 6) + ctz(l1_[k1]);
      return (k0 << 6) + ctz(l0_[k0]);
    }
    return kNone;
  }

  // Largest set index strictly less than i, or kNone.
  [[nodiscard]] std::uint32_t prev(std::uint32_t i) const noexcept {
    if (const auto w = l0_[i >> 6] & below(i)) return (i & ~63U) + top(w);
    const std::uint32_t j = i >> 6;
    if (const auto w = l1_[j >> 6] & below(j)) {
      const std::uint32_t k = (j & ~63U) + top(w);
      return (k << 6) + top(l0_[k]);
    }
    const std::uint32_t m = j >> 6;
    if (const auto w = l2_ & below(m)) {
      const std::uint32_t k1 = top(w);
      const std::uint32_t k0 = (k1 << 6) + top(l1_[k1]);
      return (k0 << 6) + top(l0_[k0]);
    }
    return kNone;
  }

 private:
  static constexpr std::uint64_t bit(std::uint32_t i) noexcept { return 1ULL << (i & 63U); }
  static constexpr std::uint64_t below(std::uint32_t i) noexcept { return bit(i) - 1; }
  static constexpr std::uint64_t above(std::uint32_t i) noexcept { return ~(below(i) | bit(i)); }
  static std::uint32_t ctz(std::uint64_t w) noexcept {
    return static_cast<std::uint32_t>(std::countr_zero(w));
  }
  static std::uint32_t top(std::uint64_t w) noexcept {
    return 63U - static_cast<std::uint32_t>(std::countl_zero(w));
  }

  std::vector<std::uint64_t> l0_;
  std::vector<std::uint64_t> l1_;
  std::uint64_t l2_{0};
};

}  // namespace hft
