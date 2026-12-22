#pragma once

#include <cassert>
#include <cstdint>
#include <type_traits>
#include <vector>

namespace hft {

// Fixed-capacity slab with an intrusive LIFO free list.
//
// All memory is allocated and touched up front, so acquire/release never call
// the allocator and never page-fault. Handles are 32-bit indices: half the size
// of a pointer, which keeps linked nodes compact. LIFO reuse hands back the slot
// that is most likely still in L1.
template <class T>
class ObjectPool {
  static_assert(std::is_trivially_destructible_v<T>);

 public:
  using Handle = std::uint32_t;
  static constexpr Handle kNull = 0xFFFF'FFFFU;

  explicit ObjectPool(std::uint32_t capacity) : items_(capacity), next_(capacity) {
    for (std::uint32_t i = 0; i < capacity; ++i) next_[i] = i + 1 < capacity ? i + 1 : kNull;
    free_ = capacity > 0 ? 0 : kNull;
  }

  [[nodiscard]] Handle acquire() noexcept {
    const Handle h = free_;
    if (h == kNull) [[unlikely]] return kNull;
    free_ = next_[h];
    ++in_use_;
    return h;
  }

  void release(Handle h) noexcept {
    assert(h < items_.size() && in_use_ > 0);
    next_[h] = free_;
    free_ = h;
    --in_use_;
  }

  [[nodiscard]] T& operator[](Handle h) noexcept { return items_[h]; }
  [[nodiscard]] const T& operator[](Handle h) const noexcept { return items_[h]; }

  [[nodiscard]] std::uint32_t in_use() const noexcept { return in_use_; }
  [[nodiscard]] std::uint32_t capacity() const noexcept {
    return static_cast<std::uint32_t>(items_.size());
  }
  [[nodiscard]] bool exhausted() const noexcept { return free_ == kNull; }

 private:
  std::vector<T> items_;
  std::vector<Handle> next_;
  Handle free_{kNull};
  std::uint32_t in_use_{0};
};

}  // namespace hft
