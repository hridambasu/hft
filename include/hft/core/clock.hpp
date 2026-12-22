#pragma once

#include <chrono>
#include <cstdint>

#if defined(__x86_64__)
#include <x86intrin.h>
#endif

#include "hft/core/types.hpp"

namespace hft {

[[nodiscard]] inline Nanos steady_now() noexcept {
  return std::chrono::duration_cast<std::chrono::nanoseconds>(
             std::chrono::steady_clock::now().time_since_epoch())
      .count();
}

// Nanoseconds since midnight UTC, the timestamp convention used by ITCH.
[[nodiscard]] inline Nanos nanos_since_midnight() noexcept {
  const auto since_epoch = std::chrono::duration_cast<std::chrono::nanoseconds>(
                               std::chrono::system_clock::now().time_since_epoch())
                               .count();
  return since_epoch % (86'400 * kSecond);
}

// Raw cycle counter. rdtscp waits for earlier instructions to finish, so work
// being timed cannot leak past the closing timestamp.
[[nodiscard]] inline std::uint64_t cycles() noexcept {
#if defined(__x86_64__)
  unsigned aux;
  return __rdtscp(&aux);
#else
  return static_cast<std::uint64_t>(steady_now());
#endif
}

// Converts cycle deltas to nanoseconds. Assumes an invariant TSC, which every
// x86 server part of the last decade has.
class CycleTimer {
 public:
  CycleTimer() {
    const Nanos t0 = steady_now();
    const std::uint64_t c0 = cycles();
    while (steady_now() - t0 < 20 * kMilli) {
    }
    const Nanos t1 = steady_now();
    const std::uint64_t c1 = cycles();
    ns_per_cycle_ = static_cast<double>(t1 - t0) / static_cast<double>(c1 - c0);
  }

  [[nodiscard]] double to_ns(std::uint64_t delta) const noexcept {
    return static_cast<double>(delta) * ns_per_cycle_;
  }
  [[nodiscard]] double ns_per_cycle() const noexcept { return ns_per_cycle_; }

 private:
  double ns_per_cycle_{1.0};
};

}  // namespace hft
