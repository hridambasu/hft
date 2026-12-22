#pragma once

#include <array>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <type_traits>

#include "hft/core/types.hpp"

namespace hft {

// Single-writer, many-reader "latest value" cell. The writer never waits for
// readers; a reader that overlaps a write notices and retries.
//
// The usual textbook version memcpy's a plain struct while it may be written,
// which is a data race in C++. Here the payload is stored as atomic words,
// so the algorithm is well defined and clean under ThreadSanitizer:
//
//  writer: seq = odd  ->  words (release)  ->  seq = even (release)
//  reader: s1 = seq (acquire)  ->  words (acquire)  ->  s2 = seq (relaxed)
//
// If the reader picks up any word from a write in progress, that acquire load
// synchronises with the writer's release store, so s2 must observe the odd
// sequence (or later) and the read is rejected.
template <class T>
class SeqLock {
  static_assert(std::is_trivially_copyable_v<T>);
  static_assert(std::is_default_constructible_v<T>);

 public:
  void store(const T& value) noexcept {
    std::array<std::uint64_t, kWords> raw{};
    std::memcpy(raw.data(), &value, sizeof(T));
    const std::uint64_t seq = seq_.load(std::memory_order_relaxed);
    seq_.store(seq + 1, std::memory_order_relaxed);
    for (std::size_t i = 0; i < kWords; ++i) words_[i].store(raw[i], std::memory_order_release);
    seq_.store(seq + 2, std::memory_order_release);
  }

  [[nodiscard]] bool try_load(T& out) const noexcept {
    const std::uint64_t before = seq_.load(std::memory_order_acquire);
    if (before & 1U) return false;
    std::array<std::uint64_t, kWords> raw;
    for (std::size_t i = 0; i < kWords; ++i) raw[i] = words_[i].load(std::memory_order_acquire);
    if (seq_.load(std::memory_order_relaxed) != before) return false;
    std::memcpy(static_cast<void*>(&out), raw.data(), sizeof(T));
    return true;
  }

  [[nodiscard]] T load() const noexcept {
    T out;
    while (!try_load(out)) {
    }
    return out;
  }

 private:
  static constexpr std::size_t kWords = (sizeof(T) + 7) / 8;

  alignas(kCacheLine) std::atomic<std::uint64_t> seq_{0};
  alignas(kCacheLine) std::array<std::atomic<std::uint64_t>, kWords> words_{};
};

}  // namespace hft
