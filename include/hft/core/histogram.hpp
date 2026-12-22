#pragma once

#include <algorithm>
#include <array>
#include <bit>
#include <cstdint>

namespace hft {

// Log-linear latency histogram: 32 linear buckets per power of two, so any
// recorded value is reported within about 3%. record() is a few instructions,
// allocates nothing, and keeps the tail that an average would hide.
class Histogram {
 public:
  void record(std::uint64_t v) noexcept {
    ++counts_[index(v)];
    ++total_;
    sum_ += static_cast<double>(v);
    max_ = std::max(max_, v);
    min_ = std::min(min_, v);
  }

  // Upper edge of the bucket holding quantile q in [0, 1], clamped to the max.
  [[nodiscard]] std::uint64_t quantile(double q) const noexcept {
    if (total_ == 0) return 0;
    const auto rank = static_cast<std::uint64_t>(q * static_cast<double>(total_ - 1)) + 1;
    std::uint64_t seen = 0;
    for (std::size_t i = 0; i < counts_.size(); ++i) {
      seen += counts_[i];
      if (seen >= rank) return std::min(upper_edge(i), max_);
    }
    return max_;
  }

  [[nodiscard]] std::uint64_t count() const noexcept { return total_; }
  [[nodiscard]] std::uint64_t max() const noexcept { return max_; }
  [[nodiscard]] std::uint64_t min() const noexcept { return total_ ? min_ : 0; }
  [[nodiscard]] double mean() const noexcept {
    return total_ ? sum_ / static_cast<double>(total_) : 0.0;
  }
  void reset() noexcept { *this = Histogram{}; }

 private:
  static constexpr unsigned kSubBits = 5;
  static constexpr std::uint64_t kSub = 1U << kSubBits;

  static std::size_t index(std::uint64_t v) noexcept {
    if (v < kSub) return static_cast<std::size_t>(v);
    const unsigned shift = 63U - static_cast<unsigned>(std::countl_zero(v)) - kSubBits;
    return static_cast<std::size_t>((shift + 1) * kSub + ((v >> shift) - kSub));
  }
  static std::uint64_t upper_edge(std::size_t i) noexcept {
    if (i < kSub) return i;
    const auto shift = static_cast<unsigned>(i / kSub - 1);
    return ((kSub + i % kSub + 1) << shift) - 1;
  }

  std::array<std::uint64_t, (64 - kSubBits + 1) * kSub> counts_{};
  std::uint64_t total_{0};
  std::uint64_t max_{0};
  std::uint64_t min_{~0ULL};
  double sum_{0};
};

}  // namespace hft
