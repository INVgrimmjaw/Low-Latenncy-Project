#pragma once
// Lock-free single-producer / single-consumer ring buffer.
//
// - Capacity is a power of two, so the slot index is a mask, not a modulo.
// - Producer state (tail + cached head) and consumer state (head + cached
//   tail) live on separate cache lines, so the two cores never write the same
//   line. Each side re-reads the other side's index only when its cached copy
//   says the queue looks full/empty.
// - Indices grow monotonically (64-bit, never wraps in practice).
// - Storage is inline; allocate the queue once at startup (it can be large).

#include <array>
#include <atomic>
#include <bit>
#include <cstddef>
#include <type_traits>

namespace trade {

inline constexpr std::size_t kCacheLine = 64;

template <typename T, std::size_t Capacity>
class SpscQueue {
  static_assert(std::has_single_bit(Capacity), "capacity must be a power of two");
  static_assert(std::is_trivially_copyable_v<T>, "hot-path messages must be trivially copyable");
  static constexpr std::size_t kMask = Capacity - 1;

 public:
  SpscQueue() = default;
  SpscQueue(const SpscQueue&) = delete;
  SpscQueue& operator=(const SpscQueue&) = delete;

  // Producer side ----------------------------------------------------------
  bool try_push(const T& v) noexcept {
    const std::size_t t = tail_.load(std::memory_order_relaxed);
    if (t - head_cache_ == Capacity) {
      head_cache_ = head_.load(std::memory_order_acquire);
      if (t - head_cache_ == Capacity) return false;
    }
    buf_[t & kMask] = v;
    tail_.store(t + 1, std::memory_order_release);
    return true;
  }

  // Writes the element in place: fill(T& slot). Lets the producer copy only
  // the bytes it needs and stamp fields at publish time.
  template <typename Fill>
  bool try_push_with(Fill&& fill) noexcept {
    const std::size_t t = tail_.load(std::memory_order_relaxed);
    if (t - head_cache_ == Capacity) {
      head_cache_ = head_.load(std::memory_order_acquire);
      if (t - head_cache_ == Capacity) return false;
    }
    fill(buf_[t & kMask]);
    tail_.store(t + 1, std::memory_order_release);
    return true;
  }

  // Consumer side ----------------------------------------------------------
  // Returns a pointer to the oldest element, or nullptr if empty. The element
  // stays valid until pop().
  const T* front() noexcept {
    const std::size_t h = head_.load(std::memory_order_relaxed);
    if (h == tail_cache_) {
      tail_cache_ = tail_.load(std::memory_order_acquire);
      if (h == tail_cache_) return nullptr;
    }
    return &buf_[h & kMask];
  }

  void pop() noexcept {
    head_.store(head_.load(std::memory_order_relaxed) + 1, std::memory_order_release);
  }

  bool try_pop(T& out) noexcept {
    const T* p = front();
    if (p == nullptr) return false;
    out = *p;
    pop();
    return true;
  }

  // Approximate; exact only when called from either side while the other is idle.
  std::size_t size_approx() const noexcept {
    return tail_.load(std::memory_order_acquire) - head_.load(std::memory_order_acquire);
  }
  static constexpr std::size_t capacity() noexcept { return Capacity; }

 private:
  alignas(kCacheLine) std::atomic<std::size_t> tail_{0};  // written by producer
  std::size_t head_cache_{0};                              // producer's view of head
  alignas(kCacheLine) std::atomic<std::size_t> head_{0};  // written by consumer
  std::size_t tail_cache_{0};                              // consumer's view of tail
  alignas(kCacheLine) std::array<T, Capacity> buf_{};
};

}  // namespace trade
