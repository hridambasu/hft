#pragma once

#include <atomic>
#include <bit>
#include <cassert>
#include <cstddef>
#include <memory>
#include <type_traits>

#include "hft/core/types.hpp"

namespace hft {

// Wait-free bounded single-producer / single-consumer ring.
//
//  * head_ and tail_ live on separate cache lines, so the two threads do not
//    invalidate each other's line on every operation (false sharing).
//  * Each side keeps a private cached copy of the other side's index and only
//    re-reads the shared atomic when the cached value says "full" or "empty".
//    In steady state this removes most of the coherence traffic.
//  * Indices increase forever and are masked on access, so all slots are usable
//    and full/empty are never ambiguous.
template <class T>
class SpscQueue {
  static_assert(std::is_trivially_copyable_v<T>, "queue carries plain messages only");

 public:
  explicit SpscQueue(std::size_t min_capacity)
      : capacity_(std::bit_ceil(min_capacity < 2 ? std::size_t{2} : min_capacity)),
        mask_(capacity_ - 1),
        slots_(std::make_unique<T[]>(capacity_)) {}

  SpscQueue(const SpscQueue&) = delete;
  SpscQueue& operator=(const SpscQueue&) = delete;

  // Producer thread only.
  [[nodiscard]] bool try_push(const T& value) noexcept {
    const std::size_t tail = producer_.index.load(std::memory_order_relaxed);
    if (tail - producer_.cached_other == capacity_) {
      producer_.cached_other = consumer_.index.load(std::memory_order_acquire);
      if (tail - producer_.cached_other == capacity_) return false;
    }
    slots_[tail & mask_] = value;
    // Release: the consumer that sees the new tail also sees the slot contents.
    producer_.index.store(tail + 1, std::memory_order_release);
    return true;
  }

  // Consumer thread only.
  [[nodiscard]] bool try_pop(T& out) noexcept {
    const T* slot = front();
    if (slot == nullptr) return false;
    out = *slot;
    pop();
    return true;
  }

  // Zero-copy consumer access: read in place, then pop().
  [[nodiscard]] const T* front() noexcept {
    const std::size_t head = consumer_.index.load(std::memory_order_relaxed);
    if (head == consumer_.cached_other) {
      consumer_.cached_other = producer_.index.load(std::memory_order_acquire);
      if (head == consumer_.cached_other) return nullptr;
    }
    return &slots_[head & mask_];
  }

  // Precondition: front() returned non-null.
  void pop() noexcept {
    const std::size_t head = consumer_.index.load(std::memory_order_relaxed);
    assert(head != consumer_.cached_other);
    consumer_.index.store(head + 1, std::memory_order_release);
  }

  [[nodiscard]] std::size_t capacity() const noexcept { return capacity_; }

  // Exact only when both threads are quiescent.
  [[nodiscard]] std::size_t size_approx() const noexcept {
    const std::size_t head = consumer_.index.load(std::memory_order_acquire);
    const std::size_t tail = producer_.index.load(std::memory_order_acquire);
    return tail - head;
  }

 private:
  struct alignas(kCacheLine) Cursor {
    std::atomic<std::size_t> index{0};
    std::size_t cached_other{0};
  };

  const std::size_t capacity_;
  const std::size_t mask_;
  const std::unique_ptr<T[]> slots_;
  Cursor producer_;
  Cursor consumer_;
};

}  // namespace hft
