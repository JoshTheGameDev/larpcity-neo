// larp core: SpscRing, a bounded single-producer single-consumer queue
// (design §3.3: per-thread hand-off rings, e.g. title thread -> submission).
//
// Head and tail on separate cache lines; each side caches the other's index
// so the common case touches no shared line. Capacity is a power of two.
// Exactly one producer thread and one consumer thread.
#pragma once

#include <atomic>
#include <limits>
#include <memory>
#include <new>
#include <optional>
#include <type_traits>

#include "larp/core/base.h"

namespace larp {

namespace spsc_detail {

[[nodiscard]] constexpr std::optional<usize> capacity_for(usize requested, usize slot_bytes) noexcept {
  if (slot_bytes == 0 || requested > std::numeric_limits<usize>::max() / slot_bytes) return std::nullopt;
  usize capacity = 2;
  while (capacity < requested) {
    if (capacity > std::numeric_limits<usize>::max() / 2) return std::nullopt;
    capacity *= 2;
  }
  if (capacity > std::numeric_limits<usize>::max() / slot_bytes) return std::nullopt;
  return capacity;
}

}  // namespace spsc_detail

template <class T>
class SpscRing {
  static_assert(std::is_nothrow_move_constructible_v<T>);

 public:
  explicit SpscRing(usize capacity) {
    const auto cap = spsc_detail::capacity_for(capacity, sizeof(Storage));
    if (!cap) fatal(0, "SpscRing: capacity is too large ({})", capacity);
    mask_ = *cap - 1;
    slots_ = std::make_unique<Storage[]>(*cap);
  }
  SpscRing(const SpscRing&) = delete;
  SpscRing& operator=(const SpscRing&) = delete;
  ~SpscRing() {
    while (pop()) {
    }
  }

  [[nodiscard]] usize capacity() const noexcept { return mask_ + 1; }

  // Producer side. False when full.
  template <class... A>
  bool push(A&&... args) noexcept {
    const u64 t = tail_.load(std::memory_order_relaxed);
    if (t - head_cache_ > mask_) {
      head_cache_ = head_.load(std::memory_order_acquire);
      if (t - head_cache_ > mask_) return false;
    }
    std::construct_at(slot(t), std::forward<A>(args)...);
    tail_.store(t + 1, std::memory_order_release);
    return true;
  }

  // Consumer side. Empty optional when empty.
  std::optional<T> pop() noexcept {
    const u64 h = head_.load(std::memory_order_relaxed);
    if (h == tail_cache_) {
      tail_cache_ = tail_.load(std::memory_order_acquire);
      if (h == tail_cache_) return std::nullopt;
    }
    T* p = slot(h);
    std::optional<T> out(std::move(*p));
    std::destroy_at(p);
    head_.store(h + 1, std::memory_order_release);
    return out;
  }

  // Approximate (exact when called from either side while the other is idle).
  [[nodiscard]] usize size() const noexcept {
    return static_cast<usize>(tail_.load(std::memory_order_acquire) - head_.load(std::memory_order_acquire));
  }

 private:
  struct Storage {
    alignas(T) unsigned char bytes[sizeof(T)];
  };
  T* slot(u64 i) noexcept { return std::launder(reinterpret_cast<T*>(slots_[i & mask_].bytes)); }

  std::unique_ptr<Storage[]> slots_;
  usize mask_ = 0;
  alignas(64) std::atomic<u64> head_{0};
  u64 tail_cache_ = 0;  // consumer's copy of tail
  alignas(64) std::atomic<u64> tail_{0};
  u64 head_cache_ = 0;  // producer's copy of head
};

}  // namespace larp
