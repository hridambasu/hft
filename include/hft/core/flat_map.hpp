#pragma once

#include <bit>
#include <cassert>
#include <cstdint>
#include <vector>

namespace hft {

// Open-addressing hash map from a non-zero 64-bit key to a 32-bit value.
//
//  * Linear probing over one flat array: a hit usually costs one cache miss,
//    against two or more for the node-based std::unordered_map.
//  * Deletion shifts later entries back instead of leaving tombstones, so probe
//    lengths do not decay in a book that adds and cancels all day.
//  * Never rehashes. Capacity is fixed at twice the maximum entry count, which
//    keeps the load factor at or below 0.5 and removes a latency spike.
class FlatMap {
 public:
  static constexpr std::uint32_t kNotFound = 0xFFFF'FFFFU;

  explicit FlatMap(std::uint32_t max_entries)
      : slots_(std::bit_ceil(static_cast<std::size_t>(max_entries < 4 ? 4 : max_entries) * 2)),
        mask_(slots_.size() - 1),
        max_entries_(max_entries < 4 ? 4 : max_entries) {}

  [[nodiscard]] std::uint32_t find(std::uint64_t key) const noexcept {
    for (std::size_t i = home(key);; i = (i + 1) & mask_) {
      if (slots_[i].key == 0) return kNotFound;
      if (slots_[i].key == key) return slots_[i].value;
    }
  }

  // Returns false if the key is already present or the map is at capacity.
  bool insert(std::uint64_t key, std::uint32_t value) noexcept {
    assert(key != 0);
    if (size_ == max_entries_) [[unlikely]] return false;
    std::size_t i = home(key);
    while (slots_[i].key != 0) {
      if (slots_[i].key == key) return false;
      i = (i + 1) & mask_;
    }
    slots_[i] = {key, value};
    ++size_;
    return true;
  }

  bool erase(std::uint64_t key) noexcept {
    std::size_t hole = home(key);
    for (;; hole = (hole + 1) & mask_) {
      if (slots_[hole].key == 0) return false;
      if (slots_[hole].key == key) break;
    }
    for (std::size_t i = (hole + 1) & mask_; slots_[i].key != 0; i = (i + 1) & mask_) {
      // Entry i may fill the hole only if its home is not between hole and i,
      // otherwise a later lookup would start past it.
      const std::size_t distance_from_home = (i - home(slots_[i].key)) & mask_;
      const std::size_t distance_from_hole = (i - hole) & mask_;
      if (distance_from_home >= distance_from_hole) {
        slots_[hole] = slots_[i];
        hole = i;
      }
    }
    slots_[hole] = {};
    --size_;
    return true;
  }

  void prefetch(std::uint64_t key) const noexcept { __builtin_prefetch(&slots_[home(key)]); }

  [[nodiscard]] std::uint32_t size() const noexcept { return size_; }

 private:
  struct Slot {
    std::uint64_t key{0};
    std::uint32_t value{0};
  };

  // Order ids are near-sequential, so they need real mixing before masking.
  [[nodiscard]] std::size_t home(std::uint64_t key) const noexcept {
    key ^= key >> 32;
    key *= 0x9E37'79B9'7F4A'7C15ULL;
    key ^= key >> 29;
    return static_cast<std::size_t>(key) & mask_;
  }

  std::vector<Slot> slots_;
  std::size_t mask_;
  std::uint32_t max_entries_;
  std::uint32_t size_{0};
};

}  // namespace hft
